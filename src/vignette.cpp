#include "vignette.h"
#include "config.h"
#include "dlss.h"
#include "log.h"
#include "status.h"

#include "shaders/vignette_apply_cs.h"
#include "shaders/vignette_inverse_cs.h"

#include <atomic>
#include <cstring>
#include <mutex>

#include <d3d11_1.h>
#include <wrl/client.h>

namespace dlssdx11::vignette
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		constexpr UINT k_cb_slot  = 5;    // HdrLightingPass_cbuffer
		constexpr UINT k_lut_slot = 89;   // HdrLightingPass_acesLUT, a 32^3 Texture3D
		constexpr UINT k_exponent_offset = 16;   // cameraParams.x, bytes into the cbuffer

		// Draw side (the game's recording threads). Guarded by s_mutex.
		std::mutex              s_mutex;
		ComPtr<ID3D11Buffer>    s_patched, s_orig, s_zero;   // cb5 copy with the exponent zeroed / unmodified / 16 zero bytes
		UINT                    s_cb_bytes = 0;
		ComPtr<ID3D11Texture3D> s_lut;                       // snapshot of the game's LUT at the draw
		D3D11_TEXTURE3D_DESC    s_lut_desc = {};
		DXGI_FORMAT             s_lut_view_format = DXGI_FORMAT_UNKNOWN;
		std::atomic<uint64_t>   s_patched_draws{ 0 };
		std::atomic<bool>       s_draw_failed{ false };

		// Apply side (the immediate context, at the evaluate).
		ComPtr<ID3D11ComputeShader>       s_apply_cs, s_inverse_cs;
		ComPtr<ID3D11Buffer>              s_params;
		ComPtr<ID3D11Texture2D>           s_inv;
		ComPtr<ID3D11UnorderedAccessView> s_inv_uav;
		ComPtr<ID3D11ShaderResourceView>  s_inv_srv;
		ComPtr<ID3D11Texture2D>           s_out;
		ComPtr<ID3D11UnorderedAccessView> s_out_uav;
		ComPtr<ID3D11ShaderResourceView>  s_out_srv;
		ComPtr<ID3D11ShaderResourceView>  s_lut_srv;
		ID3D11Texture3D                  *s_lut_srv_of = nullptr;
		ComPtr<ID3D11SamplerState>        s_linear;
		uint64_t                          s_seen_draws = 0;       // s_patched_draws at the last evaluate
		uint32_t                          s_evals_since_draw = 0; // evaluates since that count last moved
		std::atomic<uint64_t>             s_applied{ 0 };
		bool                              s_apply_failed = false;

		bool contains(const uint8_t *p, size_t n, const char *needle)
		{
			const size_t m = std::strlen(needle);
			for (size_t i = 0; m != 0 && i + m <= n; ++i)
				if (p[i] == static_cast<uint8_t>(needle[0]) && std::memcmp(p + i, needle, m) == 0)
					return true;
			return false;
		}

		bool draw_fail(const char *what)
		{
			s_draw_failed.store(true);
			log::warn("vignette: %s - the game's vignette stays in place this session", what);
			return false;
		}

		// The formats the re-application is verified on: what the LUT writes in SDR, RenoDX's PQ-in-RGBA8, and (P4-032,
		// ARCHITECTURE §15) the vanilla game's HDR target - FP16 holding PQ code values in [0,1], accepted only while the
		// HDR composite says the scene is PQ (the offline oracle: 0.30/255 at the edges, as on 8-bit).
		bool is_supported_target(DXGI_FORMAT f)
		{
			if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R10G10B10A2_UNORM)
				return true;
			return f == DXGI_FORMAT_R16G16B16A16_FLOAT && config::pq_linear() &&
				status::scene_pq.load(std::memory_order_relaxed);
		}
	}

	bool is_hdr_lighting_pass(const void *code, size_t size)
	{
		const auto *p = static_cast<const uint8_t *>(code);
		return p != nullptr && contains(p, size, "HdrLightingPass_acesLUT") &&
			contains(p, size, "HdrLightingPass_cbuffer") && contains(p, size, "cameraParams");
	}

	bool on_draw(ID3D11DeviceContext *ctx, const DrawArgs &args)
	{
		if (ctx == nullptr || !config::enabled.load(std::memory_order_relaxed) || !dlss::available() ||
			dlss::faulted() || s_draw_failed.load(std::memory_order_relaxed))
			return false;

		// Positive identification of the encoding: the pass must be writing a UNORM target, or the game's FP16 HDR
		// target while the HDR composite decodes the scene from PQ (P4-032). Anything else is left exactly as shipped.
		{
			ComPtr<ID3D11RenderTargetView> rtv;
			ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
			if (!rtv)
				return false;
			D3D11_RENDER_TARGET_VIEW_DESC rd = {};
			rtv->GetDesc(&rd);
			if (!is_supported_target(rd.Format))
			{
				log::once("vignette-format", "vignette: the lighting pass writes format %u (not 8/10-bit UNORM, nor FP16 "
					"PQ under the HDR composite) - the game's vignette stays inside DLSS's input for it",
					static_cast<uint32_t>(rd.Format));
				return false;
			}
			if (rd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
				log::once("vignette-fp16", "vignette: the lighting pass writes FP16 and the scene is PQ (HDR) - its "
					"vignette moves after DLSS here too (P4-032)");
		}

		// The cbuffer as the shader sees it: a whole buffer, or a window into one (D3D11.1 offsets).
		ComPtr<ID3D11Buffer> game_cb;
		UINT first_constant = 0, num_constants = 0;
		{
			ComPtr<ID3D11DeviceContext1> ctx1;
			if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1))))
				ctx1->PSGetConstantBuffers1(k_cb_slot, 1, game_cb.GetAddressOf(), &first_constant, &num_constants);
			else
				ctx->PSGetConstantBuffers(k_cb_slot, 1, game_cb.GetAddressOf());
		}
		if (!game_cb)
			return false;
		D3D11_BUFFER_DESC gd = {};
		game_cb->GetDesc(&gd);
		const UINT src_offset = first_constant * 16u;
		UINT bytes = (num_constants != 0) ? num_constants * 16u : gd.ByteWidth;
		if (src_offset >= gd.ByteWidth)
			return false;
		if (bytes > gd.ByteWidth - src_offset)
			bytes = gd.ByteWidth - src_offset;
		bytes &= ~15u;
		if (bytes < 32u)
			return false;
		ComPtr<ID3D11ShaderResourceView> lut_view;
		ctx->PSGetShaderResources(k_lut_slot, 1, lut_view.GetAddressOf());
		if (!lut_view)
			return false;

		ComPtr<ID3D11Buffer> patched, orig, zero;
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			ComPtr<ID3D11Device> dev;
			ctx->GetDevice(dev.GetAddressOf());
			if (!dev)
				return false;
			if (s_cb_bytes != bytes)
			{
				D3D11_BUFFER_DESC d = {};
				d.ByteWidth = bytes; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				D3D11_BUFFER_DESC z = d; z.ByteWidth = 16;
				const uint8_t zeros[16] = {};
				D3D11_SUBRESOURCE_DATA zd = { zeros, 0, 0 };
				if (FAILED(dev->CreateBuffer(&d, nullptr, s_patched.ReleaseAndGetAddressOf())) ||
					FAILED(dev->CreateBuffer(&d, nullptr, s_orig.ReleaseAndGetAddressOf())) ||
					FAILED(dev->CreateBuffer(&z, &zd, s_zero.ReleaseAndGetAddressOf())))
					return draw_fail("constant buffer creation failed");
				s_cb_bytes = bytes;
				log::write("vignette: HdrLightingPass found - cb5 %u bytes at offset %u, the vignette moves after DLSS",
					bytes, src_offset);
			}
			ComPtr<ID3D11Resource> r;
			lut_view->GetResource(r.GetAddressOf());
			ComPtr<ID3D11Texture3D> t;
			if (!r || FAILED(r.As(&t)))
				return false;
			D3D11_TEXTURE3D_DESC d = {};
			t->GetDesc(&d);
			if (!s_lut || d.Width != s_lut_desc.Width || d.Height != s_lut_desc.Height || d.Depth != s_lut_desc.Depth ||
				d.Format != s_lut_desc.Format)
			{
				D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
				lut_view->GetDesc(&vd);
				D3D11_TEXTURE3D_DESC c = d;
				c.MipLevels = 1; c.Usage = D3D11_USAGE_DEFAULT; c.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				c.CPUAccessFlags = 0; c.MiscFlags = 0;
				if (d.MipLevels != 1 || FAILED(dev->CreateTexture3D(&c, nullptr, s_lut.ReleaseAndGetAddressOf())))
					return draw_fail("LUT snapshot creation failed");
				s_lut_desc = d;
				s_lut_view_format = vd.Format;
				log::write("vignette: LUT %ux%ux%u format %u (view %u)", d.Width, d.Height, d.Depth,
					static_cast<uint32_t>(d.Format), static_cast<uint32_t>(vd.Format));
			}
			// Copies on the game's own context are versioned into its command list, like the colour and depth
			// snapshots at the TAA draw.
			ctx->CopyResource(s_lut.Get(), t.Get());
			patched = s_patched; orig = s_orig; zero = s_zero;
		}

		// The unmodified copy feeds the re-application (it carries this frame's exponent); the patched one feeds
		// this draw.
		const D3D11_BOX src_box = { src_offset, 0, 0, src_offset + bytes, 1, 1 };
		ctx->CopySubresourceRegion(orig.Get(), 0, 0, 0, 0, game_cb.Get(), 0, &src_box);
		ctx->CopySubresourceRegion(patched.Get(), 0, 0, 0, 0, game_cb.Get(), 0, &src_box);
		const D3D11_BOX zero_box = { 0, 0, 0, 4, 1, 1 };
		ctx->CopySubresourceRegion(patched.Get(), 0, k_exponent_offset, 0, 0, zero.Get(), 0, &zero_box);   // cameraParams.x = 0

		ID3D11Buffer *p = patched.Get();
		ctx->PSSetConstantBuffers(k_cb_slot, 1, &p);
		const uint32_t instances = args.instances != 0 ? args.instances : 1;
		if (args.indexed)
			ctx->DrawIndexedInstanced(args.count, instances, args.start, args.base_vertex, args.first_instance);
		else
			ctx->DrawInstanced(args.count, instances, args.start, args.first_instance);
		// Put the game's binding back exactly as it was, window included.
		{
			ID3D11Buffer *g = game_cb.Get();
			ComPtr<ID3D11DeviceContext1> ctx1;
			if (num_constants != 0 && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1))))
				ctx1->PSSetConstantBuffers1(k_cb_slot, 1, &g, &first_constant, &num_constants);
			else
				ctx->PSSetConstantBuffers(k_cb_slot, 1, &g);
		}
		if (s_patched_draws.fetch_add(1, std::memory_order_release) == 0)
			log::write("vignette: first lighting pass drawn without its vignette");
		return true;
	}

	ID3D11Resource *apply(ID3D11Device *device, ID3D11DeviceContext *immediate, ID3D11Resource *like,
		ID3D11ShaderResourceView *src, ID3D11ShaderResourceView **out_srv)
	{
		// Only while the game's lighting pass is being drawn without its vignette. The count moves on the game's
		// recording threads, which may run a frame ahead of or behind this evaluate, so "moved since the last
		// evaluate" would drop the vignette on single frames (a flicker at the edges): a few evaluates of slack
		// instead, which still stops it the moment the pass stops (menus, a failure, the HDR encoding).
		const uint64_t patched = s_patched_draws.load(std::memory_order_acquire);
		if (patched != s_seen_draws)
		{
			s_seen_draws = patched;
			s_evals_since_draw = 0;
		}
		else if (s_evals_since_draw < 1000u)
			++s_evals_since_draw;
		if (s_apply_failed || s_draw_failed.load(std::memory_order_relaxed) || device == nullptr ||
			like == nullptr || src == nullptr || patched == 0 || s_evals_since_draw > 3u)
			return nullptr;

		auto fail = [](const char *what) -> ID3D11Resource * {
			s_apply_failed = true;
			log::warn("vignette: %s - not re-applied this session", what);
			return nullptr;
		};

		ComPtr<ID3D11Texture3D> lut;
		ComPtr<ID3D11Buffer> orig;
		DXGI_FORMAT lut_format;
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			lut = s_lut; orig = s_orig; lut_format = s_lut_view_format;
		}
		if (!lut || !orig)
			return nullptr;

		if (!s_apply_cs)
		{
			if (FAILED(device->CreateComputeShader(g_vignette_apply_cs, sizeof(g_vignette_apply_cs), nullptr, &s_apply_cs)) ||
				FAILED(device->CreateComputeShader(g_vignette_inverse_cs, sizeof(g_vignette_inverse_cs), nullptr, &s_inverse_cs)))
				return fail("shader creation failed");
			D3D11_BUFFER_DESC bd = {};
			bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			D3D11_TEXTURE2D_DESC id = {};
			id.Width = 1024; id.Height = 1; id.MipLevels = 1; id.ArraySize = 1; id.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			id.SampleDesc.Count = 1; id.Usage = D3D11_USAGE_DEFAULT;
			id.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			D3D11_SAMPLER_DESC sd = {};
			sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &s_params)) ||
				FAILED(device->CreateTexture2D(&id, nullptr, &s_inv)) ||
				FAILED(device->CreateUnorderedAccessView(s_inv.Get(), nullptr, &s_inv_uav)) ||
				FAILED(device->CreateShaderResourceView(s_inv.Get(), nullptr, &s_inv_srv)) ||
				FAILED(device->CreateSamplerState(&sd, &s_linear)))
				return fail("resource creation failed");
		}
		if (s_lut_srv_of != lut.Get())
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
			vd.Format = lut_format; vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			vd.Texture3D.MipLevels = 1;
			if (FAILED(device->CreateShaderResourceView(lut.Get(), &vd, s_lut_srv.ReleaseAndGetAddressOf())))
				return fail("no view over the LUT snapshot");
			s_lut_srv_of = lut.Get();
		}

		ComPtr<ID3D11Texture2D> like_tex;
		if (FAILED(like->QueryInterface(IID_PPV_ARGS(&like_tex))))
			return nullptr;
		D3D11_TEXTURE2D_DESC od = {};
		like_tex->GetDesc(&od);
		if (!is_supported_target(od.Format))
			return nullptr;
		bool need = !s_out;
		if (!need)
		{
			D3D11_TEXTURE2D_DESC have = {};
			s_out->GetDesc(&have);
			need = have.Width != od.Width || have.Height != od.Height || have.Format != od.Format;
		}
		if (need)
		{
			D3D11_TEXTURE2D_DESC d = od;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			d.Usage = D3D11_USAGE_DEFAULT; d.CPUAccessFlags = 0; d.MiscFlags = 0;
			if (FAILED(device->CreateTexture2D(&d, nullptr, s_out.ReleaseAndGetAddressOf())) ||
				FAILED(device->CreateUnorderedAccessView(s_out.Get(), nullptr, s_out_uav.ReleaseAndGetAddressOf())) ||
				FAILED(device->CreateShaderResourceView(s_out.Get(), nullptr, s_out_srv.ReleaseAndGetAddressOf())))
				return fail("target creation failed");
		}

		struct Params { uint32_t w, h, pad0, pad1; };
		const Params prm = { od.Width, od.Height, 0u, 0u };
		D3D11_MAPPED_SUBRESOURCE m = {};
		if (FAILED(immediate->Map(s_params.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
			return nullptr;
		std::memcpy(m.pData, &prm, sizeof(prm));
		immediate->Unmap(s_params.Get(), 0);

		// The caller saves and restores the compute stage around the whole evaluate (8 SRVs, 8 cbuffers,
		// 4 samplers, 8 UAVs), which covers every slot used here.
		ID3D11SamplerState *smp = s_linear.Get();
		immediate->CSSetSamplers(0, 1, &smp);

		// The LUT's grey-axis inverse, per channel (the LUT changes with time of day and settings).
		{
			ID3D11ShaderResourceView *lv = s_lut_srv.Get();
			ID3D11UnorderedAccessView *u = s_inv_uav.Get();
			immediate->CSSetShader(s_inverse_cs.Get(), nullptr, 0);
			immediate->CSSetShaderResources(1, 1, &lv);
			immediate->CSSetUnorderedAccessViews(1, 1, &u, nullptr);
			immediate->Dispatch(16, 1, 1);
			ID3D11ShaderResourceView *n = nullptr; ID3D11UnorderedAccessView *nu = nullptr;
			immediate->CSSetShaderResources(1, 1, &n);
			immediate->CSSetUnorderedAccessViews(1, 1, &nu, nullptr);
		}
		// The re-application: t0 DLSS output, t1 LUT, t2 inverse; b0 the game's cb5 (unmodified), b1 ours.
		{
			ID3D11Buffer *cbs[2] = { orig.Get(), s_params.Get() };
			ID3D11ShaderResourceView *srvs[3] = { src, s_lut_srv.Get(), s_inv_srv.Get() };
			ID3D11UnorderedAccessView *u = s_out_uav.Get();
			immediate->CSSetShader(s_apply_cs.Get(), nullptr, 0);
			immediate->CSSetConstantBuffers(0, 2, cbs);
			immediate->CSSetShaderResources(0, 3, srvs);
			immediate->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
			immediate->Dispatch((od.Width + 7) / 8, (od.Height + 7) / 8, 1);
			ID3D11ShaderResourceView *n3[3] = {}; ID3D11UnorderedAccessView *nu = nullptr; ID3D11Buffer *nb[2] = {};
			immediate->CSSetShaderResources(0, 3, n3);
			immediate->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
			immediate->CSSetConstantBuffers(0, 2, nb);
		}
		if (s_applied.fetch_add(1, std::memory_order_relaxed) == 0)
			log::write("vignette: first re-application after DLSS (%ux%u format %u)", od.Width, od.Height,
				static_cast<uint32_t>(od.Format));
		*out_srv = s_out_srv.Get();
		return s_out.Get();
	}

	void release()
	{
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			s_patched.Reset(); s_orig.Reset(); s_zero.Reset(); s_lut.Reset();
			s_cb_bytes = 0; s_lut_desc = {};
		}
		s_apply_cs.Reset(); s_inverse_cs.Reset(); s_params.Reset();
		s_inv.Reset(); s_inv_uav.Reset(); s_inv_srv.Reset();
		s_out.Reset(); s_out_uav.Reset(); s_out_srv.Reset();
		s_lut_srv.Reset(); s_lut_srv_of = nullptr; s_linear.Reset();
	}
}
