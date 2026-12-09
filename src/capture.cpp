#include "capture.h"

#include "config.h"
#include "crashguard.h"
#include "dlss.h"
#include "log.h"
#include "status.h"
#include "samplers.h"

#include <reshade.hpp>

#include <atomic>
#include <deque>
#include <mutex>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "shaders/mv_decode_cs.h"

namespace dlssdx11::capture
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		// Depth 3 for both, adopted rather than re-derived (docs/ARCHITECTURE.md §9b): the engine
		// records the NEXT frame's lists while the current frame is still in flight, so up to three
		// captures are alive at once. A single slot gets clobbered by the following frame's capture
		// before it flushes, and that presents as image and HUD flicker rather than as an obvious
		// fault - which is what makes it expensive to diagnose.
		constexpr size_t k_ring_depth   = 3;
		constexpr size_t k_max_pending  = 3;
		constexpr int    k_max_presents = 2; // entries that never became flushable are dropped

		// One frame's private copies. Each pending entry needs its own set, because the next frame's
		// TAA list is proven to execute before the current frame's evaluate runs.
		struct SnapshotSet
		{
			ComPtr<ID3D11Texture2D> color;
			ComPtr<ID3D11Texture2D> depth;

			// The decoded R16G16_FLOAT motion we hand NGX. The decode DISPATCH is recorded at the
			// TAA draw's own position in the deferred list, so this texture is the snapshot - there
			// is no separate copy of the packed source. Per ring slot because the next frame's list
			// executes before this frame's evaluate runs (B6/B19).
			ComPtr<ID3D11Texture2D>           motion_decoded;
			ComPtr<ID3D11UnorderedAccessView> motion_decoded_uav;

			uint32_t width  = 0;
			uint32_t height = 0;
			DXGI_FORMAT color_format  = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT depth_format  = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
		};

		struct Pending
		{
			ComPtr<ID3D11Resource>  color;   // our snapshot, never the game's live texture
			ComPtr<ID3D11Resource>  depth;
			ComPtr<ID3D11Texture2D> output;  // the game's TAA render target - the delivery target

			// Already decoded, at the draw. Null when motion vectors are off, or when the dispatch
			// could not be recorded - in which case the evaluate uses the zero-motion texture.
			ComPtr<ID3D11Texture2D> motion_decoded;

			float    jitter_x = 0.0f;
			float    jitter_y = 0.0f;
			uint32_t width    = 0;
			uint32_t height   = 0;
			bool     hdr      = false;
			bool     ready    = false;

			// Upscale mode. `color` is left null in this mode: the evaluate's colour is the finished
			// low-res frame, which does not exist yet at capture time - the game still has post-TAA
			// work to draw into `output`. It is snapshotted at evaluate time instead.
			bool     upscale  = false;

			// Set when this draw's TAA constants show a scene change. Rides the ENTRY rather than a
			// global because the evaluate runs frames after the capture, and the history discard has
			// to land on the evaluate for THIS frame.
			bool     scene_cut = false;

			// Identity only, never dereferenced. Starts as the recording deferred context, becomes
			// the finished ID3D11CommandList at FinishCommandList, and marks ready when that list
			// is executed on the immediate context.
			void *identity = nullptr;
			int   presents_survived = 0;

			// The immediate-context execute at which `ready` was set. ReShade fires its event
			// BEFORE the native ExecuteCommandList, so during that same execute this entry's
			// snapshot copies are recorded but not submitted: it only becomes real at the next
			// one. Compared, never displayed - see note_immediate_execute().
			uint64_t ready_seq = 0;
		};

		std::mutex          s_mutex;
		std::deque<Pending> s_pending;
		SnapshotSet         s_ring[k_ring_depth];
		size_t              s_ring_next = 0;

		ComPtr<ID3D11Device>        s_device;
		ComPtr<ID3D11DeviceContext> s_immediate;
		ComPtr<ID3D11Texture2D>     s_motion_zero;   // R16G16_FLOAT of zeroes - the fallback
		ComPtr<ID3D11Texture2D>     s_exposure_one;  // 1x1 R32_FLOAT holding exactly 1.0
		ComPtr<ID3D11ComputeShader> s_mv_decode;     // src/shaders/mv_decode.hlsl

		// Monotonic count of immediate-context ExecuteCommandLists. Never reset; the only thing
		// asked of it is "is this a later execute than the one that marked that entry ready".
		std::atomic<uint64_t> s_execute_seq { 0 };

		// ---- P4-018: the per-frame delivery audit ---------------------------------------------
		//
		// Everything else in this file counts events over an interval. Flicker is not an event
		// count, it is a PAIRING: 600 captures and 600 deliveries can still be 600 frames each
		// showing the previous frame's picture. These four are reset every Present, and what
		// happens to them there is the measurement.
		std::atomic<uint32_t> s_frame_captures   { 0 };
		std::atomic<uint32_t> s_frame_deliveries { 0 };
		std::atomic<uint32_t> s_frame_flushes    { 0 };

		uint32_t s_blind_run      = 0;  // consecutive blind frames right now (Present thread only)
		uint32_t s_blind_logged   = 0;  // transitions written; capped so a burst cannot flood
		std::atomic<uint32_t> s_blind_frames    { 0 };
		std::atomic<uint32_t> s_blind_episodes  { 0 };
		std::atomic<uint32_t> s_blind_longest   { 0 };
		std::atomic<uint32_t> s_frames_no_flush { 0 };
		std::atomic<uint32_t> s_flush_calls         { 0 };
		std::atomic<uint32_t> s_flush_nothing_ready { 0 };
		std::atomic<uint32_t> s_flush_same_execute  { 0 };
		std::atomic<uint32_t> s_pair_match     { 0 };
		std::atomic<uint32_t> s_pair_mismatch  { 0 };
		std::atomic<uint32_t> s_pair_unknown   { 0 };
		std::atomic<uint32_t> s_taa_per_frame_max   { 0 };
		std::atomic<uint32_t> s_flush_per_frame_max { 0 };

		// Entries thrown away because a NEWER capture for the same delivery target was about to
		// run. Deliberately its own counter and not folded into dropped_full or dropped_aged:
		// those mean "the queue overflowed" and "nothing ever executed this list", and a counter
		// that answers three questions at once answers none of them.
		std::atomic<uint32_t> s_dropped_superseded { 0 };

		// P4-019. The flicker's mechanism, measured at the one place both values are live: the
		// immediate context, at a composite, on a frame with nothing to deliver.
		//
		// IDENTITY ONLY. Never dereferenced, never AddRef'd, compared against nothing but another
		// raw pointer - the same discipline as CommandListData::composite_scene. It exists to
		// answer one question: when the game skips its own TAA resolve, does the composite re-read
		// the half we last wrote (harmless) or the other one (a two-frame-old picture)?
		std::atomic<void *>   s_last_delivered_target { nullptr };
		std::atomic<uint32_t> s_stale_same  { 0 };
		std::atomic<uint32_t> s_stale_other { 0 };

		std::atomic<uint32_t> s_captured        { 0 };
		std::atomic<uint32_t> s_evaluated       { 0 };
		std::atomic<uint32_t> s_delivered       { 0 };
		std::atomic<uint32_t> s_dropped_aged    { 0 };
		std::atomic<uint32_t> s_dropped_full    { 0 };
		std::atomic<uint32_t> s_jitter_fallback { 0 };

		// ---- Phase 4 recon: the stable TAA-output set ----------------------------------------
		//
		// The game rotates its TAA render target through a small number of textures. This ring holds
		// the DISTINCT ones, and it is what a composite draw's t87 gets matched against.
		//
		// It must be separate from the pending queue, which is the mistake the reference had to
		// correct: queue entries are erased when they flush or age out, so a composite recorded at
		// an unlucky moment relative to its frame's capture found nothing to match and fell back to
		// showing a raw low-res frame - about once a second in gameplay. A texture the game has ever
		// used as a TAA target stays a TAA target; that is the durable fact, so that is what is
		// stored.
		//
		// Cleared on a render-resolution change: those are fresh allocations, and a stale pointer
		// could otherwise false-positive against a recycled address at the new size.
		constexpr size_t k_taa_history = 4;
		ComPtr<ID3D11Texture2D> s_taa_history[k_taa_history];
		size_t                  s_taa_history_next = 0;
		uint32_t                s_taa_history_w = 0, s_taa_history_h = 0;

		std::atomic<uint32_t> s_comp_scene_known   { 0 };
		std::atomic<uint32_t> s_comp_scene_unknown { 0 };
		std::atomic<uint32_t> s_comp_rt_larger     { 0 };
		std::atomic<uint32_t> s_upscale_delivered  { 0 };

		// ---- Phase 4: upscaling ---------------------------------------------------------------
		//
		// The latch. Captures switch to upscale mode ONLY after a display-res consumer of a low-res
		// scene has actually been observed recording. Until then a reduced-resolution frame gets
		// Phase 3's behaviour - DLAA at render resolution, which the game then stretches. That is
		// bug B8 and it looks soft, but it is a picture; the alternative if we guessed wrong is the
		// raw un-resolved low-res frame on screen. Fail toward the worse-looking correct thing.
		std::atomic<bool> s_upscale_consumers_seen { false };

		// The display-resolution result the composite samples, and its SRV.
		//
		// Deliberately NOT NGX's own output texture, which is what the composite would otherwise be
		// rebound to. Two reasons, both load-bearing:
		//   1. the rebind is recorded into the composite's command list frames before it executes,
		//      so the SRV must stay valid across NGX feature recreations (resolution, preset, HDR);
		//   2. binding NGX's output directly flickered on the reference implementation.
		// This texture is recreated only when the display size or format changes.
		ComPtr<ID3D11Texture2D>          s_delivery;
		ComPtr<ID3D11ShaderResourceView> s_delivery_srv;
		uint32_t                         s_delivery_w = 0, s_delivery_h = 0;
		DXGI_FORMAT                      s_delivery_format = DXGI_FORMAT_UNKNOWN;

		// The upscale colour snapshot ring. THIS IS THE B19 FIX AND IT IS NOT OPTIONAL.
		//
		// In upscale mode the evaluate's colour input is the game's own TAA output - a texture the
		// engine rotates through three objects and rewrites every frame. Handing that to NGX live is
		// provably safe for any in-queue reader, which is exactly why it passed review on the
		// reference implementation and then cost seven rounds of a flicker hunt: NGX D3D11's network
		// reads its inputs OUT OF BAND, whenever the network actually runs, not where the evaluate
		// sits in the command stream. A mistimed read of a live recycled texture bakes another
		// frame's content into the result.
		//
		// So: copy the completed low-res frame into a private texture on the immediate context
		// immediately before the evaluate, and hand NGX the copy.
		ComPtr<ID3D11Texture2D> s_upscale_snap[k_ring_depth];
		size_t                  s_upscale_snap_next = 0;

		// The bias/reactive mask (`pInBiasCurrentColorMask`) lived here until P3-023: the t89
		// snapshot, an all-ones control texture, and a three-way mode. Removed on request after the
		// question was answered - run 14 proved the input ARRIVES and preset K ignores it, with the
		// resolve logged by name so "ignored" could be told from "never arrived". Both facts survive
		// in ARCHITECTURE.md 11e/11f; the code did not need to.
		//
		// If it is ever wanted again (a preset that consumes it, or B10's particle ghosting), the
		// shape to rebuild is: snapshot t89 at the draw into the ring slot, pass it as
		// `pInBiasCurrentColorMask`, and log the resolve fate by name - never silently pass NULL.

		// Two counters, deliberately not one. `dispatched` is incremented where the decode is
		// RECORDED (at the draw); `decoded` where the decoded texture is actually HANDED to NGX.
		// A single counter at either site would report a value it never measured. They should track
		// each other exactly; a divergence means entries are being dropped between the two.
		std::atomic<uint32_t> s_motion_dispatched    { 0 };
		std::atomic<uint32_t> s_motion_decoded_count { 0 };

		bool create_shared_resources(ID3D11DeviceContext *deferred, uint32_t width, uint32_t height)
		{
			if (!s_device || deferred == nullptr)
				return false;

			// Exposure: a 1x1 texture holding 1.0. The TAA pass runs AFTER this game's own
			// tonemapping and exposure, so there is nothing left for DLSS to measure - a constant
			// is not a simplification, it is the correct value. NGX auto-exposure would add a pass
			// to estimate something we already know.
			if (!s_exposure_one)
			{
				const float one = 1.0f;
				D3D11_TEXTURE2D_DESC desc = {};
				desc.Width = desc.Height = 1;
				desc.MipLevels = desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R32_FLOAT;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_IMMUTABLE;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

				D3D11_SUBRESOURCE_DATA init = {};
				init.pSysMem     = &one;
				init.SysMemPitch = sizeof(float);

				if (FAILED(s_device->CreateTexture2D(&desc, &init, s_exposure_one.ReleaseAndGetAddressOf())))
				{
					log::warn("capture: exposure texture creation failed");
					return false;
				}
			}

			// The motion-vector decode. Its constants were read out of the game's own TemporalAA
			// shader, so this is transcription rather than reverse-engineering by experiment.
			if (!s_mv_decode && config::use_motion_vectors())
			{
				if (FAILED(s_device->CreateComputeShader(g_mv_decode_cs, sizeof(g_mv_decode_cs), nullptr,
					s_mv_decode.ReleaseAndGetAddressOf())))
				{
					log::warn("capture: motion-vector decode shader creation failed - falling back to zero motion");
					s_mv_decode.Reset();
				}
				else
				{
					log::write("capture: motion-vector decode shader ready");
				}
			}

			// Zero motion vectors. This is the fallback whenever the decode is off or unavailable:
			// correct result is a STABLE but GHOSTY image. Ghosting here is the expected outcome,
			// not a bug - it is what proves colour, depth and jitter are right before motion is
			// added as the next single variable.
			D3D11_TEXTURE2D_DESC existing = {};
			if (s_motion_zero)
				s_motion_zero->GetDesc(&existing);

			if (!s_motion_zero || existing.Width != width || existing.Height != height)
			{
				D3D11_TEXTURE2D_DESC desc = {};
				desc.Width  = width;
				desc.Height = height;
				desc.MipLevels = desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R16G16_FLOAT;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

				if (FAILED(s_device->CreateTexture2D(&desc, nullptr, s_motion_zero.ReleaseAndGetAddressOf())))
				{
					log::warn("capture: zero motion texture creation failed at %ux%u", width, height);
					return false;
				}

				// D3D11_USAGE_DEFAULT textures start UNDEFINED, not zeroed - feeding DLSS
				// uninitialised memory as motion would look like violent random smearing, not like
				// the "no motion" this step intends. Cleared through a UAV; a one-off per
				// resolution change.
				//
				// Recorded on the DEFERRED context, not the immediate one. We are on an engine worker
				// thread here, and ID3D11DeviceContext is not thread-safe: touching the immediate
				// context from this thread races the render thread that owns it. Recording the clear
				// alongside the snapshot copies also puts it at the right point in the command
				// stream, so it is guaranteed submitted before the evaluate that reads it - the
				// entry only becomes ready once this very list has executed.
				ComPtr<ID3D11UnorderedAccessView> uav;
				if (SUCCEEDED(s_device->CreateUnorderedAccessView(s_motion_zero.Get(), nullptr, &uav)))
				{
					const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
					deferred->ClearUnorderedAccessViewFloat(uav.Get(), zero);
				}
				else
				{
					log::warn("capture: could not clear the zero motion texture - refusing to use it");
					s_motion_zero.Reset();
					return false;
				}

				log::write("capture: zero motion texture ready %ux%u (Phase 3 step 1: no motion vectors)",
					width, height);
			}

			return true;
		}

		// Snapshot targets inherit their format from the source description. This is the rule that
		// makes HDR nearly free later: nothing here needs to know whether the game is in HDR, it
		// simply copies whatever format the TAA pass is already using.
		bool ensure_slot(SnapshotSet &slot, const D3D11_TEXTURE2D_DESC &color_desc,
			const D3D11_TEXTURE2D_DESC &depth_desc)
		{
			if (slot.color && slot.depth &&
				slot.width == color_desc.Width && slot.height == color_desc.Height &&
				slot.color_format == color_desc.Format && slot.depth_format == depth_desc.Format)
				return true;

			auto make = [&](const D3D11_TEXTURE2D_DESC &src, ComPtr<ID3D11Texture2D> &out) {
				D3D11_TEXTURE2D_DESC desc = {};
				desc.Width      = src.Width;
				desc.Height     = src.Height;
				desc.MipLevels  = 1;
				desc.ArraySize  = 1;
				desc.Format     = src.Format;
				desc.SampleDesc = src.SampleDesc;
				desc.Usage      = D3D11_USAGE_DEFAULT;
				desc.BindFlags  = D3D11_BIND_SHADER_RESOURCE;
				return SUCCEEDED(s_device->CreateTexture2D(&desc, nullptr, out.ReleaseAndGetAddressOf()));
			};

			slot.color.Reset();
			slot.depth.Reset();
			if (!make(color_desc, slot.color) || !make(depth_desc, slot.depth))
			{
				log::warn("capture: snapshot slot creation failed at %ux%u", color_desc.Width, color_desc.Height);
				slot.color.Reset();
				slot.depth.Reset();
				return false;
			}

			slot.width        = color_desc.Width;
			slot.height       = color_desc.Height;
			slot.color_format = color_desc.Format;
			slot.depth_format = depth_desc.Format;
			slot.motion_decoded.Reset();
			slot.motion_decoded_uav.Reset();
			slot.motion_format = DXGI_FORMAT_UNKNOWN;
			log::write("capture: snapshot slot ready %ux%u colour=%u depth=%u",
				slot.width, slot.height,
				static_cast<uint32_t>(slot.color_format), static_cast<uint32_t>(slot.depth_format));
			return true;
		}

		// The decoded-motion destination, created lazily per ring slot.
		//
		// There is no packed-source copy any more: the decode DISPATCH is recorded at the TAA draw
		// on the game's own deferred context, so it reads t87 and t88 live, at the exact position
		// the draw would have occupied. The dispatch is the snapshot. That is what makes the
		// far-depth branch possible at all - CB1/CB3/CB5 are bound on the pixel stage right there,
		// and gone by the time the evaluate runs on the immediate context.
		bool ensure_motion(SnapshotSet &slot, const D3D11_TEXTURE2D_DESC &packed_desc)
		{
			if (slot.motion_decoded && slot.motion_format == packed_desc.Format &&
				slot.width == packed_desc.Width && slot.height == packed_desc.Height)
				return true;

			slot.motion_decoded.Reset();
			slot.motion_decoded_uav.Reset();
			slot.motion_format = DXGI_FORMAT_UNKNOWN;

			D3D11_TEXTURE2D_DESC decoded = {};
			decoded.Width      = packed_desc.Width;
			decoded.Height     = packed_desc.Height;
			decoded.MipLevels  = decoded.ArraySize = 1;
			decoded.Format     = DXGI_FORMAT_R16G16_FLOAT;
			decoded.SampleDesc.Count = 1;
			decoded.Usage      = D3D11_USAGE_DEFAULT;
			decoded.BindFlags  = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			if (FAILED(s_device->CreateTexture2D(&decoded, nullptr, slot.motion_decoded.ReleaseAndGetAddressOf())) ||
				FAILED(s_device->CreateUnorderedAccessView(slot.motion_decoded.Get(), nullptr,
					slot.motion_decoded_uav.ReleaseAndGetAddressOf())))
			{
				log::warn("capture: decoded-motion texture creation failed at %ux%u",
					packed_desc.Width, packed_desc.Height);
				slot.motion_decoded.Reset();
				slot.motion_decoded_uav.Reset();
				return false;
			}

			slot.motion_format = packed_desc.Format;
			log::write("capture: motion slot ready %ux%u packed=%u -> R16G16_FLOAT",
				packed_desc.Width, packed_desc.Height, static_cast<uint32_t>(packed_desc.Format));
			return true;
		}

		ID3D11Texture2D *texture_of(ID3D11Resource *resource)
		{
			if (resource == nullptr)
				return nullptr;
			ID3D11Texture2D *texture = nullptr;
			if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture))))
				return nullptr;
			return texture; // caller releases
		}
	}

	void on_init_device(ID3D11Device *device)
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		s_device = device;
		s_immediate.Reset();
		if (device != nullptr)
			device->GetImmediateContext(s_immediate.ReleaseAndGetAddressOf());
	}

	void on_destroy_device()
	{
		std::lock_guard<std::mutex> lock(s_mutex);
		s_pending.clear();
		for (auto &slot : s_ring)
			slot = {};
		s_motion_zero.Reset();
		s_exposure_one.Reset();
		s_mv_decode.Reset();

		// Phase 4 state. The history and the latch go too: on a new device every texture pointer we
		// hold is meaningless, and a stale latch would put the very first capture into upscale mode
		// before any consumer on this device had been seen.
		for (auto &h : s_taa_history)
			h.Reset();
		s_taa_history_next = 0;
		s_taa_history_w = s_taa_history_h = 0;
		for (auto &s : s_upscale_snap)
			s.Reset();
		s_upscale_snap_next = 0;
		s_delivery.Reset();
		s_delivery_srv.Reset();
		s_delivery_w = s_delivery_h = 0;
		s_delivery_format = DXGI_FORMAT_UNKNOWN;

		// The audit's own per-frame state. The counters are interval totals and survive on
		// purpose; these three are mid-frame bookkeeping and would otherwise carry a half-counted
		// frame across the device change and report it as a blind one.
		s_frame_captures.store(0, std::memory_order_relaxed);
		s_frame_deliveries.store(0, std::memory_order_relaxed);
		s_frame_flushes.store(0, std::memory_order_relaxed);
		s_upscale_consumers_seen.store(false, std::memory_order_relaxed);
		// Identity only, but a freed address can be handed back to a new resource - clear it so the
		// stale-half counter can never match something it never watched.
		s_last_delivered_target.store(nullptr, std::memory_order_relaxed);

		s_immediate.Reset();
		s_device.Reset();
	}

	bool capture_taa_draw(reshade::api::command_list *cmd_list, ID3D11DeviceContext *deferred,
		float jitter_x, float jitter_y, bool jitter_valid, bool scene_cut)
	{
		DLSS_TRACE("capture_taa_draw");

		// The master switch. It is also the only per-frame site that still runs when the switch is
		// off - the game's own TAA draw keeps firing this handler - so it is where our texture mip
		// LOD bias has to be taken back off. samplers::disable() is one atomic load once the bias is
		// already 0, and update_for() below re-applies it on the first capture after a re-tick.
		if (!config::enabled.load() || !dlss::available())
		{
			samplers::disable();
			return false;
		}
		if (deferred == nullptr || cmd_list == nullptr)
			return false;

		// The inputs, pulled here rather than tracked per-draw (§10 rule 2). Held as ComPtrs for the
		// whole capture: the motion and depth views are bound again below, for the decode dispatch.
		ComPtr<ID3D11ShaderResourceView> srv_color, srv_motion, srv_depth;
		ComPtr<ID3D11RenderTargetView>   rtv;
		{
			// t86..t88 only. t89 (the responsive mask) was fetched here until P3-023; nothing
			// consumes it now, and PSGetShaderResources AddRefs every view it returns.
			ID3D11ShaderResourceView *raw[3] = {};
			deferred->PSGetShaderResources(86, 3, raw);
			srv_color.Attach(raw[0]);
			srv_motion.Attach(raw[1]);
			srv_depth.Attach(raw[2]);
			deferred->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
		}

		if (!srv_color || !srv_depth || !rtv)
			return false;

		ComPtr<ID3D11Resource> color_res, depth_res, output_res, motion_res;
		srv_color->GetResource(&color_res);
		srv_depth->GetResource(&depth_res);
		rtv->GetResource(&output_res);
		// t87 = TemporalAA_Motion, per the game's own shader reflection. Optional: if it is not
		// bound we simply fall back to zero motion rather than skipping the frame.
		if (srv_motion)
			srv_motion->GetResource(&motion_res);

		ComPtr<ID3D11Texture2D> color_tex, depth_tex, output_tex;
		color_tex.Attach(texture_of(color_res.Get()));
		depth_tex.Attach(texture_of(depth_res.Get()));
		output_tex.Attach(texture_of(output_res.Get()));
		if (!color_tex || !depth_tex || !output_tex)
			return false;

		D3D11_TEXTURE2D_DESC color_desc = {}, depth_desc = {}, output_desc = {};
		color_tex->GetDesc(&color_desc);
		depth_tex->GetDesc(&depth_desc);
		output_tex->GetDesc(&output_desc);

		if (color_desc.Width == 0 || color_desc.Height == 0)
			return false;
		// The TAA pass resolves into a target of its own size in both modes - what changes at reduced
		// resolution is that a LATER pass scales it up, not this one. A mismatch here means the
		// topology is not what we think it is, so fail toward vanilla rather than guess.
		if (output_desc.Width != color_desc.Width || output_desc.Height != color_desc.Height)
			return false;

		// THE LAYOUT EVERY COPY BELOW ASSUMES, checked before anything is recorded (review R11).
		// The snapshots are single-mip, single-slice, single-sample, and the passthrough copies the
		// colour straight into the output - and CopyResource returns nothing: between resources that
		// differ in mips, slices, samples, size or format it silently does nothing, and DLSS then
		// reads a snapshot nobody wrote (B26 is that bug at the delivery end). On this game every
		// check holds - DLSS could not work otherwise - so what this buys is a patch, a driver or
		// another add-on changing a layout and the frame falling back to vanilla, not to garbage.
		{
			const auto single = [](const D3D11_TEXTURE2D_DESC &d) {
				return d.MipLevels == 1 && d.ArraySize == 1 && d.SampleDesc.Count == 1;
			};
			const char *bad =
				!single(color_desc)                                ? "colour is not 1 mip / 1 slice / 1 sample" :
				!single(depth_desc)                                ? "depth is not 1 mip / 1 slice / 1 sample" :
				!single(output_desc)                               ? "output is not 1 mip / 1 slice / 1 sample" :
				depth_desc.Width != color_desc.Width ||
				depth_desc.Height != color_desc.Height             ? "depth and colour differ in size" :
				output_desc.Format != color_desc.Format            ? "output and colour differ in format" :
				nullptr;
			if (bad != nullptr)
			{
				log::once("capture-layout",
					"capture: TAA inputs are not the layout this mod was built for (%s) - DLSS declines "
					"and the game's own TAA runs. colour %ux%u fmt %u mips %u, depth %ux%u fmt %u mips %u, "
					"output fmt %u", bad, color_desc.Width, color_desc.Height,
					static_cast<uint32_t>(color_desc.Format), color_desc.MipLevels, depth_desc.Width,
					depth_desc.Height, static_cast<uint32_t>(depth_desc.Format), depth_desc.MipLevels,
					static_cast<uint32_t>(output_desc.Format));
				return false;
			}
		}

		const bool hdr = (color_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);

		// A latched NGX failure for exactly this configuration: decline, before anything is
		// recorded, so the game's own TAA draw runs and nothing downstream waits on a result that
		// is not coming. This is the Enabled=0 path, bias and all. A configuration that differs
		// from the failed one lifts the latch inside blocked(), and this frame is the retry.
		if (dlss::blocked(color_desc.Width, color_desc.Height, hdr))
		{
			samplers::disable();
			return false;
		}

		std::lock_guard<std::mutex> lock(s_mutex);
		if (!s_device)
			return false;
		if (!create_shared_resources(deferred, color_desc.Width, color_desc.Height))
			return false;

		SnapshotSet &slot = s_ring[s_ring_next];
		if (!ensure_slot(slot, color_desc, depth_desc))
			return false;
		s_ring_next = (s_ring_next + 1) % k_ring_depth;

		// Upscale mode: reduced render resolution AND a confirmed display-res consumer. The latch is
		// what keeps a wrong guess harmless - see s_upscale_consumers_seen.
		const uint32_t display_w = status::display_width.load(std::memory_order_relaxed);
		const uint32_t display_h = status::display_height.load(std::memory_order_relaxed);
		const bool reduced_res   = display_w != 0 && display_h != 0 &&
		                           (output_desc.Width < display_w || output_desc.Height < display_h);

		// P4-018 mode 2: at DLAA, run the frame through the SAME shape the upscale path uses.
		//
		// One-to-one means the TAA target already is the display size, so declaring the entry
		// `upscale` costs nothing in ensure_feature - it clamps out to render when they match -
		// and buys the three things the non-flickering path does and this one does not: the
		// passthrough at the draw, the read-back of the finished frame at evaluate time, and a
		// composite that samples OUR texture instead of one of the game's rotating pair.
		const bool one_to_one    = display_w != 0 && display_h != 0 &&
		                           output_desc.Width == display_w && output_desc.Height == display_h;
		const bool redirect_1to1 = one_to_one && config::dlaa_delivery() >= 2;

		if (!reduced_res && !redirect_1to1)
			s_upscale_consumers_seen.store(false, std::memory_order_relaxed);
		const bool upscale_mode = (reduced_res || redirect_1to1) &&
		                          s_upscale_consumers_seen.load(std::memory_order_relaxed);

		// Texture mip LOD bias (B9). Driven from the capture because this is the one place both
		// resolutions are known to be this frame's. Cheap and idempotent - it only does work when the
		// value actually changes, which is when the user moves the Resolution Modifier.
		//
		// Keyed on upscale_mode, not on reduced_res: if the redirect is not engaged the game is
		// showing its own stretched low-res frame, and biasing samplers for a reconstruction that is
		// not happening would just alias it.
		if (upscale_mode)
			samplers::update_for(output_desc.Width, display_w);
		else
			samplers::update_for(output_desc.Width, output_desc.Width);

		// Recorded onto the SAME deferred context, at this draw's position in the command stream.
		// That is what makes the snapshot a snapshot: the copies execute where the draw would have,
		// before anything downstream can rewrite the sources.
		deferred->CopyResource(slot.depth.Get(), depth_res.Get());

		if (upscale_mode)
		{
			// THE PASSTHROUGH. Write this frame's jittered, unaccumulated colour into the TAA
			// target, exactly where the TAA draw would have written its resolved result.
			//
			// Two things depend on it. The game's own post-TAA low-res work - water above all -
			// renders INTO this texture in a later command list and would otherwise composite onto
			// whatever the previous frame left there (that is the magenta-band lesson, B2). And the
			// delayed evaluate reads the finished low-res frame back out of it, which is only the
			// right image because the passthrough put our colour there first.
			//
			// This is also why skipping the game's TAA draw stopped being optional in P4-002: if it
			// ran too, it would overwrite this with an already-resolved, unjittered image, and an
			// unjittered input is a broken input, not merely a redundant one.
			deferred->CopyResource(output_res.Get(), color_res.Get());
		}
		else
		{
			deferred->CopyResource(slot.color.Get(), color_res.Get());
		}

		// The motion-vector decode, dispatched HERE - at the draw's position, on the game's own
		// deferred context - rather than later on the immediate context.
		//
		// This is not a tidiness preference, it is the only place the shader's far-depth branch can
		// get its inputs. That branch needs CB5 (the threshold and the inverse render size), CB1
		// (the camera matrices) and CB3 (worldViewProjPrevFrame). All three are bound on the pixel
		// stage at this draw and are gone by the time the evaluate runs. Fetching them here and
		// re-binding them to the compute stage costs three calls.
		//
		// The contents are this frame's by construction. The game writes these buffers with
		// Map(WRITE_DISCARD), which on a DEFERRED context is versioned into the command list: a
		// binding recorded after the write resolves to that version at ExecuteCommandList. It is
		// the same property the colour and depth CopyResource calls above already depend on, and it
		// is why no shadowing, copying or readback is needed for the far branch.
		//
		// Recording a dispatch mid-list does mean we are mutating compute state the game owns, so
		// every stage we touch is saved before and restored after. An earlier revision avoided the
		// problem by decoding on the immediate context instead; that was safe, and it made the far
		// branch impossible.
		bool motion_ready = false;
		if (config::use_motion_vectors() && s_mv_decode && motion_res && srv_motion)
		{
			ComPtr<ID3D11Texture2D> motion_tex;
			motion_tex.Attach(texture_of(motion_res.Get()));
			if (motion_tex)
			{
				D3D11_TEXTURE2D_DESC motion_desc = {};
				motion_tex->GetDesc(&motion_desc);

				if (motion_desc.Width == color_desc.Width && motion_desc.Height == color_desc.Height &&
					ensure_motion(slot, motion_desc))
				{
					// Save what we are about to overwrite. CSGet* on a deferred context returns the
					// state recorded so far in THIS list, which is exactly what has to go back.
					ComPtr<ID3D11ComputeShader>       prev_cs;
					ID3D11ShaderResourceView         *prev_srv[2] = {};
					ID3D11Buffer                     *prev_cb[3]  = {};
					ComPtr<ID3D11UnorderedAccessView> prev_uav;
					deferred->CSGetShader(prev_cs.GetAddressOf(), nullptr, nullptr);
					deferred->CSGetShaderResources(0, 2, prev_srv);
					deferred->CSGetConstantBuffers(0, 3, prev_cb);
					deferred->CSGetUnorderedAccessViews(0, 1, prev_uav.GetAddressOf());

					// CB5 -> b0, CB1 -> b1, CB3 -> b2, matching mv_decode.hlsl's register order.
					ComPtr<ID3D11Buffer> cb1, cb3, cb5;
					deferred->PSGetConstantBuffers(1, 1, cb1.GetAddressOf());
					deferred->PSGetConstantBuffers(3, 1, cb3.GetAddressOf());
					deferred->PSGetConstantBuffers(5, 1, cb5.GetAddressOf());

					ID3D11ShaderResourceView  *srvs[2] = { srv_motion.Get(), srv_depth.Get() };
					ID3D11Buffer              *cbs[3]  = { cb5.Get(), cb1.Get(), cb3.Get() };
					ID3D11UnorderedAccessView *uav     = slot.motion_decoded_uav.Get();

					deferred->CSSetShader(s_mv_decode.Get(), nullptr, 0);
					deferred->CSSetShaderResources(0, 2, srvs);
					deferred->CSSetConstantBuffers(0, 3, cbs);
					deferred->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
					deferred->Dispatch((color_desc.Width + 7) / 8, (color_desc.Height + 7) / 8, 1);

					// Unbind ours before restoring, so the UAV can never remain bound to a texture
					// something downstream reads as an SRV.
					ID3D11UnorderedAccessView *null_uav = nullptr;
					deferred->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);

					deferred->CSSetShader(prev_cs.Get(), nullptr, 0);
					deferred->CSSetShaderResources(0, 2, prev_srv);
					deferred->CSSetConstantBuffers(0, 3, prev_cb);
					ID3D11UnorderedAccessView *restore_uav = prev_uav.Get();
					deferred->CSSetUnorderedAccessViews(0, 1, &restore_uav, nullptr);

					// CSGet* returns references we own.
					for (auto *s : prev_srv) if (s != nullptr) s->Release();
					for (auto *b : prev_cb)  if (b != nullptr) b->Release();

					if (!cb5 || !cb1 || !cb3)
					{
						// What actually happens, worked through the shader: an unbound cbuffer reads
						// as zeroes, so the far threshold is 0/0 = NaN, `depth >= NaN` is false for
						// every pixel, and the whole frame takes the NEAR branch - the packed vectors,
						// which are right everywhere but at far depth, where the sky smears on a pan
						// (B4). Degraded, not broken, and better than zero motion for the frame, so
						// the dispatch still runs. The shader's last line keeps anything non-finite
						// from reaching DLSS either way.
						log::once("mv-cb-missing",
							"capture: TAA draw is missing a constant buffer (cb1=%d cb3=%d cb5=%d) - "
							"far-depth motion falls back to the packed vectors; expect sky smear on pans",
							cb1 ? 1 : 0, cb3 ? 1 : 0, cb5 ? 1 : 0);
					}

					motion_ready = true;
					s_motion_dispatched.fetch_add(1, std::memory_order_relaxed);
					log::once("first-mv-decode",
						"dlss: first motion-vector decode dispatched at the draw (%ux%u, far-depth branch live)",
						color_desc.Width, color_desc.Height);
				}
			}
		}

		if (!jitter_valid)
			s_jitter_fallback.fetch_add(1, std::memory_order_relaxed);

		// Remember this TAA target as one of the game's, for the composite pairing key (Phase 4).
		//
		// NO LOCK HERE, deliberately: `s_mutex` is already held from the top of this function and it
		// is not recursive, so taking it again would self-deadlock on the very first TAA draw. The
		// compiler's shadowing warning is what caught that; without it this would have shipped as a
		// hang on frame one.
		{
			if (s_taa_history_w != output_desc.Width || s_taa_history_h != output_desc.Height)
			{
				for (auto &h : s_taa_history)
					h.Reset();
				s_taa_history_next = 0;
				s_taa_history_w    = output_desc.Width;
				s_taa_history_h    = output_desc.Height;
			}

			bool known = false;
			for (const auto &h : s_taa_history)
				if (h.Get() == output_tex.Get()) { known = true; break; }

			if (!known)
			{
				s_taa_history[s_taa_history_next] = output_tex;
				s_taa_history_next = (s_taa_history_next + 1) % k_taa_history;

				uint32_t distinct = 0;
				for (const auto &h : s_taa_history)
					if (h) ++distinct;
				log::write("capture: TAA output #%u is a new target (%ux%u) - %u distinct known",
					distinct, output_desc.Width, output_desc.Height, distinct);
			}
		}

		Pending entry;
		entry.upscale  = upscale_mode;
		// In upscale mode the colour is deliberately left null: the evaluate wants the FINISHED
		// low-res frame, which does not exist yet - the game has post-TAA work still to draw into
		// `output`. flush_ready snapshots it out of `output` at evaluate time instead.
		if (!upscale_mode)
			entry.color = slot.color;
		entry.depth    = slot.depth;
		entry.output   = output_tex;
		if (motion_ready)
			entry.motion_decoded = slot.motion_decoded;
		entry.scene_cut = scene_cut;
		entry.jitter_x = jitter_x;
		entry.jitter_y = jitter_y;
		entry.width    = color_desc.Width;
		entry.height   = color_desc.Height;
		entry.hdr      = hdr;
		entry.identity = deferred; // becomes the command list at FinishCommandList

		while (s_pending.size() >= k_max_pending)
		{
			s_pending.pop_front();
			s_dropped_full.fetch_add(1, std::memory_order_relaxed);
		}
		s_pending.push_back(std::move(entry));
		s_captured.fetch_add(1, std::memory_order_relaxed);
		s_frame_captures.fetch_add(1, std::memory_order_relaxed);

		// Phase 3 deliberately lets the game's own TAA draw proceed. Skipping it would save the
		// pass, but our delivery happens later - at the composite execute - so anything that reads
		// the TAA target in between would see undefined content. Letting it run costs one redundant
		// GPU pass and guarantees the target always holds a valid image. That is the fail-toward-
		// vanilla trade, and skipping becomes an option only once delivery is proven.
		return true;
	}

	void on_secondary_execute(reshade::api::command_list *primary, reshade::api::command_list *secondary)
	{
		if (primary == nullptr || secondary == nullptr)
			return;

		void *primary_native   = reinterpret_cast<void *>(primary->get_native());
		void *secondary_native = reinterpret_cast<void *>(secondary->get_native());
		if (primary_native == nullptr || secondary_native == nullptr)
			return;

		std::lock_guard<std::mutex> lock(s_mutex);

		const bool primary_is_immediate = (s_immediate && primary_native == s_immediate.Get());
		// Read, do not advance. note_immediate_execute() owns the counter and has already run for
		// this execute; what an entry marked ready here needs to record is THIS execute's number,
		// so that the flush can insist on a later one.
		const uint64_t seq = s_execute_seq.load(std::memory_order_relaxed);

		if (s_pending.empty())
			return;

		for (auto &entry : s_pending)
		{
			if (entry.identity != secondary_native)
				continue;

			if (primary_is_immediate)
			{
				// ExecuteCommandList on the immediate context: the capture's own GPU work,
				// including our snapshot copies, is now submitted. The evaluate may use it -
				// but NOT during this same event, which fires before the native call. That is
				// what ready_seq records.
				entry.ready     = true;
				entry.ready_seq = seq;
			}
			else
			{
				// FinishCommandList: the recorded content moved into a new command list. Follow it.
				entry.identity = primary_native;
			}
			break;
		}
	}

	uint64_t note_immediate_execute()
	{
		// Relaxed and monotonic. Nothing orders anything by it; it is only ever compared for
		// "later than", and the one writer per execute is the render thread doing the submitting.
		return s_execute_seq.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	bool is_immediate_context(void *native)
	{
		if (native == nullptr)
			return false;
		std::lock_guard<std::mutex> lock(s_mutex);
		return s_immediate && native == s_immediate.Get();
	}

	bool upscale_engaged() { return s_upscale_consumers_seen.load(std::memory_order_relaxed); }

	ID3D11ShaderResourceView *note_composite_draw(ID3D11Resource *scene, uint32_t rt_width, uint32_t rt_height)
	{
		if (scene == nullptr)
			return nullptr;

		// THE MASTER SWITCH HAS TO REACH THE REDIRECT TOO. This is the P4-011 freeze.
		//
		// Unticking Enabled stops the capture (capture_taa_draw) and the evaluate (flush_ready), so
		// nothing writes s_delivery any more. Its SRV stays perfectly valid, and this function used
		// to hand it back regardless - so the composite went on sampling a texture nobody refreshes.
		// The scene froze on the last upscaled frame while the UI, which the composite draws from a
		// separate layer, carried on moving over the top of it. Game logic and input were never
		// touched, which is exactly what made it read as "rendering frozen, game still running".
		//
		// Upscale mode only, which is why the toggle behaved correctly at 100%: in DLAA `larger` is
		// false, nothing is redirected, and the game's own TAA draw refills its own target.
		//
		// Gated on dlss::available() and dlss::faulted() as well, for the same reason flush_ready
		// is: once NGX stops delivering, this texture freezes exactly as it did on the Enabled
		// toggle. Until P4-028 a failed evaluate did not reach this gate, and that is the frozen
		// scene the 2026-09-12 review called R1.
		if (!config::enabled.load() || !dlss::available() || dlss::faulted())
		{
			log::on_change("composite-topology",
				"composite: NOT redirected - DLSS is off or stopped, the game's own frame stands");
			return nullptr;
		}

		bool     known = false;
		uint32_t taa_w = 0, taa_h = 0;
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			taa_w = s_taa_history_w;
			taa_h = s_taa_history_h;
			for (const auto &h : s_taa_history)
				if (h.Get() == scene) { known = true; break; }
		}

		(known ? s_comp_scene_known : s_comp_scene_unknown).fetch_add(1, std::memory_order_relaxed);

		// A target strictly larger than the scene is the positive identification of a display-res
		// consumer of a low-res frame - i.e. the pass Phase 4 has to take over. Requiring "strictly
		// larger" rather than "== display resolution" is deliberate: it cannot be fooled by a
		// same-size offscreen user, and it does not need to know the display resolution at all.
		const bool larger = known && taa_w != 0 && rt_width > taa_w && rt_height > taa_h;
		if (larger)
			s_comp_rt_larger.fetch_add(1, std::memory_order_relaxed);

		// P4-018 mode 2. At DLAA the composite draws into a target the same size as the scene it
		// samples, and that scene is the TAA output we would otherwise copy into. Redirecting it
		// to our own texture instead takes the game's rotating pair out of the delivery path
		// entirely - there is then no pairing left to get wrong, which is the property the
		// upscale path has and this one does not.
		const bool same_size = known && taa_w != 0 && rt_width == taa_w && rt_height == taa_h;
		const bool redirect  = larger || (same_size && config::dlaa_delivery() >= 2);

		// One line per distinct topology, not per draw. This is the whole recon result: what the
		// composite samples, what it draws into, and whether the pairing key resolved.
		log::on_change("composite-topology",
			"composite: scene %s (%ux%u) -> target %ux%u | %s",
			known ? "IS a known TAA output" : "is NOT any TAA output we have seen",
			taa_w, taa_h, rt_width, rt_height,
			larger ? "UPSCALING - redirecting it to our display-res result"
			       : (same_size
			          ? (redirect ? "1:1 - DlaaDelivery=2, redirecting it to our own texture"
			                      : "1:1 - the composite already samples our DLAA result, nothing to redirect")
			          : "no usable relationship - not redirected"));

		if (!redirect)
			return nullptr;

		// Confirmed: a display-res consumer of a low-res scene, recording now. Latch it, so the NEXT
		// capture switches to upscale mode. Deliberately in this order - the redirect is proven to
		// engage before any capture starts relying on it, which costs one frame of DLAA-at-render-res
		// and buys the guarantee that we never passthrough into a frame nobody redirects.
		s_upscale_consumers_seen.store(true, std::memory_order_relaxed);

		// Rebind only once there is something to rebind TO. Before the first evaluate has delivered,
		// the delivery texture is empty; showing the game its own low-res frame for one frame is
		// correct, showing it an uninitialised texture is not.
		std::lock_guard<std::mutex> lock(s_mutex);
		return s_delivery_srv ? s_delivery_srv.Get() : nullptr;
	}

	void flush_ready(ID3D11DeviceContext *immediate, ID3D11Resource *composite_scene, bool at_composite)
	{
		DLSS_TRACE("flush_ready");
		log::once("h-flush-ready", "handler reached: flush_ready on the immediate context (first fire)");

		if (immediate == nullptr || !config::enabled.load() || !dlss::available() || dlss::faulted())
			return;

		const int mode = config::dlaa_delivery();
		s_flush_calls.fetch_add(1, std::memory_order_relaxed);
		// Per-FRAME, and composites only, so `no-flush` keeps one meaning in all three modes:
		// "this frame had no execute of the kind the shipped build delivers at". Counting every
		// execute here would make that number a property of the mode instead of the frame.
		if (at_composite)
			s_frame_flushes.fetch_add(1, std::memory_order_relaxed);

		Pending entry;
		{
			std::lock_guard<std::mutex> lock(s_mutex);

			// Three candidates, found in one pass, because the audit needs all three whichever
			// one the mode goes on to use.
			//
			//   first_ready     - what 1.0.x picks: the oldest entry whose list has been executed.
			//   first_submitted - the same, minus any entry that only became ready during THIS
			//                     execute. ReShade fires before the native ExecuteCommandList, so
			//                     such an entry's snapshot copies are recorded and NOT submitted;
			//                     evaluating it reads the ring slot's previous tenant.
			//   newest_paired   - the newest entry whose delivery target is the very texture the
			//                     composite in this list samples. That is the pairing key a FIFO
			//                     does not have, and it is the one the game's rotating pair needs.
			constexpr size_t none = static_cast<size_t>(-1);
			const uint64_t   seq  = s_execute_seq.load(std::memory_order_relaxed);
			const size_t     n    = s_pending.size();

			size_t first_ready = none, first_submitted = none, newest_paired = none;
			for (size_t i = 0; i < n; ++i)
			{
				const Pending &p = s_pending[i];
				if (!p.ready)
					continue;
				if (first_ready == none)
					first_ready = i;
				if (p.ready_seq >= seq)
					continue;
				if (first_submitted == none)
					first_submitted = i;
				if (composite_scene != nullptr && !p.upscale && p.output.Get() == composite_scene)
					newest_paired = i;
			}

			// The audit, taken BEFORE the mode picks, so the numbers describe the frame rather
			// than the branch, and taken ONLY at a composite - the one moment all three modes
			// have in common and the only one where "nothing was ready" is a fault rather than
			// the ordinary state of an arbitrary execute.
			//
			// `pair_*` deliberately judges first_ready - the SHIPPED choice - in every mode,
			// because what it is measuring is whether the shipped choice is the wrong one.
			if (at_composite)
			{
				if (first_ready == none)
					s_flush_nothing_ready.fetch_add(1, std::memory_order_relaxed);
				else if (first_submitted == none)
					s_flush_same_execute.fetch_add(1, std::memory_order_relaxed);

				if (composite_scene == nullptr)
					s_pair_unknown.fetch_add(1, std::memory_order_relaxed);
				else if (first_ready != none)
					(s_pending[first_ready].output.Get() == composite_scene ? s_pair_match : s_pair_mismatch)
						.fetch_add(1, std::memory_order_relaxed);

				// Nothing to deliver - and run 26 proved that is because the game ran no TAA pass
				// this frame at all, not because we lost one. What the player sees is decided
				// here and nowhere else: the composite reads one of the game's rotating pair, and
				// only one of the two holds our last result.
				//
				// Meaningful ONLY while the composite still samples that pair. Once the redirect
				// is latched it reads our own texture instead, and this comparison would be
				// reporting on something that no longer decides anything.
				if (first_ready == none && composite_scene != nullptr && !upscale_engaged())
					(s_last_delivered_target.load(std::memory_order_relaxed) == composite_scene
						? s_stale_same : s_stale_other).fetch_add(1, std::memory_order_relaxed);
			}

			size_t pick = (mode == 0)
				? first_ready
				: (newest_paired != none ? newest_paired : first_submitted);

			if (pick == none)
				return; // nothing submitted yet - leave whatever is in the target alone

			entry = std::move(s_pending[pick]);

			// Anything older aimed at the same target is a frame nobody can show any more.
			// Leaving them turns one hiccup into a permanent one-frame lag, which is a steady
			// wrongness rather than a visible one - the worst kind to be handed in a bug report.
			if (mode >= 1)
			{
				for (size_t i = pick; i-- > 0; )
				{
					if (s_pending[i].ready && s_pending[i].output.Get() == entry.output.Get())
					{
						s_pending.erase(s_pending.begin() + static_cast<ptrdiff_t>(i));
						s_dropped_superseded.fetch_add(1, std::memory_order_relaxed);
						--pick;
					}
				}
			}

			s_pending.erase(s_pending.begin() + static_cast<ptrdiff_t>(pick));
		}

		// The feature's output size is the display size in upscale mode and the render size in DLAA.
		// ensure_feature falls back to DLAA on its own if the display size is unknown or smaller,
		// so a bad swapchain report degrades rather than upscales to nonsense.
		const uint32_t target_w = entry.upscale
			? status::display_width.load(std::memory_order_relaxed) : entry.width;
		const uint32_t target_h = entry.upscale
			? status::display_height.load(std::memory_order_relaxed) : entry.height;

		// P4-032 (ARCHITECTURE §15): the scene is PQ while the game draws its HDR composite.
		const bool scene_pq = config::pq_linear() && status::scene_pq.load(std::memory_order_relaxed);
		if (!dlss::ensure_feature(immediate, entry.width, entry.height, target_w, target_h, entry.hdr, scene_pq))
			return;

		// The upscale colour: snapshot the FINISHED low-res frame out of the game's TAA target now,
		// on the immediate context, right before the evaluate. By this point the passthrough has run
		// and so has every post-TAA low-res pass, because this is the composite's own execute.
		//
		// The copy is the B19 fix and it is not an optimisation to remove later. NGX D3D11's network
		// reads its inputs out of band, so handing it the game's live rotating texture bakes another
		// frame's content into the result - seven rounds of a flicker hunt on the reference before
		// that was believed.
		if (entry.upscale)
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			ComPtr<ID3D11Texture2D> &snap = s_upscale_snap[s_upscale_snap_next];
			s_upscale_snap_next = (s_upscale_snap_next + 1) % k_ring_depth;

			D3D11_TEXTURE2D_DESC src_desc = {};
			entry.output->GetDesc(&src_desc);

			bool need_new = !snap;
			if (!need_new)
			{
				D3D11_TEXTURE2D_DESC have = {};
				snap->GetDesc(&have);
				need_new = have.Width != src_desc.Width || have.Height != src_desc.Height ||
				           have.Format != src_desc.Format;
			}
			if (need_new)
			{
				D3D11_TEXTURE2D_DESC desc = src_desc;
				desc.Usage          = D3D11_USAGE_DEFAULT;
				desc.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
				desc.CPUAccessFlags = 0;
				desc.MiscFlags      = 0;
				// Create before releasing: NGX tracks resources by object identity, and handing a
				// fresh allocation the address of one it just saw freed has delivered garbage on
				// the reference implementation after resolution changes.
				ComPtr<ID3D11Texture2D> created;
				if (FAILED(s_device->CreateTexture2D(&desc, nullptr, &created)))
				{
					log::once("upscale-snap-fail",
						"capture: upscale colour snapshot creation failed at %ux%u - falling back to "
						"a vanilla frame this run", src_desc.Width, src_desc.Height);
					return;
				}
				snap = created;
				log::write("capture: upscale colour snapshot ready %ux%u format=%u",
					src_desc.Width, src_desc.Height, static_cast<uint32_t>(src_desc.Format));
			}

			immediate->CopyResource(snap.Get(), entry.output.Get());
			entry.color = snap;
		}

		if (!entry.color)
			return;

		// Motion vectors were decoded at the draw, into this entry's own ring-slot texture, by a
		// dispatch recorded in the same command list - so by the time we are here, that list has
		// executed and the texture holds this frame's motion. Nothing to do but pick it.
		ID3D11Resource *motion = s_motion_zero.Get();
		if (entry.motion_decoded)
		{
			motion = entry.motion_decoded.Get();
			s_motion_decoded_count.fetch_add(1, std::memory_order_relaxed);
		}

		dlss::EvaluateParams params;
		params.color         = entry.color.Get();
		params.depth         = entry.depth.Get();
		params.motion        = motion;
		params.exposure      = s_exposure_one.Get();

		params.render_width  = entry.width;
		params.render_height = entry.height;
		// HISTORY DISCARD AT A SCENE CUT (dlss-modding B34; docs/ARCHITECTURE.md).
		//
		// `params.reset` was declared, documented "history discard (resolution change, cut)" and
		// wired through to NGX's InReset when this project was written - and then never assigned by
		// anything, in four sibling projects at once. So DLSS accumulated history straight across
		// every loading-screen exit and area change. This is the assignment that was missing.
		//
		// It is a PER-EVALUATE FLAG on an existing feature and creates or destroys nothing.
		// Worst case from a false positive is ONE soft frame, and the log names it.
		params.reset         = entry.scene_cut && config::dlss_reset_on_cut();
		if (entry.scene_cut)
			log::write("dlss: SCENE CUT at capture - InReset %s (%ux%u)",
				params.reset ? "SET" : "suppressed by DlssResetOnCut=0", entry.width, entry.height);

		params.jitter_x      = entry.jitter_x;
		params.jitter_y      = entry.jitter_y;

		// NGX's D3D11 evaluate is a compute path and it does not put the context back as it found
		// it. We are running on the game's own immediate context, before its ExecuteCommandList: if
		// that call passes RestoreContextState=TRUE, D3D11 saves whatever state is current at that
		// moment - which would be NGX's leavings, not the game's - and hands it back afterwards.
		//
		// Scope is deliberate: the compute stage plus the output-merger bindings. NGX D3D11 runs
		// compute and does not draw, so the graphics shader stages should be untouched. If a
		// symptom ever appears that this does not explain, widen this before theorising.
		ComPtr<ID3D11ComputeShader>       prev_cs;
		ID3D11ShaderResourceView         *prev_cs_srv[8] = {};
		ID3D11Buffer                     *prev_cs_cb[8]  = {};
		ID3D11SamplerState               *prev_cs_smp[4] = {};
		ID3D11UnorderedAccessView        *prev_cs_uav[8] = {};
		ID3D11RenderTargetView           *prev_rtv[8]    = {};
		ComPtr<ID3D11DepthStencilView>    prev_dsv;
		immediate->CSGetShader(prev_cs.GetAddressOf(), nullptr, nullptr);
		immediate->CSGetShaderResources(0, 8, prev_cs_srv);
		immediate->CSGetConstantBuffers(0, 8, prev_cs_cb);
		immediate->CSGetSamplers(0, 4, prev_cs_smp);
		immediate->CSGetUnorderedAccessViews(0, 8, prev_cs_uav);
		immediate->OMGetRenderTargets(8, prev_rtv, prev_dsv.GetAddressOf());

		ID3D11Resource *result = nullptr;
		const bool evaluated = dlss::evaluate(immediate, params, &result);

		immediate->CSSetShader(prev_cs.Get(), nullptr, 0);
		immediate->CSSetShaderResources(0, 8, prev_cs_srv);
		immediate->CSSetConstantBuffers(0, 8, prev_cs_cb);
		immediate->CSSetSamplers(0, 4, prev_cs_smp);
		immediate->CSSetUnorderedAccessViews(0, 8, prev_cs_uav, nullptr);
		immediate->OMSetRenderTargets(8, prev_rtv, prev_dsv.Get());

		// Get* handed us references; the Set* calls took their own.
		for (auto *p : prev_cs_srv) if (p != nullptr) p->Release();
		for (auto *p : prev_cs_cb)  if (p != nullptr) p->Release();
		for (auto *p : prev_cs_smp) if (p != nullptr) p->Release();
		for (auto *p : prev_cs_uav) if (p != nullptr) p->Release();
		for (auto *p : prev_rtv)    if (p != nullptr) p->Release();

		if (!evaluated || result == nullptr)
			return;

		s_evaluated.fetch_add(1, std::memory_order_relaxed);
		status::evaluated_total.fetch_add(1, std::memory_order_relaxed);
		log::once("first-evaluate", "dlss: first evaluate returned a result (%ux%u, jitter %.4f/%.4f)",
			entry.width, entry.height, entry.jitter_x, entry.jitter_y);

		// Upscale delivery. The result is at display resolution and must NOT go back into the game's
		// TAA target - that texture is render-res, and the composite has already been rebound to
		// sample our delivery texture instead.
		//
		// The delivery texture exists rather than binding NGX's output directly because the rebind
		// was recorded into the composite's command list frames ago and has to stay valid across
		// every NGX feature recreation. Its identity is stable; only its contents change, and they
		// change here - immediately before the list that samples it executes.
		if (entry.upscale)
		{
			std::lock_guard<std::mutex> lock(s_mutex);

			D3D11_TEXTURE2D_DESC res_desc = {};
			if (ComPtr<ID3D11Texture2D> res_tex; SUCCEEDED(result->QueryInterface(IID_PPV_ARGS(&res_tex))) && res_tex)
				res_tex->GetDesc(&res_desc);

			if (res_desc.Width == 0)
				return;

			if (!s_delivery || s_delivery_w != res_desc.Width || s_delivery_h != res_desc.Height ||
				s_delivery_format != res_desc.Format)
			{
				D3D11_TEXTURE2D_DESC desc = res_desc;
				desc.Usage          = D3D11_USAGE_DEFAULT;
				desc.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
				desc.CPUAccessFlags = 0;
				desc.MiscFlags      = 0;

				ComPtr<ID3D11Texture2D>          created;
				ComPtr<ID3D11ShaderResourceView> created_srv;
				if (FAILED(s_device->CreateTexture2D(&desc, nullptr, &created)) ||
					FAILED(s_device->CreateShaderResourceView(created.Get(), nullptr, &created_srv)))
				{
					log::once("delivery-create-fail",
						"capture: upscale delivery texture creation failed at %ux%u - the composite "
						"keeps its own low-res frame", res_desc.Width, res_desc.Height);
					return;
				}
				s_delivery        = created;
				s_delivery_srv    = created_srv;
				s_delivery_w      = res_desc.Width;
				s_delivery_h      = res_desc.Height;
				s_delivery_format = res_desc.Format;
				log::write("capture: upscale delivery texture ready %ux%u format=%u",
					res_desc.Width, res_desc.Height, static_cast<uint32_t>(res_desc.Format));
			}

			immediate->CopyResource(s_delivery.Get(), result);
			s_delivered.fetch_add(1, std::memory_order_relaxed);
			s_frame_deliveries.fetch_add(1, std::memory_order_relaxed);
			s_upscale_delivered.fetch_add(1, std::memory_order_relaxed);
			status::delivered_total.fetch_add(1, std::memory_order_relaxed);
			status::last_delivered_frame.store(status::frames.load(std::memory_order_relaxed) + 1,
				std::memory_order_relaxed);
			log::once("first-upscale-delivery",
				"dlss: first UPSCALE delivery - %ux%u result into the display-res delivery texture",
				res_desc.Width, res_desc.Height);
			return;
		}

		// DLAA delivery, unchanged: into the texture the game's TAA draw wrote, which the composite
		// is about to read. CopyResource requires identical dimensions and compatible formats; if
		// they ever diverge, skipping leaves the game's own TAA frame on screen.
		D3D11_TEXTURE2D_DESC out_desc = {};
		entry.output->GetDesc(&out_desc);
		if (out_desc.Width == entry.width && out_desc.Height == entry.height)
		{
			immediate->CopyResource(entry.output.Get(), result);
			s_last_delivered_target.store(entry.output.Get(), std::memory_order_relaxed);
			s_delivered.fetch_add(1, std::memory_order_relaxed);
			s_frame_deliveries.fetch_add(1, std::memory_order_relaxed);
			status::delivered_total.fetch_add(1, std::memory_order_relaxed);
			status::last_delivered_frame.store(status::frames.load(std::memory_order_relaxed) + 1,
				std::memory_order_relaxed);
			log::once("first-delivery", "dlss: first delivery into the game's TAA target (%ux%u)",
				out_desc.Width, out_desc.Height);
		}
		else
		{
			log::once("delivery-mismatch",
				"dlss: delivery skipped - output %ux%u does not match capture %ux%u",
				out_desc.Width, out_desc.Height, entry.width, entry.height);
		}
	}

	void on_present()
	{
		// ---- the per-frame delivery audit (P4-018) ------------------------------------------
		//
		// One frame's worth of the three facts, taken and reset here because Present is the only
		// place a frame ends. Everything else this file counts is an interval total, and an
		// interval total is structurally blind to the fault being hunted: captures and deliveries
		// can balance perfectly over 600 frames while every single one of those frames showed the
		// PREVIOUS frame's picture.
		//
		// A BLIND frame is one that presented without a delivery while DLSS was demonstrably
		// running. At DLAA that is not a missing improvement, it is a wrong picture: the game's
		// own TAA draw was skipped, so the target still holds the last DLSS result and the
		// composite samples that. A run of blind frames among good ones is exactly what flicker
		// looks like.
		//
		// "While DLSS was demonstrably running" is why the previous frame's capture count is kept
		// as well. The engine records the next frame's TAA list before this frame presents, so
		// captures land one frame either side of where a naive reading would put them; requiring
		// a capture in THIS frame alone would invent blind frames out of that jitter. Two frames
		// of window costs nothing and cannot be fooled by it.
		{
			const uint32_t captures   = s_frame_captures.exchange(0, std::memory_order_relaxed);
			const uint32_t deliveries = s_frame_deliveries.exchange(0, std::memory_order_relaxed);
			const uint32_t flushes    = s_frame_flushes.exchange(0, std::memory_order_relaxed);

			static uint32_t prev_captures = 0;   // Present thread only
			const bool dlss_running = (captures != 0 || prev_captures != 0);
			prev_captures = captures;

			// Maxima, not means. "1.00 TAA draws per frame" is the same average whether every
			// frame has one or half have none and half have two, and those are different bugs.
			{
				uint32_t seen = s_taa_per_frame_max.load(std::memory_order_relaxed);
				while (captures > seen &&
					!s_taa_per_frame_max.compare_exchange_weak(seen, captures, std::memory_order_relaxed))
					; // another writer raised it first; re-read and retry
			}
			{
				uint32_t seen = s_flush_per_frame_max.load(std::memory_order_relaxed);
				while (flushes > seen &&
					!s_flush_per_frame_max.compare_exchange_weak(seen, flushes, std::memory_order_relaxed))
					;
			}

			if (dlss_running && flushes == 0)
				s_frames_no_flush.fetch_add(1, std::memory_order_relaxed);

			if (dlss_running && deliveries == 0)
			{
				s_blind_frames.fetch_add(1, std::memory_order_relaxed);
				if (s_blind_run == 0)
					s_blind_episodes.fetch_add(1, std::memory_order_relaxed);
				++s_blind_run;

				uint32_t longest = s_blind_longest.load(std::memory_order_relaxed);
				while (s_blind_run > longest &&
					!s_blind_longest.compare_exchange_weak(longest, s_blind_run, std::memory_order_relaxed))
					;
			}
			else if (s_blind_run != 0)
			{
				// One line per episode, at LogLevel 1, capped at 20 for the whole session. The
				// timestamp is the point of it: the user says "it flickered here", and this is
				// what that sentence has to be matched against. Capped because a burst that
				// alternates every frame would otherwise write 120 lines a second.
				if (s_blind_logged < 20)
				{
					++s_blind_logged;
					log::write("capture: %u consecutive frame%s presented with NO DLSS delivery"
						" - the composite showed the previous frame's picture%s",
						s_blind_run, s_blind_run == 1 ? "" : "s",
						s_blind_logged == 20 ? " (further episodes counted, not logged)" : "");
				}
				s_blind_run = 0;
			}
		}

		std::lock_guard<std::mutex> lock(s_mutex);
		for (auto it = s_pending.begin(); it != s_pending.end();)
		{
			if (++(it->presents_survived) > k_max_presents)
			{
				it = s_pending.erase(it);
				s_dropped_aged.fetch_add(1, std::memory_order_relaxed);
			}
			else
			{
				++it;
			}
		}
	}

	Stats stats_snapshot_and_reset()
	{
		Stats out = {};
		out.captured        = s_captured.exchange(0, std::memory_order_relaxed);
		out.evaluated       = s_evaluated.exchange(0, std::memory_order_relaxed);
		out.delivered       = s_delivered.exchange(0, std::memory_order_relaxed);
		out.dropped_aged    = s_dropped_aged.exchange(0, std::memory_order_relaxed);
		out.dropped_full    = s_dropped_full.exchange(0, std::memory_order_relaxed);
		out.jitter_fallback = s_jitter_fallback.exchange(0, std::memory_order_relaxed);
		out.motion_dispatched = s_motion_dispatched.exchange(0, std::memory_order_relaxed);
		out.motion_decoded  = s_motion_decoded_count.exchange(0, std::memory_order_relaxed);
		out.comp_scene_known   = s_comp_scene_known.exchange(0, std::memory_order_relaxed);
		out.comp_scene_unknown = s_comp_scene_unknown.exchange(0, std::memory_order_relaxed);
		out.comp_rt_larger     = s_comp_rt_larger.exchange(0, std::memory_order_relaxed);
		out.upscale_delivered  = s_upscale_delivered.exchange(0, std::memory_order_relaxed);

		out.blind_frames        = s_blind_frames.exchange(0, std::memory_order_relaxed);
		out.blind_episodes      = s_blind_episodes.exchange(0, std::memory_order_relaxed);
		out.blind_longest       = s_blind_longest.exchange(0, std::memory_order_relaxed);
		out.frames_no_flush     = s_frames_no_flush.exchange(0, std::memory_order_relaxed);
		out.flush_calls         = s_flush_calls.exchange(0, std::memory_order_relaxed);
		out.flush_nothing_ready = s_flush_nothing_ready.exchange(0, std::memory_order_relaxed);
		out.flush_same_execute  = s_flush_same_execute.exchange(0, std::memory_order_relaxed);
		out.pair_match          = s_pair_match.exchange(0, std::memory_order_relaxed);
		out.pair_mismatch       = s_pair_mismatch.exchange(0, std::memory_order_relaxed);
		out.pair_unknown        = s_pair_unknown.exchange(0, std::memory_order_relaxed);
		out.taa_per_frame_max   = s_taa_per_frame_max.exchange(0, std::memory_order_relaxed);
		out.flush_per_frame_max = s_flush_per_frame_max.exchange(0, std::memory_order_relaxed);
		out.dropped_superseded  = s_dropped_superseded.exchange(0, std::memory_order_relaxed);
		out.stale_same          = s_stale_same.exchange(0, std::memory_order_relaxed);
		out.stale_other         = s_stale_other.exchange(0, std::memory_order_relaxed);
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			out.pending_now = static_cast<uint32_t>(s_pending.size());
		}
		return out;
	}
}
