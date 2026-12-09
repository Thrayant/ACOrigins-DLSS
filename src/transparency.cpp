#include "transparency.h"
#include <reshade.hpp>
#include "config.h"
#include "dlss.h"
#include "dxbc_patch.h"
#include "log.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <array>
#include <memory>
#include <mutex>

#include <wrl/client.h>

namespace dlssdx11::transparency
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		// ---- 1. per-sample permutations, by the game's shader handle --------------------------------------------
		//
		// Looked up on every pixel-shader bind of the frame, so the read side is lock-free: open addressing over
		// atomics, writers (init/destroy, on the game's loading threads) serialised by s_table_mutex. The table owns
		// one reference to each patched shader; the context's binding holds its own while it is bound.
		constexpr size_t   k_slots = 8192;           // power of two
		constexpr size_t   k_probe = 64;
		constexpr uint64_t k_tomb  = ~0ull;
		struct Slot { std::atomic<uint64_t> key{ 0 }; std::atomic<ID3D11PixelShader *> ps{ nullptr }; };
		Slot                   s_table[k_slots];
		std::mutex             s_table_mutex;
		std::atomic<uint32_t>  s_patched{ 0 }, s_failed{ 0 };
		std::atomic<uint64_t>  s_swaps{ 0 };

		inline size_t slot_of(uint64_t key) { return static_cast<size_t>(((key >> 4) * 0x9E3779B97F4A7C15ull) >> 51) & (k_slots - 1); }

		// ---- 2. the transparency pass's PassParams --------------------------------------------------------------
		//
		// Float indices into the 2048-byte PassParams (column-major matrices: element (r,c) at base + 4c + r), read
		// from capture1.rdc's reflection: worldToView 48, worldToViewPrevFrame 64, projMatrix 80, viewProj 96,
		// viewNoTranslationProj 112, viewProjPrevFrame 128, viewNoTranslationProjPrevFrame 144, vPosToUV 168,
		// gradientAdjustMipBias 220, RevProjParams.ClipXYZToViewPos 228, RevProjParams.ClipXYZToWorldPos 244.
		constexpr uint32_t k_pass_params_bytes = 2048;
		constexpr int k_w2v = 48, k_w2v_prev = 64, k_proj = 80, k_vp = 96, k_vntp = 112, k_vp_prev = 128,
		              k_vntp_prev = 144, k_uv = 168, k_mip_bias = 220, k_c2v = 228, k_c2w = 244;
		inline constexpr int E(int base, int r, int c) { return base + c * 4 + r; }

		// Size of a buffer by handle: a direct-mapped cache, because this engine maps buffers thousands of times a
		// frame. Packed (handle << 16 | min(size, 0xFFFF)) so a slot is one atomic. A positive answer is re-checked
		// with a real query before a map is redirected (a recycled address must never get a 2 KB copy); a stale
		// negative only means one buffer goes unpatched until destroy_resource clears it.
		constexpr size_t k_size_slots = 4096;
		std::atomic<uint64_t> s_sizes[k_size_slots];
		inline size_t size_slot(uint64_t h) { return static_cast<size_t>((h >> 4) * 0x9E3779B97F4A7C15ull >> 52) & (k_size_slots - 1); }

		// Redirected maps, per thread (a deferred context is recorded by one thread; Map and Unmap pair on it). A slot
		// keeps its block until its Unmap: the game writes through the pointer it was handed, so blocks never move.
		struct OpenMap { uint64_t handle; void *real; };
		constexpr int k_open = 8;
		struct Shadows
		{
			OpenMap open[k_open] = {};   // handle 0 = free
			int     count = 0;           // slots in use
			float   block[k_open][k_pass_params_bytes / 4];
		};
		thread_local Shadows *t_shadows = nullptr;

		// ---- 3. pairing the jitter by EXECUTION order (S6-067) ---------------------------------------------------
		//
		// S6-066 applied the newest jittered PassParams seen on ANY recording thread: 13% agreement in game, i.e.
		// chance for an 8-phase sequence. The particle list holds no jittered PassParams of its own (capture1.rdc)
		// and the game records its lists on several threads in no fixed order. Lists EXECUTE in frame order on the
		// immediate context, so the pairing moves there:
		//   record time  - a list notes the jitter of the jittered PassParams written while it was recorded (this
		//                  thread's note, attached at close_command_list); the particle pass gets one of OUR constant
		//                  buffers at slot 1 in place of each transparency PassParams it binds (the game binds slot 1
		//                  once per pass), and the list keeps those PassParams' contents;
		//   execute time - ReShade raises execute_secondary_command_list BEFORE the real ExecuteCommandList: a list
		//                  with a jitter sets the frame's jitter; a particle list's contents + that jitter go into our
		//                  buffers by UpdateSubresource, which the GPU reads when the list runs.
		using Block = std::array<float, k_pass_params_bytes / 4>;
		constexpr int k_buffers = 4;                       // transparency PassParams bound per list (capture: 1 of 3)

		struct Pending { uint64_t handle = 0; std::shared_ptr<Block> data; };
		struct Tls
		{
			bool    has_j = false; float jx = 0, jy = 0, w = 0, h = 0;   // jittered PassParams written in this list
			Pending pending[k_buffers];                                  // transparency PassParams awaiting their bind
			int     pending_count = 0;
			int     next_buffer = 0;                                     // our buffers used by this list
		};
		thread_local Tls t_rec;

		struct Bound { int buffer = -1; std::shared_ptr<Block> data; };
		struct __declspec(uuid("3c8e5a41-7b2d-4f19-9e60-5d1a2b7c8e44")) ListData
		{
			bool  has_j = false; float jx = 0, jy = 0, w = 0, h = 0;
			Bound bound[k_buffers];
			bool  has_taa = false; float taa_x = 0, taa_y = 0;
		};

		std::mutex           s_buffer_mutex;
		ComPtr<ID3D11Buffer> s_buffers[k_buffers];

		// The render thread's view (immediate-context executes only).
		bool  s_frame_valid = false; float s_frame_jx = 0, s_frame_jy = 0, s_frame_w = 0, s_frame_h = 0;
		// What this frame's particles were given (NDC) and the render size it refers to (twice the pass's own size).
		bool  s_used_valid = false;  float s_used_jx = 0, s_used_jy = 0, s_used_w = 0, s_used_h = 0;

		std::atomic<uint64_t> s_seen{ 0 }, s_bound{ 0 }, s_written{ 0 }, s_jittered{ 0 }, s_no_frame{ 0 }, s_redirected{ 0 };
		// S6-068: the check learns each axis's sign on its own. S6-066/067 required ONE sign for both axes and converted
		// with the size of whichever pass left the note: a per-axis convention difference matches only on the Halton
		// phase whose x is 0 - 1 frame in 8, the 13% of S6-066 - whatever the jitter given.
		std::atomic<uint64_t> s_pair_checks{ 0 }, s_pair_combo[4] = {};   // (x+,y+) (x-,y+) (x+,y-) (x-,y-)
		std::atomic<float>    s_last_used_x{ 0 }, s_last_used_y{ 0 }, s_last_taa_x{ 0 }, s_last_taa_y{ 0 };

		bool valid_size(float s) { return s >= 16.f && s <= 16384.f && s == std::floor(s); }

		bool jitter_wanted()
		{
			// S6-070 (§68): always, while DLSS runs - the game's own TAA expects these pixels unjittered.
			return config::enabled.load(std::memory_order_relaxed) && dlss::available();
		}

		// The jitter's seven matrices (DECISIONS §64): applying the opaque pass's J to the transparency buffer of
		// capture1.rdc reproduces the opaque buffer's matrices exactly.
		void apply_jitter(float *f, float jx, float jy)
		{
			f[E(k_proj, 2, 0)] = jx;
			f[E(k_proj, 2, 1)] = jy;
			const float J[2] = { jx, jy };
			for (int c = 0; c < 2; ++c)
			{
				for (int r = 0; r < 4; ++r) f[E(k_vp, r, c)]      += f[E(k_w2v, r, 2)] * J[c];
				for (int r = 0; r < 3; ++r) f[E(k_vntp, r, c)]    += f[E(k_w2v, r, 2)] * J[c];
				for (int r = 0; r < 4; ++r) f[E(k_vp_prev, r, c)] += f[E(k_w2v_prev, r, 2)] * J[c];
				for (int r = 0; r < 3; ++r) f[E(k_vntp_prev, r, c)] += f[E(k_w2v_prev, r, 2)] * J[c];
			}
			f[E(k_c2v, 3, 0)] += jx * f[E(k_c2v, 0, 0)];
			f[E(k_c2v, 3, 1)] += jy * f[E(k_c2v, 1, 1)];
			for (int k = 0; k < 4; ++k)
				f[E(k_c2w, 3, k)] += jx * f[E(k_c2w, 0, k)] + jy * f[E(k_c2w, 1, k)];
		}

		// A PassParams written by the game, in our cached shadow, at its Unmap (the recording thread). Never modified.
		void on_pass_params(const float *f, uint64_t handle)
		{
			// A perspective main-view projection (shadow cascades are orthographic, cube faces have other p00/p11).
			const bool perspective = f[E(k_proj, 2, 3)] == -1.f && f[E(k_proj, 3, 3)] == 0.f && f[E(k_proj, 0, 0)] > 0.f &&
				f[E(k_proj, 1, 1)] > 0.f && f[E(k_proj, 3, 2)] > 0.f && f[E(k_proj, 1, 0)] == 0.f && f[E(k_proj, 0, 1)] == 0.f &&
				f[E(k_proj, 3, 0)] == 0.f && f[E(k_proj, 3, 1)] == 0.f;
			if (!perspective)
				return;
			const float w = f[k_uv + 2], h = f[k_uv + 3];
			if (!valid_size(w) || !valid_size(h) || std::fabs(f[k_uv] * w - 1.f) > 1e-3f || std::fabs(f[k_uv + 1] * h - 1.f) > 1e-3f)
				return;
			const float jx = f[E(k_proj, 2, 0)], jy = f[E(k_proj, 2, 1)];
			const float mip = f[k_mip_bias];

#ifndef ACOFG_NO_LOGGING
			{
				char key[96];
				std::snprintf(key, sizeof(key), "tp-census-%.0fx%.0f-mip%.0f-%s", w, h, mip, (jx != 0.f || jy != 0.f) ? "jit" : "nojit");
				log::once(key, "transparency: PassParams census - perspective pass %.0fx%.0f, gradientAdjustMipBias %+.0f, %s "
					"(p00 %.5f p11 %.5f)", w, h, mip, (jx != 0.f || jy != 0.f) ? "JITTERED" : "unjittered",
					f[E(k_proj, 0, 0)], f[E(k_proj, 1, 1)]);
			}
#endif
			if (jx != 0.f || jy != 0.f)
			{
				if (std::fabs(jx) * w > 2.f || std::fabs(jy) * h > 2.f)
					return;   // more than a pixel: not a TAA jitter
				t_rec.has_j = true; t_rec.jx = jx; t_rec.jy = jy; t_rec.w = w; t_rec.h = h;
				return;
			}

			// A transparency-pass PassParams: unjittered, its quads two render pixels wide (half-size MSAA target).
			if (mip != -1.f)
				return;
			s_seen.fetch_add(1, std::memory_order_relaxed);
			if (!jitter_wanted())
				return;
			Pending *slot = nullptr;
			for (int i = 0; i < t_rec.pending_count; ++i)
				if (t_rec.pending[i].handle == handle) slot = &t_rec.pending[i];
			if (slot == nullptr)
			{
				if (t_rec.pending_count >= k_buffers)
					return;
				slot = &t_rec.pending[t_rec.pending_count++];
			}
			slot->handle = handle;
			slot->data = std::make_shared<Block>();
			std::memcpy(slot->data->data(), f, k_pass_params_bytes);
		}

		ListData *list_data(reshade::api::command_list *cmd_list, bool create)
		{
			if (cmd_list == nullptr)
				return nullptr;
			ListData *d = cmd_list->get_private_data<ListData>();
			if (d == nullptr && create)
				d = cmd_list->create_private_data<ListData>();
			return d;
		}

		ID3D11Buffer *buffer(ID3D11DeviceContext *ctx, int index)
		{
			std::lock_guard<std::mutex> lock(s_buffer_mutex);
			if (!s_buffers[index])
			{
				ComPtr<ID3D11Device> dev;
				ctx->GetDevice(dev.GetAddressOf());
				D3D11_BUFFER_DESC d = {};
				d.ByteWidth = k_pass_params_bytes; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				if (!dev || FAILED(dev->CreateBuffer(&d, nullptr, s_buffers[index].GetAddressOf())))
				{
					log::once("tp-buffer-fail", "transparency: constant buffer creation failed - the particles stay unjittered");
					return nullptr;
				}
			}
			return s_buffers[index].Get();
		}
	}

#ifdef ACOFG_TRANSPARENCY_TEST
	// tools/transparency-test: the classification and patch on one PassParams, as the Unmap would run them.
	void test_pass_params(float *f, uint64_t handle) { on_pass_params(f, handle); }
	void test_apply_jitter(float *f, float jx, float jy) { apply_jitter(f, jx, jy); }
	void test_take_pending(float *out, uint64_t *handle)
	{
		*handle = t_rec.pending_count ? t_rec.pending[0].handle : 0;
		if (t_rec.pending_count) std::memcpy(out, t_rec.pending[0].data->data(), k_pass_params_bytes);
		std::printf("  thread note: jitter %s %.7f/%.7f (%.0fx%.0f), %d transparency PassParams pending\n",
			t_rec.has_j ? "yes" : "no", t_rec.jx, t_rec.jy, t_rec.w, t_rec.h, t_rec.pending_count);
		t_rec = Tls();
	}
#endif

	// ---- shaders -------------------------------------------------------------------------------------------------

	void on_init_pixel_shader(ID3D11Device *native, const void *code, size_t size, uint64_t handle)
	{
		if (native == nullptr || code == nullptr || size == 0 || handle == 0)
			return;
		const auto *p = static_cast<const uint8_t *>(code);
		// The sprite-particle family (its per-texel and per-sample permutations both bind Splash_cbuffer at b5).
		if (!dxbc::contains(p, size, "Splash_cbuffer") || !dxbc::contains(p, size, "PassParams_cbuffer"))
			return;
		dxbc::PatchResult r;
		if (!dxbc::patch_to_sample_rate(p, size, r))
			return;   // already per-sample, or not a shape we patch
		ComPtr<ID3D11PixelShader> ps;
		if (FAILED(native->CreatePixelShader(r.code.data(), r.code.size(), nullptr, ps.GetAddressOf())) || !ps)
		{
			s_failed.fetch_add(1, std::memory_order_relaxed);
			log::once("tp-create-fail", "transparency: CreatePixelShader refused a per-sample permutation - that material stays per-texel");
			return;
		}
		std::lock_guard<std::mutex> lock(s_table_mutex);
		size_t pos = slot_of(handle);
		size_t free_pos = SIZE_MAX;
		for (size_t i = 0; i < k_probe; ++i, pos = (pos + 1) & (k_slots - 1))
		{
			const uint64_t key = s_table[pos].key.load(std::memory_order_relaxed);
			if (key == handle)
			{
				// A recycled handle we missed the destroy of: replace.
				ID3D11PixelShader *old = s_table[pos].ps.exchange(ps.Detach(), std::memory_order_acq_rel);
				if (old) old->Release();
				return;
			}
			if ((key == 0 || key == k_tomb) && free_pos == SIZE_MAX)
				free_pos = pos;
			if (key == 0)
				break;
		}
		if (free_pos == SIZE_MAX)
		{
			s_failed.fetch_add(1, std::memory_order_relaxed);
			log::once("tp-table-full", "transparency: shader table full - further materials stay per-texel");
			return;
		}
		s_table[free_pos].ps.store(ps.Detach(), std::memory_order_relaxed);
		s_table[free_pos].key.store(handle, std::memory_order_release);
		const uint32_t n = s_patched.fetch_add(1, std::memory_order_relaxed) + 1;
		if (n <= 3 || (n & (n - 1)) == 0)
			log::write("transparency: per-sample permutation #%u (%d inputs to sample rate, %d samples biased, %zu -> %zu B)",
				n, r.inputs, r.samples, size, r.code.size());
	}

	void on_destroy_pipeline(uint64_t handle)
	{
		if (handle == 0 || s_patched.load(std::memory_order_relaxed) == 0)
			return;
		std::lock_guard<std::mutex> lock(s_table_mutex);
		size_t pos = slot_of(handle);
		for (size_t i = 0; i < k_probe; ++i, pos = (pos + 1) & (k_slots - 1))
		{
			const uint64_t key = s_table[pos].key.load(std::memory_order_relaxed);
			if (key == 0)
				return;
			if (key == handle)
			{
				ID3D11PixelShader *old = s_table[pos].ps.exchange(nullptr, std::memory_order_acq_rel);
				s_table[pos].key.store(k_tomb, std::memory_order_release);
				if (old) old->Release();
				return;
			}
		}
	}

	ID3D11PixelShader *replacement_for(uint64_t handle)
	{
		if (handle == 0)   // S6-070 (§68): always on
			return nullptr;
		size_t pos = slot_of(handle);
		for (size_t i = 0; i < k_probe; ++i, pos = (pos + 1) & (k_slots - 1))
		{
			const uint64_t key = s_table[pos].key.load(std::memory_order_acquire);
			if (key == handle)
			{
				ID3D11PixelShader *ps = s_table[pos].ps.load(std::memory_order_acquire);
				if (ps) s_swaps.fetch_add(1, std::memory_order_relaxed);
				return ps;
			}
			if (key == 0)
				return nullptr;
		}
		return nullptr;
	}

	// ---- PassParams ------------------------------------------------------------------------------------------------

	void on_map(reshade::api::device *dev, uint64_t handle, reshade::api::map_access access, void **data)
	{
		if (data == nullptr || *data == nullptr || dev == nullptr || access != reshade::api::map_access::write_discard)
			return;
		if (!jitter_wanted())
			return;
		std::atomic<uint64_t> &cell = s_sizes[size_slot(handle)];
		const uint64_t packed = cell.load(std::memory_order_relaxed);
		if ((packed >> 16) != (handle & 0x0000FFFFFFFFFFFFull))
		{
			const auto desc = dev->get_resource_desc(reshade::api::resource{ handle });
			const uint32_t size = desc.type == reshade::api::resource_type::buffer
				? static_cast<uint32_t>(desc.buffer.size < 0xFFFF ? desc.buffer.size : 0xFFFF) : 0;
			cell.store(((handle & 0x0000FFFFFFFFFFFFull) << 16) | size, std::memory_order_relaxed);
			if (size != k_pass_params_bytes)
				return;
		}
		else if ((packed & 0xFFFF) != k_pass_params_bytes)
			return;
		else
		{
			// A cached yes: confirm before handing the game a 2 KB block for this mapping.
			const auto desc = dev->get_resource_desc(reshade::api::resource{ handle });
			if (desc.type != reshade::api::resource_type::buffer || desc.buffer.size != k_pass_params_bytes)
			{
				cell.store(0, std::memory_order_relaxed);
				return;
			}
		}
		if (t_shadows == nullptr)
			t_shadows = new (std::nothrow) Shadows();   // per thread, for the life of the process
		Shadows *s = t_shadows;
		if (s == nullptr || s->count >= k_open)
			return;
		int free_slot = -1;
		for (int i = 0; i < k_open; ++i)
		{
			if (s->open[i].handle == handle)
				return;   // mapped twice on this thread without an Unmap: leave it alone
			if (s->open[i].handle == 0 && free_slot < 0)
				free_slot = i;
		}
		if (free_slot < 0)
			return;
		s->open[free_slot] = { handle, *data };
		++s->count;
		*data = s->block[free_slot];
		s_redirected.fetch_add(1, std::memory_order_relaxed);
	}

	void on_unmap(uint64_t handle)
	{
		// Runs whatever the switches say now: a redirected map must always reach the real mapping.
		Shadows *s = t_shadows;
		if (s == nullptr || s->count == 0)
			return;
		for (int i = 0; i < k_open; ++i)
		{
			if (s->open[i].handle != handle)
				continue;
			const float *f = s->block[i];
			std::memcpy(s->open[i].real, f, k_pass_params_bytes);
			on_pass_params(f, handle);
			s->open[i] = {};
			--s->count;
			return;
		}
	}

	void on_destroy_resource(uint64_t handle)
	{
		std::atomic<uint64_t> &cell = s_sizes[size_slot(handle)];
		if ((cell.load(std::memory_order_relaxed) >> 16) == (handle & 0x0000FFFFFFFFFFFFull))
			cell.store(0, std::memory_order_relaxed);
	}

	// ---- command lists (S6-067) -------------------------------------------------------------------------------------

	void on_draw(reshade::api::command_list *cmd_list)
	{
		Tls &t = t_rec;
		if (t.pending_count == 0 || cmd_list == nullptr)
			return;   // the whole cost for every draw but the few after a transparency PassParams
		if (cmd_list->get_device() == nullptr || cmd_list->get_device()->get_api() != reshade::api::device_api::d3d11)
			return;
		auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
		if (ctx == nullptr)
			return;
		ID3D11Buffer *bound = nullptr;
		ctx->VSGetConstantBuffers(1, 1, &bound);
		if (bound == nullptr)
			return;
		const uint64_t handle = reinterpret_cast<uint64_t>(bound);
		bound->Release();   // identity only from here on
		for (int i = 0; i < t.pending_count; ++i)
		{
			if (t.pending[i].handle != handle || !t.pending[i].data)
				continue;
			ListData *d = list_data(cmd_list, true);
			ID3D11Buffer *ours = (d != nullptr && t.next_buffer < k_buffers) ? buffer(ctx, t.next_buffer) : nullptr;
			if (ours != nullptr)
			{
				// The game bound this PassParams to slot 1 of every stage for the pass: so do we.
				ctx->VSSetConstantBuffers(1, 1, &ours); ctx->PSSetConstantBuffers(1, 1, &ours);
				ctx->GSSetConstantBuffers(1, 1, &ours); ctx->HSSetConstantBuffers(1, 1, &ours);
				ctx->DSSetConstantBuffers(1, 1, &ours); ctx->CSSetConstantBuffers(1, 1, &ours);
				d->bound[t.next_buffer] = { t.next_buffer, t.pending[i].data };
				++t.next_buffer;
				s_bound.fetch_add(1, std::memory_order_relaxed);
			}
			// bound or not, this one is settled
			t.pending[i] = t.pending[t.pending_count - 1];
			t.pending[--t.pending_count] = Pending();
			return;
		}
	}

	void on_close_command_list(reshade::api::command_list *cmd_list)
	{
		Tls &t = t_rec;
		if (t.has_j)
		{
			if (ListData *d = list_data(cmd_list, true))
			{
				d->has_j = true; d->jx = t.jx; d->jy = t.jy; d->w = t.w; d->h = t.h;
			}
		}
		t = Tls();   // the next list on this thread starts clean
	}

	void on_reset_command_list(reshade::api::command_list *cmd_list)
	{
		if (ListData *d = list_data(cmd_list, false))
			*d = ListData();
	}

	void on_destroy_command_list(reshade::api::command_list *cmd_list)
	{
		if (cmd_list != nullptr && cmd_list->get_private_data<ListData>() != nullptr)
			cmd_list->destroy_private_data<ListData>();
	}

	void on_execute_secondary(reshade::api::command_list *primary, reshade::api::command_list *secondary, ID3D11DeviceContext *immediate)
	{
		ListData *sd = list_data(secondary, false);
		if (sd == nullptr)
			return;
		if (immediate == nullptr)
		{
			// FinishCommandList (or a list executed into a deferred context): the content travels with the list.
			ListData *pd = list_data(primary, true);
			if (pd == nullptr)
				return;
			if (sd->has_j) { pd->has_j = true; pd->jx = sd->jx; pd->jy = sd->jy; pd->w = sd->w; pd->h = sd->h; }
			for (int i = 0; i < k_buffers; ++i)
				if (sd->bound[i].data) pd->bound[i] = sd->bound[i];
			if (sd->has_taa) { pd->has_taa = true; pd->taa_x = sd->taa_x; pd->taa_y = sd->taa_y; }
			return;
		}

		// The render thread, before this list runs.
		if (sd->has_j)
		{
			s_frame_valid = true; s_frame_jx = sd->jx; s_frame_jy = sd->jy; s_frame_w = sd->w; s_frame_h = sd->h;
		}
		for (int i = 0; i < k_buffers; ++i)
		{
			const Bound &b = sd->bound[i];
			if (!b.data || b.buffer < 0)
				continue;
			Block block = *b.data;
			const bool jit = jitter_wanted() && s_frame_valid;
			if (jit)
			{
				apply_jitter(block.data(), s_frame_jx, s_frame_jy);
				s_jittered.fetch_add(1, std::memory_order_relaxed);
				s_used_valid = true;
				s_used_jx = s_frame_jx; s_used_jy = s_frame_jy;
				s_used_w = 2.f * block[k_uv + 2]; s_used_h = 2.f * block[k_uv + 3];
			}
			else
				s_no_frame.fetch_add(1, std::memory_order_relaxed);
			ID3D11Buffer *ours = nullptr;
			{
				std::lock_guard<std::mutex> lock(s_buffer_mutex);
				ours = s_buffers[b.buffer].Get();
			}
			if (ours != nullptr)
			{
				immediate->UpdateSubresource(ours, 0, nullptr, block.data(), 0, 0);
				s_written.fetch_add(1, std::memory_order_relaxed);
			}
		}
		if (sd->has_taa && s_used_valid)
		{
			// The pairing check, both sides in execution order: the jitter this frame's particles were given against
			// the jitter its TAA draw (= DLSS) uses. NDC J = sign * 2 * px / size; either sign is counted.
			s_used_valid = false;
			if (s_used_w >= 16.f && s_used_h >= 16.f)
			{
				// Both in render pixels: the particles' NDC jitter at the render size, the TAA's as it is.
				const float ux = s_used_jx * s_used_w * 0.5f, uy = s_used_jy * s_used_h * 0.5f;
				const float tx = sd->taa_x, ty = sd->taa_y;
				s_last_used_x.store(ux, std::memory_order_relaxed); s_last_used_y.store(uy, std::memory_order_relaxed);
				s_last_taa_x.store(tx, std::memory_order_relaxed);  s_last_taa_y.store(ty, std::memory_order_relaxed);
				s_pair_checks.fetch_add(1, std::memory_order_relaxed);
				const bool xp = std::fabs(ux - tx) < 2e-3f, xn = std::fabs(ux + tx) < 2e-3f;
				const bool yp = std::fabs(uy - ty) < 2e-3f, yn = std::fabs(uy + ty) < 2e-3f;
				if (xp && yp) s_pair_combo[0].fetch_add(1, std::memory_order_relaxed);
				if (xn && yp) s_pair_combo[1].fetch_add(1, std::memory_order_relaxed);
				if (xp && yn) s_pair_combo[2].fetch_add(1, std::memory_order_relaxed);
				if (xn && yn) s_pair_combo[3].fetch_add(1, std::memory_order_relaxed);
			}
		}
	}

	void on_taa_jitter(reshade::api::command_list *cmd_list, float x_px, float y_px)
	{
		if (ListData *d = list_data(cmd_list, true))
		{
			d->has_taa = true; d->taa_x = x_px; d->taa_y = y_px;
		}
	}

	Status status()
	{
		Status st;
		st.shaders_patched = s_patched.load(std::memory_order_relaxed);
		st.shaders_failed  = s_failed.load(std::memory_order_relaxed);
		st.swaps           = s_swaps.load(std::memory_order_relaxed);
		st.passes_seen     = s_seen.load(std::memory_order_relaxed);
		st.passes_jittered = s_jittered.load(std::memory_order_relaxed);
		st.no_camera       = s_no_frame.load(std::memory_order_relaxed);
		st.pair_checks     = s_pair_checks.load(std::memory_order_relaxed);
		int best = 0;
		for (int i = 0; i < 4; ++i)
		{
			const uint64_t n = s_pair_combo[i].load(std::memory_order_relaxed);
			if (n > st.pair_agree) { st.pair_agree = n; best = i; }
		}
		st.sign_x = st.pair_agree ? ((best & 1) ? -1 : 1) : 0;
		st.sign_y = st.pair_agree ? ((best & 2) ? -1 : 1) : 0;
		st.last_used_x = s_last_used_x.load(std::memory_order_relaxed); st.last_used_y = s_last_used_y.load(std::memory_order_relaxed);
		st.last_taa_x  = s_last_taa_x.load(std::memory_order_relaxed);  st.last_taa_y  = s_last_taa_y.load(std::memory_order_relaxed);
		return st;
	}

	void log_stats(uint32_t n)
	{
		const Status st = status();
		log::write("stats[%u]: transparency | per-sample shaders %u (refused %u), binds swapped %llu | PassParams redirected %llu, "
			"transparency PassParams %llu, bound %llu, written %llu, jittered %llu (no frame jitter %llu) | pairing vs TAA %llu/%llu (signs x%+d y%+d)",
			n, st.shaders_patched, st.shaders_failed, static_cast<unsigned long long>(st.swaps),
			static_cast<unsigned long long>(s_redirected.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(st.passes_seen), static_cast<unsigned long long>(s_bound.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(s_written.load(std::memory_order_relaxed)), static_cast<unsigned long long>(st.passes_jittered),
			static_cast<unsigned long long>(st.no_camera),
			static_cast<unsigned long long>(st.pair_agree), static_cast<unsigned long long>(st.pair_checks), st.sign_x, st.sign_y);
	}

	void release()
	{
		std::lock_guard<std::mutex> lock(s_table_mutex);
		for (auto &slot : s_table)
		{
			ID3D11PixelShader *old = slot.ps.exchange(nullptr, std::memory_order_acq_rel);
			if (old) old->Release();
			slot.key.store(0, std::memory_order_release);
		}
		s_patched.store(0, std::memory_order_relaxed);
		std::lock_guard<std::mutex> block(s_buffer_mutex);
		for (auto &b : s_buffers) b.Reset();
	}
}
