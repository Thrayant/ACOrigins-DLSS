#include "dlss.h"

#include "config.h"
#include "log.h"
#include "paths.h"
#include "status.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include <d3d11.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include "shaders/pq_decode_cs.h"
#include "shaders/pq_encode_cs.h"
#include "shaders/rcas_cs.h"
#include "vignette.h"

namespace dlssdx11::dlss
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		// A project ID is required by NGX and identifies this application to NVIDIA's telemetry and
		// to the driver's per-app DLSS overrides. Ours, not borrowed from any other mod.
		constexpr const char *k_project_id = "b7c1e0d4-3f52-4a86-9c17-8ad2e6f04b31";

		// ---- evaluate timing ----------------------------------------------------------------
		//
		// Accumulated in raw QPC ticks and converted only at report time: the conversion is a
		// division, and doing it per frame would put a floating-point op inside the thing being
		// timed for no reason.
		std::atomic<uint64_t> s_eval_ticks   { 0 };
		std::atomic<uint64_t> s_eval_worst   { 0 };
		std::atomic<uint32_t> s_eval_calls   { 0 };

		// GPU time of the same call (LogLevel=2 only). Timestamp queries are read back with
		// D3D11_ASYNC_GETDATA_DONOTFLUSH and only once they are ready, so this is a poll, never a
		// GPU->CPU sync (CLAUDE.md constraint 5): a query that is not ready yet is simply tried again
		// at the next evaluate. Eight sets in flight is far more than the frames the GPU can lag.
		std::atomic<uint64_t> s_gpu_us       { 0 };
		std::atomic<uint64_t> s_gpu_us_worst { 0 };
		std::atomic<uint32_t> s_gpu_timed    { 0 };

		struct GpuTimer
		{
			ComPtr<ID3D11Query> disjoint;
			ComPtr<ID3D11Query> begin;
			ComPtr<ID3D11Query> end;
			bool pending = false;
		};
		constexpr size_t k_gpu_timers = 8;
		GpuTimer s_gpu_timers[k_gpu_timers];   // render thread only
		size_t   s_gpu_timer_next = 0;

		// The indicator registry value (dlss.h). Written on the render thread, read by the overlay.
		std::atomic<Indicator> s_indicator       { Indicator::unknown };
		std::atomic<uint32_t>  s_indicator_value { 0 };

		int64_t qpc_frequency()
		{
			static const int64_t freq = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart != 0 ? f.QuadPart : 1;
			}();
			return freq;
		}

		struct Runtime
		{
			ComPtr<ID3D11Device>    device;
			ComPtr<ID3D11Texture2D> output;

			// The optional RCAS sharpen pass. Scratch target, because RCAS reads a 5-tap cross and
			// so cannot run in place. Allocated only when the slider is first moved off zero, and
			// only for UNORM outputs - see the colour-space note in rcas.hlsl.
			ComPtr<ID3D11ComputeShader>        sharpen_cs;
			ComPtr<ID3D11Texture2D>            sharpen_target;
			ComPtr<ID3D11UnorderedAccessView>  sharpen_uav;
			ComPtr<ID3D11ShaderResourceView>   output_srv;
			ComPtr<ID3D11Buffer>               sharpen_cb;
			float                              sharpen_cb_value = -1.0f;
			float                              sharpen_cb_paper_white = -1.0f;
			bool                               sharpen_failed   = false;

			NVSDK_NGX_Parameter    *parameters = nullptr;
			NVSDK_NGX_Handle       *feature    = nullptr;

			uint32_t    width       = 0;   // RENDER resolution - what NGX reconstructs FROM
			uint32_t    height      = 0;
			uint32_t    out_width   = 0;   // DISPLAY resolution - what it reconstructs TO
			uint32_t    out_height  = 0;
			int         preset      = -1;
			int         flags       = 0;
			DXGI_FORMAT out_format  = DXGI_FORMAT_UNKNOWN;

			// Set when a feature is created, or by request_reset() from the overlay's thread;
			// consumed by the next evaluate.
			std::atomic<bool> needs_reset { false };
			bool initialised  = false;
			bool init_failed  = false;
			bool supported    = false;

			// Successful evaluates this session. Render thread only; it paces FaultInject.
			uint32_t evaluates_ok = 0;
			bool     injected     = false;

			// P4-032 (ARCHITECTURE §15): the scene is PQ (the game's HDR), so DLSS is given LINEAR colour and runs
			// with IsHDR + AutoExposure. `scene_pq` is what the capture last reported (the encoding of `output`,
			// whatever happens below); `pq` is the mode the live feature was created in. NGX writes its FP16 result
			// into `pq_out`; CSEncode turns that back into PQ in `output`, which the vignette, RCAS and the delivery
			// copy read exactly as before. The decoded inputs are a ring, like the colour snapshots they come from.
			bool                               scene_pq    = false;
			bool                               pq          = false;
			ComPtr<ID3D11ComputeShader>        pq_decode_cs;
			ComPtr<ID3D11ComputeShader>        pq_encode_cs;
			ComPtr<ID3D11Buffer>               pq_cb;
			bool                               pq_failed   = false;
			ComPtr<ID3D11Texture2D>            pq_out;          // display res, FP16, NGX's output in PQ mode
			ComPtr<ID3D11ShaderResourceView>   pq_out_srv;
			ComPtr<ID3D11UnorderedAccessView>  output_uav;      // over `output`, for CSEncode
			static constexpr uint32_t          k_pq_ring = 4;
			ComPtr<ID3D11Texture2D>            pq_in[k_pq_ring];
			ComPtr<ID3D11UnorderedAccessView>  pq_in_uav[k_pq_ring];
			uint32_t                           pq_in_next  = 0;
			// SRVs over the colour snapshots, cached on the resource pointer (the capture ring reuses them).
			ID3D11Resource                    *pq_src_of[8] = {};
			ComPtr<ID3D11ShaderResourceView>   pq_src_srv[8];
			uint32_t                           pq_src_next = 0;

			char status[192] = "not initialised";
		};

		Runtime s_ngx;

		const char *result_text(NVSDK_NGX_Result result)
		{
			switch (result)
			{
			case NVSDK_NGX_Result_Success:                        return "Success";
			case NVSDK_NGX_Result_FAIL_FeatureNotSupported:       return "FeatureNotSupported";
			case NVSDK_NGX_Result_FAIL_PlatformError:             return "PlatformError";
			case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists:      return "FeatureAlreadyExists";
			case NVSDK_NGX_Result_FAIL_FeatureNotFound:           return "FeatureNotFound";
			case NVSDK_NGX_Result_FAIL_InvalidParameter:          return "InvalidParameter";
			case NVSDK_NGX_Result_FAIL_ScratchBufferTooSmall:     return "ScratchBufferTooSmall";
			case NVSDK_NGX_Result_FAIL_NotInitialized:            return "NotInitialized";
			case NVSDK_NGX_Result_FAIL_UnsupportedInputFormat:    return "UnsupportedInputFormat";
			case NVSDK_NGX_Result_FAIL_RWFlagMissing:             return "RWFlagMissing";
			case NVSDK_NGX_Result_FAIL_MissingInput:              return "MissingInput";
			case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: return "UnableToInitializeFeature";
			case NVSDK_NGX_Result_FAIL_OutOfDate:                 return "OutOfDate";
			case NVSDK_NGX_Result_FAIL_OutOfGPUMemory:            return "OutOfGPUMemory";
			case NVSDK_NGX_Result_FAIL_UnsupportedFormat:         return "UnsupportedFormat";
			case NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath:return "UnableToWriteToAppDataPath";
			case NVSDK_NGX_Result_FAIL_UnsupportedParameter:      return "UnsupportedParameter";
			case NVSDK_NGX_Result_FAIL_Denied:                    return "Denied";
			case NVSDK_NGX_Result_FAIL_NotImplemented:            return "NotImplemented";
			default:                                              return "Unknown";
			}
		}

		// ---- P4-032: PQ <-> linear around the evaluate (ARCHITECTURE §15) ------------------------------
		bool pq_shaders()
		{
			if (s_ngx.pq_failed || !s_ngx.device)
				return false;
			if (s_ngx.pq_decode_cs && s_ngx.pq_encode_cs && s_ngx.pq_cb)
				return true;
			D3D11_BUFFER_DESC cb = {};
			cb.ByteWidth = 16;
			cb.Usage     = D3D11_USAGE_DEFAULT;
			cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(s_ngx.device->CreateComputeShader(g_pq_decode_cs, sizeof(g_pq_decode_cs), nullptr,
					s_ngx.pq_decode_cs.ReleaseAndGetAddressOf())) ||
				FAILED(s_ngx.device->CreateComputeShader(g_pq_encode_cs, sizeof(g_pq_encode_cs), nullptr,
					s_ngx.pq_encode_cs.ReleaseAndGetAddressOf())) ||
				FAILED(s_ngx.device->CreateBuffer(&cb, nullptr, s_ngx.pq_cb.ReleaseAndGetAddressOf())))
			{
				s_ngx.pq_failed = true;
				log::warn("dlss: the PQ <-> linear passes could not be created - DLSS takes the PQ scene as before");
				return false;
			}
			return true;
		}

		// The caller (capture.cpp) saves and restores the compute stage around the whole evaluate.
		void pq_dispatch(ID3D11DeviceContext *ctx, ID3D11ComputeShader *cs, ID3D11ShaderResourceView *src,
			ID3D11UnorderedAccessView *dst, uint32_t w, uint32_t h)
		{
			const uint32_t c[4] = { w, h, 0, 0 };
			ctx->UpdateSubresource(s_ngx.pq_cb.Get(), 0, nullptr, c, 0, 0);
			ctx->CSSetShader(cs, nullptr, 0);
			ctx->CSSetConstantBuffers(0, 1, s_ngx.pq_cb.GetAddressOf());
			ctx->CSSetShaderResources(0, 1, &src);
			ctx->CSSetUnorderedAccessViews(0, 1, &dst, nullptr);
			ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
			ID3D11ShaderResourceView  *no_srv = nullptr;
			ID3D11UnorderedAccessView *no_uav = nullptr;
			ctx->CSSetShaderResources(0, 1, &no_srv);
			ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
		}

		// The FP16 linear copy of this frame's PQ colour snapshot, in the next ring slot; null on failure.
		ID3D11Resource *pq_decode(ID3D11DeviceContext *ctx, ID3D11Resource *color, uint32_t w, uint32_t h)
		{
			if (!pq_shaders() || color == nullptr)
				return nullptr;

			// A cached SRV holds its texture alive, so a pointer match is always the same live object.
			ID3D11ShaderResourceView *src = nullptr;
			for (uint32_t i = 0; i < 8 && src == nullptr; ++i)
				if (s_ngx.pq_src_of[i] == color)
					src = s_ngx.pq_src_srv[i].Get();
			if (src == nullptr)
			{
				const uint32_t i = s_ngx.pq_src_next++ % 8;
				ComPtr<ID3D11ShaderResourceView> srv;
				if (FAILED(s_ngx.device->CreateShaderResourceView(color, nullptr, &srv)) || !srv)
				{
					s_ngx.pq_failed = true;   // the next ensure_feature recreates the feature without PQ mode
					log::warn("dlss: PQ decode - no view over the colour snapshot; DLSS takes the PQ scene as before");
					return nullptr;
				}
				s_ngx.pq_src_srv[i] = srv;
				s_ngx.pq_src_of[i]  = color;
				src = srv.Get();
			}

			const uint32_t slot = s_ngx.pq_in_next;
			s_ngx.pq_in_next = (slot + 1) % Runtime::k_pq_ring;
			ComPtr<ID3D11Texture2D> &tex = s_ngx.pq_in[slot];
			D3D11_TEXTURE2D_DESC have = {};
			if (tex)
				tex->GetDesc(&have);
			if (!tex || have.Width != w || have.Height != h)
			{
				D3D11_TEXTURE2D_DESC desc = {};
				desc.Width = w; desc.Height = h; desc.MipLevels = 1; desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				desc.SampleDesc.Count = 1;
				desc.Usage     = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				ComPtr<ID3D11Texture2D> created;            // create before release (the NGX identity rule)
				ComPtr<ID3D11UnorderedAccessView> uav;
				if (FAILED(s_ngx.device->CreateTexture2D(&desc, nullptr, &created)) || !created ||
					FAILED(s_ngx.device->CreateUnorderedAccessView(created.Get(), nullptr, &uav)) || !uav)
				{
					s_ngx.pq_failed = true;
					log::warn("dlss: PQ decode target creation failed at %ux%u; DLSS takes the PQ scene as before", w, h);
					return nullptr;
				}
				tex = created;
				s_ngx.pq_in_uav[slot] = uav;
			}
			pq_dispatch(ctx, s_ngx.pq_decode_cs.Get(), src, s_ngx.pq_in_uav[slot].Get(), w, h);
			return tex.Get();
		}

		// NGX's FP16 result back to PQ, into `output` (which everything downstream reads).
		bool pq_encode(ID3D11DeviceContext *ctx)
		{
			if (!pq_shaders() || !s_ngx.pq_out || !s_ngx.output)
				return false;
			if (!s_ngx.pq_out_srv &&
				FAILED(s_ngx.device->CreateShaderResourceView(s_ngx.pq_out.Get(), nullptr, s_ngx.pq_out_srv.ReleaseAndGetAddressOf())))
				s_ngx.pq_out_srv.Reset();
			if (!s_ngx.output_uav &&
				FAILED(s_ngx.device->CreateUnorderedAccessView(s_ngx.output.Get(), nullptr, s_ngx.output_uav.ReleaseAndGetAddressOf())))
				s_ngx.output_uav.Reset();
			if (!s_ngx.pq_out_srv || !s_ngx.output_uav)
			{
				s_ngx.pq_failed = true;
				log::warn("dlss: PQ encode views could not be created; DLSS takes the PQ scene as before");
				return false;
			}
			pq_dispatch(ctx, s_ngx.pq_encode_cs.Get(), s_ngx.pq_out_srv.Get(), s_ngx.output_uav.Get(),
				s_ngx.out_width, s_ngx.out_height);
			return true;
		}

		// ---- the DLSS on-screen indicator (dlss.h) ---------------------------------------------------
		//
		// Logs only when the reading changes, so calling it at every feature creation costs one
		// registry read and no log noise.
		void read_indicator()
		{
			DWORD value = 0;
			DWORD size  = sizeof(value);
			const LSTATUS read = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
				L"ShowDlssIndicator", RRF_RT_REG_DWORD, nullptr, &value, &size);

			Indicator state;
			if (read != ERROR_SUCCESS)
				state = Indicator::absent;
			else if ((value & 0x400u) != 0)
				state = Indicator::on;
			else if (value != 0)
				state = Indicator::debug_only;
			else
				state = Indicator::off;

			s_indicator_value.store(static_cast<uint32_t>(value), std::memory_order_relaxed);
			if (s_indicator.exchange(state, std::memory_order_relaxed) == state)
				return;

			switch (state)
			{
			case Indicator::on:
				log::warn("dlss: NVIDIA's DLSS on-screen indicator is ON (HKLM\\SOFTWARE\\NVIDIA Corporation\\"
				          "Global\\NGXCore ShowDlssIndicator = 0x%X). On DirectX 11 it makes every DLSS call wait "
				          "for the graphics card: measured with this game's DLSS on 2026-10-07, 0.09 ms -> 4.9-5.7 ms "
				          "a frame in a city and 91-95 -> 73-80 fps. Set it to 0 to get that back.",
					static_cast<uint32_t>(value));
				break;
			case Indicator::debug_only:
				log::write("dlss: ShowDlssIndicator = 0x%X - only NVIDIA's debug DLSS DLLs show it, the shipped "
				           "one does not (it needs 0x400)", static_cast<uint32_t>(value));
				break;
			case Indicator::off:
				log::write("dlss: NVIDIA's DLSS on-screen indicator is off (ShowDlssIndicator = 0)");
				break;
			default:
				log::write("dlss: NVIDIA's DLSS on-screen indicator is off (no ShowDlssIndicator value)");
				break;
			}
		}

		// ---- the GPU timers (LogLevel=2) ----------------------------------------------------------
		void read_gpu_timers(ID3D11DeviceContext *immediate)
		{
			for (GpuTimer &timer : s_gpu_timers)
			{
				if (!timer.pending)
					continue;
				D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {};
				UINT64 begin = 0, end = 0;
				if (immediate->GetData(timer.disjoint.Get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
					immediate->GetData(timer.begin.Get(), &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
					immediate->GetData(timer.end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
					continue;   // not ready yet - next evaluate
				timer.pending = false;
				if (disjoint.Disjoint || disjoint.Frequency == 0 || end < begin)
					continue;   // a clock change in between: no number rather than a wrong one

				const uint64_t us = (end - begin) * 1000000ull / disjoint.Frequency;
				s_gpu_us.fetch_add(us, std::memory_order_relaxed);
				s_gpu_timed.fetch_add(1, std::memory_order_relaxed);
				uint64_t worst = s_gpu_us_worst.load(std::memory_order_relaxed);
				while (us > worst && !s_gpu_us_worst.compare_exchange_weak(worst, us, std::memory_order_relaxed))
					;
			}
		}

		// Null when the instrument is off or every timer is still in flight (that evaluate goes
		// untimed, which the count shows).
		GpuTimer *begin_gpu_timer(ID3D11DeviceContext *immediate)
		{
			if (config::log_level() < 2 || !s_ngx.device)
				return nullptr;
			read_gpu_timers(immediate);

			GpuTimer &timer = s_gpu_timers[s_gpu_timer_next];
			if (timer.pending)
				return nullptr;
			if (!timer.disjoint)
			{
				D3D11_QUERY_DESC desc = {};
				desc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
				s_ngx.device->CreateQuery(&desc, &timer.disjoint);
				desc.Query = D3D11_QUERY_TIMESTAMP;
				s_ngx.device->CreateQuery(&desc, &timer.begin);
				s_ngx.device->CreateQuery(&desc, &timer.end);
				if (!timer.disjoint || !timer.begin || !timer.end)
				{
					timer = {};
					return nullptr;
				}
			}
			immediate->Begin(timer.disjoint.Get());
			immediate->End(timer.begin.Get());
			return &timer;
		}

		void end_gpu_timer(ID3D11DeviceContext *immediate, GpuTimer &timer)
		{
			immediate->End(timer.end.Get());
			immediate->End(timer.disjoint.Get());
			timer.pending    = true;
			s_gpu_timer_next = (s_gpu_timer_next + 1) % k_gpu_timers;
		}

		// Deliberately does NOT drop s_ngx.output: ensure_feature must create the replacement before
		// the old one is released (see the comment at the CreateTexture2D call), so the old texture
		// has to stay alive across this. shutdown() drops it explicitly.
		void release_feature()
		{
			if (s_ngx.feature != nullptr)
			{
				NVSDK_NGX_D3D11_ReleaseFeature(s_ngx.feature);
				s_ngx.feature = nullptr;
			}
			// The sharpen scratch and the output's SRV are sized to the output, so they go with it.
			// The compiled shader is not - it survives every resolution change.
			s_ngx.output_srv.Reset();
			s_ngx.output_uav.Reset();
			s_ngx.pq_out_srv.Reset();
			s_ngx.sharpen_target.Reset();
			s_ngx.sharpen_uav.Reset();

			s_ngx.width         = 0;
			s_ngx.height        = 0;
			s_ngx.out_width     = 0;
			s_ngx.out_height    = 0;
			s_ngx.preset        = -1;
			s_ngx.flags         = 0;
			s_ngx.out_format    = DXGI_FORMAT_UNKNOWN;
			// The failure latch is NOT cleared here. It was, until P4-028 - and ensure_feature()
			// calls this immediately before reading the latch, so a failed creation was retried on
			// every frame. Releasing an object is not a reason to believe it would now succeed.
		}

		// ---- the failure latch (dlss.h) ----------------------------------------------------------
		//
		// The key is everything the capture can see before it commits to replacing a frame, so the
		// capture can decide "decline" without NGX: render size, display size, HDR, preset.
		struct FaultKey
		{
			uint32_t render_w = 0, render_h = 0, display_w = 0, display_h = 0;
			bool     hdr      = false;
			int      preset   = -1;

			bool operator==(const FaultKey &) const = default;
		};

		std::atomic<bool> s_faulted { false };   // the fast path: one load per capture
		std::mutex        s_fault_mutex;         // guards the two below
		FaultKey          s_fault_key;
		char              s_fault_what[160] = "";

		FaultKey key_now(uint32_t render_w, uint32_t render_h, bool hdr)
		{
			FaultKey key;
			key.render_w  = render_w;
			key.render_h  = render_h;
			key.display_w = status::display_width.load(std::memory_order_relaxed);
			key.display_h = status::display_height.load(std::memory_order_relaxed);
			key.hdr       = hdr;
			key.preset    = config::preset.load(std::memory_order_relaxed);
			return key;
		}

		// Render thread. Always-on warning: this is the one event a player's log must carry.
		void latch_fault(const FaultKey &key, const char *what)
		{
			{
				std::lock_guard<std::mutex> lock(s_fault_mutex);
				s_fault_key = key;
				std::snprintf(s_fault_what, sizeof(s_fault_what), "%s", what);
			}
			s_faulted.store(true, std::memory_order_release);
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "stopped - %s", what);
			log::warn("dlss: %s at %ux%u (display %ux%u%s, preset %d) - DLSS stands down and the "
			          "game's own TAA runs until the resolution, the preset or HDR changes, or "
			          "Enabled is ticked again", what, key.render_w, key.render_h, key.display_w,
				key.display_h, key.hdr ? ", HDR" : "", key.preset);
		}

		// [Debug] FaultInject: fail on purpose, once, after this many good evaluates - about ten
		// seconds of play - so the recovery path can be watched in a real session.
		constexpr uint32_t k_inject_after = 1200;

		// Is this a fixed-point [0,1] format? RCAS's peak term assumes it (rcas.hlsl); on an FP16
		// HDR output the maths is simply wrong, so the pass is skipped rather than guessed at.
		bool is_unorm(DXGI_FORMAT format)
		{
			switch (format)
			{
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return true;
			default:
				return false;
			}
		}

		// Sharpen `s_ngx.output`: RCAS reads a 5-tap cross so it cannot run in place, and the result is
		// left in the scratch target, which the caller then delivers instead. Returns the texture to
		// deliver - the untouched output if anything at all is not ready.
		//
		// The caller has already saved and restored the compute stage around the whole evaluate
		// (capture.cpp), so this borrows that and only has to unbind its own views afterwards so
		// nothing is still bound when the delivery copy reads them.
		ID3D11Resource *apply_post(ID3D11DeviceContext *immediate, float sharpness)
		{
			ID3D11Resource *unsharpened = s_ngx.output.Get();

			// P4-030: the game's vignette, taken out of DLSS's input at the lighting pass, goes back on here,
			// before RCAS, which then sharpens the re-vignetted image. The view over the output is made here
			// rather than borrowed from RCAS's block: at Sharpness 0 that block never runs (the DXVK sibling's
			// S6-062 shipped exactly that bug).
			ID3D11ShaderResourceView *post_src = nullptr;
			if (s_ngx.output && !s_ngx.output_srv &&
				FAILED(s_ngx.device->CreateShaderResourceView(s_ngx.output.Get(), nullptr, s_ngx.output_srv.ReleaseAndGetAddressOf())))
				s_ngx.output_srv.Reset();
			{
				ID3D11ShaderResourceView *vig_srv = nullptr;
				if (ID3D11Resource *v = vignette::apply(s_ngx.device.Get(), immediate, s_ngx.output.Get(),
					s_ngx.output_srv.Get(), &vig_srv))
				{
					unsharpened = v;
					post_src = vig_srv;
				}
			}

			if (sharpness <= 0.0f || s_ngx.sharpen_failed || !s_ngx.output)
				return unsharpened;

			// HDR: hand the shader paper white and it does an encode/decode round-trip so RCAS's
			// [0,1] peak assumption holds. 0 means UNORM, and the shader skips the round-trip.
			//
			// 2.5 is 200-nit paper white in scRGB, where 1.0 = 80 nits. A constant rather than a
			// setting: the game owns its own HDR calibration, this only has to put the sharpener in
			// roughly the right decade so the lobe limiter reasons about display-referred contrast.
			// If it ever needs to be exact it should come from the game's paper-white slider, not
			// from a new control of ours.
			//
			// P4-032: in HDR the output holds PQ code values (ARCHITECTURE §15) - a perceptual [0,1] signal, which is
			// what RCAS's [0,1] path is for; the scRGB round trip assumed linear light that was never there.
			const float paper_white = (is_unorm(s_ngx.out_format) || s_ngx.scene_pq) ? 0.0f : 2.5f;

			if (!s_ngx.sharpen_cs)
			{
				if (FAILED(s_ngx.device->CreateComputeShader(g_rcas_cs, sizeof(g_rcas_cs), nullptr,
					&s_ngx.sharpen_cs)))
				{
					s_ngx.sharpen_failed = true;
					log::warn("dlss: RCAS shader creation failed - sharpening disabled for this session");
					return unsharpened;
				}
				log::write("dlss: RCAS sharpen shader ready");
			}

			if (!s_ngx.sharpen_target || !s_ngx.sharpen_uav || !s_ngx.output_srv)
			{
				D3D11_TEXTURE2D_DESC desc = {};
				s_ngx.output->GetDesc(&desc);
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				desc.Usage     = D3D11_USAGE_DEFAULT;

				ComPtr<ID3D11Texture2D>           target;
				ComPtr<ID3D11UnorderedAccessView> uav;
				ComPtr<ID3D11ShaderResourceView>  srv;
				if (FAILED(s_ngx.device->CreateTexture2D(&desc, nullptr, &target)) ||
					FAILED(s_ngx.device->CreateUnorderedAccessView(target.Get(), nullptr, &uav)) ||
					FAILED(s_ngx.device->CreateShaderResourceView(s_ngx.output.Get(), nullptr, &srv)))
				{
					s_ngx.sharpen_failed = true;
					log::warn("dlss: RCAS scratch target creation failed at %ux%u - sharpening disabled",
						desc.Width, desc.Height);
					return unsharpened;
				}
				s_ngx.sharpen_target = target;
				s_ngx.sharpen_uav    = uav;
				s_ngx.output_srv     = srv;
				log::write("dlss: RCAS scratch ready %ux%u format=%u",
					desc.Width, desc.Height, static_cast<uint32_t>(desc.Format));
			}

			// The constant buffer is rebuilt only when the slider actually moves, not per frame.
			if (!s_ngx.sharpen_cb || s_ngx.sharpen_cb_value != sharpness ||
				s_ngx.sharpen_cb_paper_white != paper_white)
			{
				const float params[4] = { sharpness, paper_white, 0.0f, 0.0f };
				D3D11_BUFFER_DESC bd = {};
				bd.ByteWidth = sizeof(params);
				bd.Usage     = D3D11_USAGE_IMMUTABLE;
				bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				D3D11_SUBRESOURCE_DATA init = {};
				init.pSysMem = params;

				ComPtr<ID3D11Buffer> cb;
				if (FAILED(s_ngx.device->CreateBuffer(&bd, &init, &cb)))
				{
					s_ngx.sharpen_failed = true;
					log::warn("dlss: RCAS constant buffer creation failed - sharpening disabled");
					return unsharpened;
				}
				s_ngx.sharpen_cb       = cb;
				s_ngx.sharpen_cb_value = sharpness;
				s_ngx.sharpen_cb_paper_white = paper_white;
				log::write("dlss: RCAS strength -> %.0f%%%s", static_cast<double>(sharpness * 100.0f),
					paper_white > 0.0f ? " (HDR, paper white 2.5)" : s_ngx.scene_pq ? " (HDR, on the PQ values)" : "");
			}

			D3D11_TEXTURE2D_DESC desc = {};
			s_ngx.output->GetDesc(&desc);

			ID3D11ShaderResourceView  *srv = post_src ? post_src : s_ngx.output_srv.Get();
			ID3D11UnorderedAccessView *uav = s_ngx.sharpen_uav.Get();
			ID3D11Buffer              *cb  = s_ngx.sharpen_cb.Get();

			immediate->CSSetShader(s_ngx.sharpen_cs.Get(), nullptr, 0);
			immediate->CSSetShaderResources(0, 1, &srv);
			immediate->CSSetConstantBuffers(0, 1, &cb);
			immediate->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			immediate->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);

			// Unbind ours: the caller is about to CopyResource out of the scratch, and reading a
			// resource still bound as a UAV is a hazard rather than an untidiness.
			ID3D11ShaderResourceView  *null_srv = nullptr;
			ID3D11UnorderedAccessView *null_uav = nullptr;
			immediate->CSSetShaderResources(0, 1, &null_srv);
			immediate->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);

			return s_ngx.sharpen_target.Get();
		}
	}

	bool available()
	{
		return s_ngx.initialised && s_ngx.supported;
	}

	bool faulted()
	{
		return s_faulted.load(std::memory_order_acquire);
	}

	bool blocked(uint32_t render_width, uint32_t render_height, bool hdr)
	{
		if (!s_faulted.load(std::memory_order_acquire))
			return false;

		const FaultKey now = key_now(render_width, render_height, hdr);
		FaultKey failed;
		{
			std::lock_guard<std::mutex> lock(s_fault_mutex);
			if (now == s_fault_key)
				return true;
			failed = s_fault_key;
			s_faulted.store(false, std::memory_order_release);
		}

		log::write("dlss: configuration changed since the failure (%ux%u display %ux%u%s preset %d -> "
		           "%ux%u display %ux%u%s preset %d) - trying DLSS again",
			failed.render_w, failed.render_h, failed.display_w, failed.display_h, failed.hdr ? " HDR" : "",
			failed.preset, now.render_w, now.render_h, now.display_w, now.display_h, now.hdr ? " HDR" : "",
			now.preset);
		return false;
	}

	void clear_fault()
	{
		if (!s_faulted.exchange(false, std::memory_order_acq_rel))
			return;
		log::write("dlss: Enabled ticked again - trying DLSS again after the failure");
	}

	void request_reset()
	{
		s_ngx.needs_reset.store(true, std::memory_order_relaxed);
	}

	bool fault_text(char *out, size_t size)
	{
		if (out == nullptr || size == 0 || !s_faulted.load(std::memory_order_acquire))
			return false;
		std::lock_guard<std::mutex> lock(s_fault_mutex);
		std::snprintf(out, size, "%s", s_fault_what);
		return true;
	}

	const char *status_text()
	{
		return s_ngx.status;
	}

	bool initialise(ID3D11Device *device)
	{
		if (s_ngx.initialised) return true;
		if (s_ngx.init_failed) return false;
		if (device == nullptr) return false;

		// NGX looks for nvngx_dlss.dll here. Next to the exe is where we deploy it.
		const std::wstring directory = paths::game_dir();
		wchar_t *paths_list[] = { const_cast<wchar_t *>(directory.c_str()) };
		NVSDK_NGX_FeatureCommonInfo common = {};
		common.PathListInfo.Path   = paths_list;
		common.PathListInfo.Length = 1;

		const NVSDK_NGX_Result init = NVSDK_NGX_D3D11_Init_with_ProjectID(
			k_project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
			directory.c_str(), device, &common, NVSDK_NGX_Version_API);

		if (NVSDK_NGX_FAILED(init))
		{
			s_ngx.init_failed = true;
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "NGX init failed: %s (0x%08X)",
				result_text(init), static_cast<uint32_t>(init));
			log::warn("dlss: %s", s_ngx.status);
			log::warn("dlss: is nvngx_dlss.dll present next to ACOrigins.exe?");
			return false;
		}

		const NVSDK_NGX_Result params = NVSDK_NGX_D3D11_GetCapabilityParameters(&s_ngx.parameters);
		if (NVSDK_NGX_FAILED(params) || s_ngx.parameters == nullptr)
		{
			s_ngx.init_failed = true;
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "NGX parameters failed: %s",
				result_text(params));
			log::warn("dlss: %s", s_ngx.status);
			NVSDK_NGX_D3D11_Shutdown1(device);
			return false;
		}

		// Ask NGX whether DLSS is actually usable here rather than assuming an NVIDIA vendor ID is
		// enough - an old driver or a GPU without the hardware both report a vendor match.
		int supported = 0;
		s_ngx.parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &supported);
		s_ngx.supported = (supported != 0);

		if (!s_ngx.supported)
		{
			int needs_update = 0;
			s_ngx.parameters->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_update);
			std::snprintf(s_ngx.status, sizeof(s_ngx.status),
				"DLSS not available on this system%s", needs_update ? " - driver needs updating" : "");
			log::warn("dlss: %s", s_ngx.status);
		}
		else
		{
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "NGX ready");
		}

		s_ngx.device      = device;
		s_ngx.initialised = true;
		log::write("dlss: NGX initialised, SuperSampling_Available=%d, feature path=%ls",
			supported, directory.c_str());
		read_indicator();
		return true;
	}

	void shutdown()
	{
		release_feature();
		s_ngx.output.Reset();

		// The RCAS pass's own objects. release_feature() drops the ones sized to the output; these
		// three are not, so they used to outlive the device that created them. Harmless while a
		// session has one device - and a cross-device use the moment a game recreates its own, which
		// is a legal thing for a game to do. Dropped here, where the device reference is dropped.
		s_ngx.sharpen_cs.Reset();
		s_ngx.sharpen_cb.Reset();
		s_ngx.sharpen_cb_value       = -1.0f;
		s_ngx.sharpen_cb_paper_white = -1.0f;
		s_ngx.sharpen_failed         = false;

		// P4-032's objects belong to the device as well.
		s_ngx.pq_out.Reset();
		s_ngx.pq_decode_cs.Reset();
		s_ngx.pq_encode_cs.Reset();
		s_ngx.pq_cb.Reset();
		for (uint32_t i = 0; i < Runtime::k_pq_ring; ++i) { s_ngx.pq_in[i].Reset(); s_ngx.pq_in_uav[i].Reset(); }
		for (uint32_t i = 0; i < 8; ++i) { s_ngx.pq_src_srv[i].Reset(); s_ngx.pq_src_of[i] = nullptr; }
		s_ngx.pq        = false;
		s_ngx.scene_pq  = false;
		s_ngx.pq_failed = false;

		// The GPU timers' queries belong to the device too.
		for (GpuTimer &timer : s_gpu_timers)
			timer = {};
		s_gpu_timer_next = 0;

		if (s_ngx.parameters != nullptr)
		{
			NVSDK_NGX_D3D11_DestroyParameters(s_ngx.parameters);
			s_ngx.parameters = nullptr;
		}
		if (s_ngx.initialised && s_ngx.device)
			NVSDK_NGX_D3D11_Shutdown1(s_ngx.device.Get());

		s_ngx.device.Reset();
		s_ngx.initialised = false;
		s_ngx.init_failed = false;
		s_ngx.supported   = false;
		// A latched failure belonged to that device. The next one starts clean.
		s_faulted.store(false, std::memory_order_release);
		std::snprintf(s_ngx.status, sizeof(s_ngx.status), "shut down");
	}

	// Which quality level NGX is told about. It does NOT set the resolutions - InWidth and
	// InTargetWidth do that, and they are passed explicitly - but it selects which of the six preset
	// hints the runtime consults, so it has to roughly match the ratio or the preset the user chose
	// is read out of the wrong slot. We set all six to the same value anyway, which makes this
	// belt-and-braces; it is still worth getting right, because "all six" is a defence against a
	// mistake here rather than a licence to make one.
	NVSDK_NGX_PerfQuality_Value quality_for(uint32_t render, uint32_t display)
	{
		if (display == 0)
			return NVSDK_NGX_PerfQuality_Value_DLAA;
		const float ratio = static_cast<float>(render) / static_cast<float>(display);
		if (ratio >= 0.99f) return NVSDK_NGX_PerfQuality_Value_DLAA;
		if (ratio >= 0.63f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;      // 0.667
		if (ratio >= 0.54f) return NVSDK_NGX_PerfQuality_Value_Balanced;        // 0.58
		if (ratio >= 0.42f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;         // 0.5
		return NVSDK_NGX_PerfQuality_Value_UltraPerformance;                    // 0.333
	}

	ID3D11Resource *output_texture() { return s_ngx.output.Get(); }
	uint32_t        output_width()   { return s_ngx.out_width; }
	uint32_t        output_height()  { return s_ngx.out_height; }

	bool ensure_feature(ID3D11DeviceContext *immediate, uint32_t render_width, uint32_t render_height,
		uint32_t out_width, uint32_t out_height, bool hdr, bool pq)
	{
		if (!available() || immediate == nullptr || render_width == 0 || render_height == 0)
			return false;
		// P4-032: what `output` holds follows the scene, whether or not the decode below can run.
		s_ngx.scene_pq = pq;
		pq = pq && !s_ngx.pq_failed;

		// A caller that does not know the display size gets DLAA rather than a guess. Upscaling to
		// the wrong target is worse than not upscaling.
		if (out_width == 0 || out_height == 0 || out_width < render_width || out_height < render_height)
		{
			out_width  = render_width;
			out_height = render_height;
		}

		const int preset = config::preset.load();

		// MVLowRes says the motion vectors are at RENDER resolution, which is what our decode
		// produces in both modes - it runs over the game's own render-res motion texture. That flag
		// was already correct for DLAA and stays correct when the two resolutions diverge; it is
		// exactly the case it exists for.
		int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
		if (hdr)
			flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
		// P4-032 (ARCHITECTURE §15): linear input decoded from PQ. AutoExposure because the decoded scene has no
		// fixed exposure (eye adaptation is baked in before the LUT); offline, a fixed 1.0, 0.4 and auto were equally
		// clean for K, and preset L always uses AutoExposure anyway. The flag also recreates the feature when the
		// scene switches between PQ and not.
		if (pq)
			flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
		// NOT DepthInverted: ACO's depth is linear view-space, larger = farther (§5a).
		// NOT AutoExposure outside PQ mode: in SDR the TAA runs after the game's tonemapping, so exposure is 1.0.
		// NOT DoSharpening: removed by NVIDIA, does nothing - our RCAS pass handles it (§9a).

		if (s_ngx.feature != nullptr && s_ngx.width == render_width && s_ngx.height == render_height &&
			s_ngx.out_width == out_width && s_ngx.out_height == out_height &&
			s_ngx.preset == preset && s_ngx.flags == flags)
			return true;

		// Latched: a configuration that has failed is not retried as-is. The capture's blocked()
		// is what notices a change and lifts the latch; entries already queued before the failure
		// age out behind it without costing an NGX call each.
		if (s_faulted.load(std::memory_order_acquire))
			return false;

		const FaultKey key = key_now(render_width, render_height, hdr);

		release_feature();

		// The output texture is at DISPLAY resolution. Everything downstream - the RCAS scratch,
		// the output SRV, the delivery copy - inherits its size from this desc, so there is exactly
		// one place that decides how big the result is.
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width      = out_width;
		desc.Height     = out_height;
		desc.MipLevels  = 1;
		desc.ArraySize  = 1;
		desc.Format     = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage      = D3D11_USAGE_DEFAULT;
		desc.BindFlags  = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		// CREATE THE REPLACEMENT BEFORE RELEASING THE OLD ONE. This is the rule for every texture
		// handed to NGX, and it is not style. NGX's out-of-band D3D11 output path tracks resources
		// by object identity; release-then-create invites the runtime to hand the replacement the
		// pointer it just freed, and a stale identity on a fresh resource intermittently delivered
		// garbage after resolution and SDR<->HDR changes on the reference implementation. Creating
		// first guarantees a distinct object.
		ComPtr<ID3D11Texture2D> new_output;
		if (FAILED(s_ngx.device->CreateTexture2D(&desc, nullptr, &new_output)) || !new_output)
		{
			latch_fault(key, "the DLSS output texture could not be created");
			return false;
		}
		// P4-032: in PQ mode NGX writes FP16 linear into its own texture; CSEncode fills `output` from it. A failure
		// here falls back to the P4-031 behaviour for the session, not to vanilla.
		ComPtr<ID3D11Texture2D> new_pq_out;
		if (pq)
		{
			D3D11_TEXTURE2D_DESC pd = desc;
			pd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			if (FAILED(s_ngx.device->CreateTexture2D(&pd, nullptr, &new_pq_out)) || !new_pq_out)
			{
				log::warn("dlss: PQ-mode output creation failed at %ux%u - DLSS takes the PQ scene as before",
					out_width, out_height);
				s_ngx.pq_failed = true;
				pq = false;
				flags &= ~(NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure);
				if (hdr)
					flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
			}
		}
		s_ngx.output     = new_output;
		s_ngx.out_format = desc.Format;
		s_ngx.pq_out     = new_pq_out;
		s_ngx.pq         = pq;

		// The preset is set on every quality level: which one NGX consults depends on the perf
		// value, and setting only DLAA left the selector silently dead on the previous project.
		for (const auto hint : {
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality })
			NVSDK_NGX_Parameter_SetI(s_ngx.parameters, hint, preset);

		NVSDK_NGX_DLSS_Create_Params create = {};
		create.Feature.InWidth            = render_width;
		create.Feature.InHeight           = render_height;
		create.Feature.InTargetWidth      = out_width;
		create.Feature.InTargetHeight     = out_height;
		create.Feature.InPerfQualityValue = quality_for(render_width, out_width);
		create.InFeatureCreateFlags       = flags;
		create.InEnableOutputSubrects     = false;

		NVSDK_NGX_Result result =
			NGX_D3D11_CREATE_DLSS_EXT(immediate, &s_ngx.feature, s_ngx.parameters, &create);

		// FaultInject=2: the first creation after ~10 s of DLSS fails, as though NGX had refused
		// it. A creation only happens on a configuration change, so the tester triggers it by
		// changing the preset. The feature that did get created is released, exactly as a real
		// refusal would leave nothing behind.
		if (config::fault_inject() == 2 && !s_ngx.injected && s_ngx.evaluates_ok >= k_inject_after &&
			NVSDK_NGX_SUCCEED(result))
		{
			s_ngx.injected = true;
			release_feature();
			result = NVSDK_NGX_Result_FAIL_UnableToInitializeFeature;
			log::warn("dlss: [Debug] FaultInject=2 - failing this feature creation on purpose");
		}

		if (NVSDK_NGX_FAILED(result) || s_ngx.feature == nullptr)
		{
			if (s_ngx.feature != nullptr)
				release_feature();
			s_ngx.output.Reset();
			char what[128];
			std::snprintf(what, sizeof(what), "feature creation failed: %s (0x%08X)",
				result_text(result), static_cast<uint32_t>(result));
			latch_fault(key, what);
			return false;
		}

		s_ngx.width      = render_width;
		s_ngx.height     = render_height;
		s_ngx.out_width  = out_width;
		s_ngx.out_height = out_height;
		s_ngx.preset = preset;
		s_ngx.flags  = flags;
		// A brand-new feature has no history, but it also inherits nothing that says so. Ask for a
		// reset on its first evaluate: without it the first frame after a resolution, preset or
		// colour-mode change reprojects against whatever the network was left holding.
		s_ngx.needs_reset.store(true, std::memory_order_relaxed);

		// The status string is what the overlay and every periodic log line report, so it has to say
		// which mode is actually running. "DLAA <render size>" while the game stretches the result
		// afterwards is exactly how bug B8 hid in plain sight for three runs.
		const char *const colour = pq ? " HDR (PQ->linear)" : (hdr || s_ngx.scene_pq) ? " HDR" : "";
		if (out_width == render_width && out_height == render_height)
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "DLAA %ux%u preset %s%s",
				render_width, render_height, config::preset_label_of(preset), colour);
		else
			std::snprintf(s_ngx.status, sizeof(s_ngx.status), "UPSCALING %ux%u -> %ux%u preset %s%s",
				render_width, render_height, out_width, out_height,
				config::preset_label_of(preset), colour);
		log::write("dlss: feature created - %s (flags 0x%X)", s_ngx.status, flags);
		read_indicator();   // it can be switched while the game runs; this logs only a change
		return true;
	}

	bool evaluate(ID3D11DeviceContext *immediate, const EvaluateParams &params, ID3D11Resource **out_color)
	{
		if (!available() || s_ngx.feature == nullptr || s_faulted.load(std::memory_order_acquire)) return false;
		if (immediate == nullptr || out_color == nullptr) return false;
		if (params.color == nullptr || params.depth == nullptr || params.motion == nullptr) return false;
		if (params.render_width != s_ngx.width || params.render_height != s_ngx.height) return false;

		// P4-032: the PQ scene decoded to linear in the next ring slot, recorded on this context before the evaluate.
		ID3D11Resource *color = params.color;
		if (s_ngx.pq)
		{
			color = pq_decode(immediate, params.color, params.render_width, params.render_height);
			if (color == nullptr)
				return false;
		}

		NVSDK_NGX_D3D11_DLSS_Eval_Params eval = {};
		eval.Feature.pInColor  = color;
		eval.Feature.pInOutput = s_ngx.pq ? s_ngx.pq_out.Get() : s_ngx.output.Get();
		// InSharpness deliberately left at 0: NVIDIA removed DLSS's sharpening and the SDK marks it
		// deprecated. Ours is a separate RCAS pass (§9a). Setting it here would be a dead control.
		eval.pInDepth          = params.depth;
		eval.pInMotionVectors  = params.motion;
		eval.pInExposureTexture = params.exposure;
		// pInBiasCurrentColorMask deliberately left null. Run 14 measured it ARRIVING and being
		// ignored by preset K, with the resolve logged by name so "ignored" could be distinguished
		// from "never arrived"; the plumbing came out in P3-023. See ARCHITECTURE.md §11f.

		eval.InJitterOffsetX = params.jitter_x;
		eval.InJitterOffsetY = params.jitter_y;
		eval.InRenderSubrectDimensions.Width  = params.render_width;
		eval.InRenderSubrectDimensions.Height = params.render_height;
		const bool reset_requested = s_ngx.needs_reset.exchange(false, std::memory_order_relaxed);
		eval.InReset = (params.reset || reset_requested) ? 1 : 0;

		// The subrect we declare against what the inputs actually are. Every base is zero and the
		// dimensions come from the colour texture, so there is probably nothing here - but "probably
		// nothing" had been assumed for the whole life of the integration, and if these disagree by
		// a single pixel the frame edge is exactly where it would show. One line per resolution
		// change, then silent - and skipped outright with no log open: the three texture queries
		// below fed nothing but this line, and ran every frame at the shipping LogLevel=0.
		if (log::is_open())
		{
			const auto dims = [](ID3D11Resource *r, uint32_t &w, uint32_t &h, uint32_t &fmt) {
				w = h = fmt = 0;
				if (r == nullptr) return;
				ComPtr<ID3D11Texture2D> t;
				if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&t))) && t)
				{
					D3D11_TEXTURE2D_DESC d = {};
					t->GetDesc(&d);
					w = d.Width; h = d.Height; fmt = static_cast<uint32_t>(d.Format);
				}
			};
			uint32_t cw, ch, cf, dw, dh, df, mw, mh, mf;
			dims(params.color,  cw, ch, cf);
			dims(params.depth,  dw, dh, df);
			dims(params.motion, mw, mh, mf);
			log::on_change("ngx-subrect",
				"dlss: subrect %ux%u @0,0 | colour %ux%u/%u depth %ux%u/%u motion %ux%u/%u",
				params.render_width, params.render_height,
				cw, ch, cf, dw, dh, df, mw, mh, mf);
		}

		// The motion-vector transform. Two jobs in one pair of numbers: convert our decoded UV-space
		// vectors to the pixels NGX wants, and reconcile the two conventions.
		//
		// SETTLED. Do not make this adjustable again, and do not negate in the decode shader as
		// well - that cancels out and produces motion pointing the wrong way. Four independent
		// confirmations of this exact sign:
		//   1. the game samples history at (uv - mv)  [TAA asm line 485, shader dumped by us],
		//      so its vector is (current - previous);
		//   2. NGX adds the vector to the current position to reach the previous one
		//      [DLSS Programming Guide §3.6], so it wants (previous - current);
		//   3. a shipping implementation on this exact game uses -width/-height;
		//   4. the dlss-modding bug catalog, B3: "-1/-1 scales are almost always wrong".
		//
		// Exactly one negation converts one convention to the other, and this is it. P3-014 smeared
		// anyway and cost a build spent on an invert toggle; the cause was elsewhere entirely -
		// t87 is invalid at far depth (B4), fixed in P3-016 and confirmed in run 13.
		eval.InMVScaleX = -static_cast<float>(params.render_width);
		eval.InMVScaleY = -static_cast<float>(params.render_height);

		eval.InPreExposure   = 1.0f;
		eval.InExposureScale = 1.0f;

		// An early `Flush()` here was the playbook's suggested mitigation for the internal sync -
		// hand the GPU the frame's backlog so the rendezvous has less to wait on. Removed in
		// P3-023: user-tested on this stack, no measurable difference either way, exactly as the
		// reference predicted. The damage is the rendezvous itself, not its duration, and flushing
		// early only moves the same wait rather than removing it. Do not re-add it.

		GpuTimer *const gpu_timer = begin_gpu_timer(immediate);

		LARGE_INTEGER eval_begin;
		QueryPerformanceCounter(&eval_begin);

		NVSDK_NGX_Result result =
			NGX_D3D11_EVALUATE_DLSS_EXT(immediate, s_ngx.feature, s_ngx.parameters, &eval);

		if (gpu_timer != nullptr)
			end_gpu_timer(immediate, *gpu_timer);

		// FaultInject=1: one evaluate, ~10 s into DLSS, reports failure. The NGX call above really
		// ran; only its verdict is replaced, which is all the recovery path can see anyway.
		if (config::fault_inject() == 1 && !s_ngx.injected && s_ngx.evaluates_ok >= k_inject_after &&
			NVSDK_NGX_SUCCEED(result))
		{
			s_ngx.injected = true;
			result = NVSDK_NGX_Result_FAIL_UnableToInitializeFeature;
			log::warn("dlss: [Debug] FaultInject=1 - failing this evaluate on purpose");
		}

		{
			LARGE_INTEGER eval_end;
			QueryPerformanceCounter(&eval_end);
			const int64_t ticks = eval_end.QuadPart - eval_begin.QuadPart;
			if (ticks > 0)
			{
				s_eval_ticks.fetch_add(static_cast<uint64_t>(ticks), std::memory_order_relaxed);
				s_eval_calls.fetch_add(1, std::memory_order_relaxed);
				uint64_t worst = s_eval_worst.load(std::memory_order_relaxed);
				while (static_cast<uint64_t>(ticks) > worst &&
					!s_eval_worst.compare_exchange_weak(worst, static_cast<uint64_t>(ticks),
						std::memory_order_relaxed))
					; // someone raised it first; re-read and retry
			}
		}

		if (NVSDK_NGX_FAILED(result))
		{
			// One failure poisons the feature: it is released, so a retry builds a fresh one, and
			// the configuration is latched, so nothing retries until something changes. Retrying
			// every frame would cost an NGX call a frame against a result already known.
			//
			// The key is taken BEFORE the release, which zeroes the dimensions it is built from.
			const FaultKey key = key_now(s_ngx.width, s_ngx.height,
				(s_ngx.flags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0);
			release_feature();
			char what[128];
			std::snprintf(what, sizeof(what), "evaluate failed: %s (0x%08X)",
				result_text(result), static_cast<uint32_t>(result));
			latch_fault(key, what);
			return false;
		}

		++s_ngx.evaluates_ok;

		// P4-032: back to PQ before the vignette, RCAS and the delivery read `output`.
		if (s_ngx.pq)
		{
			if (!pq_encode(immediate))
				return false;
			log::once("pq-mode", "dlss: the scene is PQ - DLSS evaluates it decoded to linear (IsHDR + AutoExposure) "
				"and the result is re-encoded to PQ (P4-032)");
		}

		// The post pass: RCAS sharpening, applied to the DLSS result before the game composites its
		// UI - so the HUD is never sharpened. Returns the untouched output when sharpness is 0, or
		// when any part of the pass failed to build.
		*out_color = apply_post(immediate, config::sharpness.load(std::memory_order_relaxed));
		return true;
	}

	EvalTiming timing_snapshot_and_reset()
	{
		EvalTiming out;
		const uint64_t ticks = s_eval_ticks.exchange(0, std::memory_order_relaxed);
		const uint64_t worst = s_eval_worst.exchange(0, std::memory_order_relaxed);
		out.calls   = s_eval_calls.exchange(0, std::memory_order_relaxed);

		const double to_ms = 1000.0 / static_cast<double>(qpc_frequency());
		out.worst_ms = static_cast<double>(worst) * to_ms;
		// Guard the denominator. A mean printed from zero calls is exactly the class of diagnostic
		// that reports a value it never measured.
		out.mean_ms = out.calls != 0 ? (static_cast<double>(ticks) * to_ms) / out.calls : 0.0;

		const uint64_t gpu_us = s_gpu_us.exchange(0, std::memory_order_relaxed);
		out.gpu_timed    = s_gpu_timed.exchange(0, std::memory_order_relaxed);
		out.gpu_worst_ms = static_cast<double>(s_gpu_us_worst.exchange(0, std::memory_order_relaxed)) / 1000.0;
		out.gpu_mean_ms  = out.gpu_timed != 0 ? static_cast<double>(gpu_us) / 1000.0 / out.gpu_timed : 0.0;
		return out;
	}

	Indicator indicator_state()
	{
		return s_indicator.load(std::memory_order_relaxed);
	}

	uint32_t indicator_value()
	{
		return s_indicator_value.load(std::memory_order_relaxed);
	}
}
