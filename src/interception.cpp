#include "interception.h"

#include <cmath>

#include "capture.h"
#include "crashguard.h"
#include "config.h"
#include "dlss.h"
#include "log.h"
#include "paths.h"
#include "reflex.h"
#include "samplers.h"
#include "shaders.h"
#include "status.h"
#include "transparency.h"
#include "vignette.h"

#include <reshade.hpp>
#include <utils/crc32_hash.hpp>

#include <atomic>
#include <cstring>
#include <mutex>

#include <d3d11.h>
#include <wrl/client.h>
#include <Windows.h>

namespace dlssdx11::interception
{
	namespace
	{
		using namespace reshade::api;
		using Microsoft::WRL::ComPtr;

		// ---- matched pipelines -----------------------------------------------------------------
		//
		// A D3D11 `pipeline` handle is an ID3D11PixelShader*. The game creates its shaders once per
		// device, and this session saw 31 devices, so one slot per shader would not do. A small
		// fixed array keeps the draw-time lookup to a handful of integer compares with no map, no
		// allocation and no lock.
		//
		// Entries MUST be cleared on destroy_pipeline. A destroyed shader's address can be handed
		// straight back to the next allocation, and a stale entry would then mis-identify an
		// unrelated shader as the TAA pass. With 30 throwaway devices creating and destroying
		// shaders at load, that is a real race, not a theoretical one.
		constexpr size_t k_max_tracked = 32;

		std::atomic<uint64_t> s_tracked_handle[k_max_tracked];
		std::atomic<uint8_t>  s_tracked_kind[k_max_tracked];

		std::atomic<uint32_t> s_pixel_shaders_hashed { 0 };
		std::atomic<uint32_t> s_tracked_count        { 0 };

		// ---- per-frame counters ------------------------------------------------------------------

		std::atomic<uint32_t> s_taa_draws_this_frame       { 0 };
		std::atomic<uint32_t> s_composite_draws_this_frame { 0 };
		std::atomic<uint32_t> s_taa_draws_total            { 0 };
		std::atomic<uint32_t> s_composite_draws_total      { 0 };

		// ---- WHICH ROUTE EACH MATCHED PASS ARRIVES ON, AND WHY ORIGINS IS THE ODD ONE OUT --------
		//
		// Subscribing to a ReShade event is what makes it intercept that event for the WHOLE
		// process, so a subscription nothing acts on is not free - it is an event built and
		// dispatched per draw of that kind, whose handler loads a pointer, compares an enum and
		// returns. In this family of mods that is the largest saving available outside NGX itself.
		//
		// Every sibling has now dropped a route on evidence:
		//   Wildlands   both passes are plain non-indexed Draws - MEASURED, 18 620 of them over a
		//               whole session, zero on indexed and zero on indirect (its run 6)
		//   Odyssey     TAA is DrawInstancedIndirect, composite is a plain Draw(4) - both TRACED,
		//               so `draw_indexed` was dropped in ODY-007 / ODYFG-005
		//
		// Origins has HALF the answer. Odyssey's own ARCHITECTURE 2a records that "Origins' TAA was
		// a plain Draw(4)", which is why this add-on never subscribed to indirect at all. But the
		// pass Phase 4 redirects is a DIFFERENT draw - the UI-composite - and no trace of this game
		// survives to say which route IT arrives on. The Luma analyzer dump that would have answered
		// it is gone; only the Wildlands one is left.
		//
		// Inference is available and it is not enough. Odyssey's composite is the direct descendant
		// of this one, differing only in which SRV slot the scene arrives at, and AnvilNext issues
		// full-screen passes as Draw(4). That is a strong guess about a different build of a
		// different game, and this family's own rule is to port the METHOD that produced a constant
		// rather than the constant. So: the counters ship, the DEFAULT DOES NOT MOVE, and the first
		// LogLevel=2 session settles it in one line.
		std::atomic<uint32_t> s_taa_via_draw      { 0 };
		std::atomic<uint32_t> s_taa_via_indexed   { 0 };
		std::atomic<uint32_t> s_comp_via_draw     { 0 };
		std::atomic<uint32_t> s_comp_via_indexed  { 0 };
		std::atomic<bool>     s_all_draw_routes_subscribed { false };
		std::atomic<bool>     s_taa_shader_seen            { false };
		std::atomic<bool>     s_composite_shader_seen      { false };
		std::atomic<bool>     s_route_warning_said         { false };
		std::atomic<uint32_t> s_taa_draws_skipped          { 0 };
		std::atomic<uint32_t> s_composite_redirected      { 0 };

		// Frame pacing. Only ever touched on the present thread except for the worst-case CAS,
		// which is atomic for tidiness rather than because a second writer is expected.
		int64_t               s_last_present_qpc   = 0;
		std::atomic<int64_t>  s_frame_qpc_total    { 0 };
		std::atomic<int64_t>  s_frame_qpc_worst    { 0 };
		std::atomic<uint32_t> s_frame_qpc_count    { 0 };

		// ---- the jitter shadow (§10 rule 1) --------------------------------------------------------
		//
		// The whole CPU argument of this project rests on never reading the constant buffer back
		// from the GPU. Instead: learn which buffers the game binds at b5 on a TAA draw, then read
		// the 64 bytes we need out of the mapped pointer at unmap time, before the driver takes it
		// back. ReShade fires map_buffer_region AFTER Map and unmap_buffer_region BEFORE Unmap, so
		// the pointer is valid in both.
		//
		// The engine round-robins constant buffers, and run 3 showed it rotates through MORE THAN 32
		// of them at b5 - the fixed array saturated and ~1-2% of frames resolved no jitter at all.
		// At 60 fps that is about one jitter-less frame per second, which in Phase 3 would present
		// as intermittent wobble (B5): the artifact that is hardest of all to attribute.
		//
		// So this is an open-addressed table, not an array, sized so that saturation is not a
		// thing that happens. Power of two for the mask.
		//
		// Run 12 found that "does not happen" was wrong: the table was insert-only, because
		// on_destroy_resource left the key in place to avoid breaking the probe chain running
		// through its slot. Every CB5-shaped buffer the game ever created therefore held a slot
		// forever, occupancy climbed 76 -> 447 of 512 in fifty seconds of play, and insertions
		// began failing. Nothing crashed - jitter would simply have fallen back to (0,0) and the
		// image would have quietly got worse.
		//
		// The fix is the textbook one: a distinct tombstone key that lookups probe THROUGH and
		// insertions may reclaim. Growing the table alone would only have delayed saturation.
		constexpr size_t k_watch_slots = 2048;
		constexpr size_t k_watch_mask  = k_watch_slots - 1;

		// 0 means "never used, the probe chain ends here"; 1 means "used, then freed - keep
		// probing, but you may take this slot". No real ID3D11Buffer* is ever 1.
		constexpr uint64_t k_watch_tombstone = 1;

		// CB5's ByteWidth is 128 (run 2), i.e. 32 floats. We shadow all of them because run 2 also
		// showed the §5a field offsets do not validate, and a full dump is what identifies the real
		// layout without a second test cycle.
		constexpr size_t k_cb5_floats = 32;

		struct Watched
		{
			std::atomic<uint64_t> buffer     { 0 };   // ID3D11Buffer* as an identity token only
			std::atomic<void *>   mapped_ptr { nullptr };
			std::atomic<uint32_t> generation { 0 };   // liveness proof: 0 = never written
			uint32_t              byte_width { 0 };
			float                 shadow[k_cb5_floats] = {};
		};

		Watched               s_watched[k_watch_slots];
		std::atomic<uint32_t> s_watched_count     { 0 }; // live occupants, tombstones excluded
		std::atomic<uint32_t> s_watched_reclaimed { 0 }; // slots handed back by destroy_resource

		// Fibonacci hashing over the pointer. Buffer addresses are 16-byte aligned at best, so the
		// low bits carry no information and are shifted out first.
		constexpr size_t watch_hash(uint64_t handle)
		{
			return static_cast<size_t>(((handle >> 4) * 0x9E3779B97F4A7C15ull) >> 40) & k_watch_mask;
		}

		// ---- what the TAA draw actually resolved -----------------------------------------------
		//
		// Run 2's bug, recorded so it is not repeated: the old code stored ONE global shadow and
		// overwrote it on every unmap of ANY watched buffer. Eight buffers are mapped per frame and
		// only one of them is the buffer bound at b5 for that frame's TAA draw, so the shadow held
		// whichever unrelated write happened last. The engine is entitled to reuse one cbuffer
		// object for completely unrelated data - that is architecture warning 7, and it bit us.
		//
		// The fix is to key the shadow by buffer and resolve it at the draw, where b5 tells us
		// which buffer this draw will actually read.
		std::atomic<float>    s_jitter_x { 0.0f };
		std::atomic<float>    s_jitter_y { 0.0f };
		std::atomic<uint32_t> s_jitter_resolved   { 0 }; // draws that used the bound buffer's own shadow
		std::atomic<uint32_t> s_jitter_unresolved { 0 }; // draws that fell back to the global newest
		std::atomic<uint32_t> s_map_writes        { 0 };
		std::atomic<uint32_t> s_map_rejected      { 0 };

		// ---- learning buffers at MAP time (§9b correction 1) --------------------------------------
		//
		// Learning a CB5 object the first time it is seen bound at a TAA draw structurally misses the
		// first frame of every NEW object, because that frame's Map/Unmap has already happened by the
		// time the draw is reached. The engine introduces new CB5 objects continuously - several per
		// second in steady gameplay - so this is not an edge case, it is the measured 1-2% of frames
		// that resolved nothing. Enlarging the table did not touch the cause.
		//
		// So: adopt at Map any write-mapped buffer whose size matches the TAA cbuffer's, and let the
		// content fingerprint at Unmap throw out the same-size impostors.
		std::atomic<uint32_t> s_cb5_bytewidth { 0 };   // learned at the first TAA capture; 0 = adoption off

		// Direct-mapped negative cache. This engine maps constant buffers at an enormous rate and the
		// size query must run once per buffer object, not once per map. Relaxed atomics - a plain
		// 64-bit move on x64, so free - because several recording threads read and write it: entries
		// are only compared and overwritten whole, and a race costs one redundant query.
		//
		// Cleared on destroy_resource (P4-028). It was not, so a CB5-sized buffer born at the address
		// of a rejected one stayed "rejected" at Map until a TAA draw bound it and adopted it the
		// slow way - one fallback frame per recycled address, at best.
		constexpr size_t k_reject_slots = 256;
		std::atomic<uint64_t> s_reject_cache[k_reject_slots] = {};

		constexpr size_t reject_slot(uint64_t handle)
		{
			return static_cast<size_t>(handle >> 4) & (k_reject_slots - 1);
		}

		// ---- event volume (P3-021) -----------------------------------------------------------
		//
		// How many times per frame the game makes us do anything at all. Subscribing to draw and
		// map is what forces ReShade to intercept them, so these numbers ARE our per-call exposure,
		// and none of it can be reasoned about without knowing the multiplier: a handler costing
		// 100 ns is free at 150 calls a frame and expensive at 5 000.
		//
		// Striped by thread to keep the counting off a single contended cache line - these fire on
		// every worker thread the engine records on. Summed at report time; an occasional lost
		// increment would not change a number read to two significant figures.
		//
		// ⚠ P4-028: counted only at LogLevel=2, the one level whose report reads them. At the shipping
		// LogLevel=0 these were two to three atomic read-modify-writes on EVERY draw, map and unmap -
		// ~2 600 a frame (run 25) - for numbers nobody printed. And the "striping" striped nothing:
		// eight 4-byte lanes sit in one 64-byte cache line, so every recording thread still wrote the
		// same line. Each lane has its own line now.
		constexpr size_t k_volume_lanes = 8;
		struct Lane
		{
			std::atomic<uint32_t> n { 0 };
			char pad[64 - sizeof(std::atomic<uint32_t>)];   // explicit, so /W4 has no padding to warn about
		};
		static_assert(sizeof(Lane) == 64);
		alignas(64) Lane s_draw_events[k_volume_lanes];
		alignas(64) Lane s_map_events[k_volume_lanes];
		alignas(64) Lane s_unmap_events[k_volume_lanes];

		inline size_t volume_lane()
		{
			return static_cast<size_t>(GetCurrentThreadId() >> 2) & (k_volume_lanes - 1);
		}

		// One load of a plain int that only changes at config::load().
		inline bool counting()
		{
			return config::log_level() >= 2;
		}

		inline void count_event(Lane (&lanes)[k_volume_lanes])
		{
			if (!counting())
				return;
			lanes[volume_lane()].n.fetch_add(1, std::memory_order_relaxed);
			// P4-016: how much of the game's own recording overlaps a Reflex sleep. Read by the same
			// report, so it is gated with it.
			reflex::note_event();
		}

		uint32_t drain_volume(Lane (&lanes)[k_volume_lanes])
		{
			uint32_t total = 0;
			for (auto &lane : lanes)
				total += lane.n.exchange(0, std::memory_order_relaxed);
			return total;
		}

		// Newest validated jitter from ANY object - the fallback for a draw that binds a buffer we
		// have not yet learned. One frame of a neighbouring value beats zero, which would be a
		// visible wobble rather than a sub-pixel one.
		//
		// ONE 64-bit word, x in the low half and y in the high (P4-028). It was two atomics, so a
		// reader between the two stores of a newer write took x from one frame and y from another.
		std::atomic<uint64_t> s_global_jitter { 0 };
		std::atomic<bool>     s_global_jitter_valid { false };

		uint64_t pack_jitter(float x, float y)
		{
			uint32_t bx = 0, by = 0;
			std::memcpy(&bx, &x, sizeof(bx));
			std::memcpy(&by, &y, sizeof(by));
			return (static_cast<uint64_t>(by) << 32) | bx;
		}

		void unpack_jitter(uint64_t packed, float &x, float &y)
		{
			const uint32_t bx = static_cast<uint32_t>(packed);
			const uint32_t by = static_cast<uint32_t>(packed >> 32);
			std::memcpy(&x, &bx, sizeof(x));
			std::memcpy(&y, &by, sizeof(y));
		}

		// Identity is not enough: the engine reuses these buffer objects for unrelated data across
		// threads, so a write to a tracked object is not necessarily a TAA write. Accepting on
		// pointer identity alone consumes garbage as jitter, which presents as wobble (B5).
		//
		// Checks the whole layout rather than one field: two resolutions, both reciprocal pairs, and
		// the jitter's own magnitude bound. Confirmed against the real dump in run 3.
		bool looks_like_taa_cbuffer(const float *f)
		{
			auto valid_size = [](float size) {
				return size >= 16.0f && size <= 16384.0f && size == static_cast<float>(static_cast<int>(size));
			};
			auto reciprocal = [](float size, float inv) {
				const float product = size * inv;
				return product > 0.999f && product < 1.001f;
			};

			return valid_size(f[4]) && valid_size(f[5]) && valid_size(f[8]) && valid_size(f[9])
				&& reciprocal(f[4], f[6]) && reciprocal(f[5], f[7])
				&& reciprocal(f[8], f[10]) && reciprocal(f[9], f[11])
				&& f[12] > -8.0f && f[12] < 8.0f
				&& f[13] > -8.0f && f[13] < 8.0f;
		}

		// ---- per-command-list state ----------------------------------------------------------------

		struct __declspec(uuid("6f2a1d74-9c3b-4e05-8a71-2d5c0b93e118")) CommandListData
		{
			shaders::Kind current_pixel_shader = shaders::Kind::none;
			uint32_t      id                  = 0;
			bool          is_deferred         = false;
			bool          context_type_known  = false;

			// Set when a matched draw is RECORDED into this list, and propagated along the
			// execute chain. This is how the TAA and composite draws are correlated with their
			// eventual execution without decoding ReShade's command-list identity semantics -
			// run 5's trace showed `list#7 into list#139` and there is no reliable way to tell
			// from the ids alone which side is the container. Flags travel with the content.
			bool          carries_taa       = false;
			bool          carries_composite = false;

			// The texture the composite draw in this list samples at t87, travelling the same
			// route as the flags above. IDENTITY ONLY - never dereferenced, only compared - so it
			// is deliberately a raw pointer with no reference taken. Every texture it can name is
			// held alive independently by capture.cpp's TAA-output history for as long as the game
			// uses it, and a pointer we would never touch does not need to keep anything alive.
			//
			// At DLAA this is the pairing key: it says which half of the game's rotating TAA pair
			// the pass about to run is going to read, which is the one question the delivery queue
			// cannot answer from arrival order alone.
			ID3D11Resource *composite_scene = nullptr;
		};

		// ---- frame topology (what Phase 3 has to be built around) --------------------------------
		//
		// We know the TAA draw is RECORDED on a deferred context. What we do not yet know is where
		// its command list is EXECUTED relative to the pass that consumes the TAA output, and that
		// difference decides the whole Phase 3 design:
		//
		//   - if the composite is recorded on a LATER command list, we can snapshot at the TAA draw,
		//     evaluate on the immediate context at execute time, and write the result before anyone
		//     reads it. Workable.
		//   - if the composite is on the SAME list, then by the time that list has executed the
		//     game has already consumed its own TAA output, and writing DLSS's result afterwards is
		//     a frame too late. That needs a different structure entirely.
		//
		// NGX's D3D11 evaluate cannot be recorded into a deferred command list, so "just record it
		// at the draw position" is not on the table. Guessing between these costs a build and a
		// test run each time; logging the order costs neither.
		std::atomic<uint32_t> s_next_cmdlist_id { 1 };
		std::atomic<uint32_t> s_topology_frames { 0 };

		// Trace frames 2-4. Frame 1 is skipped deliberately: run 5 started tracing before the first
		// present and drowned the answer in ~100 startup events, most of them resource setup that
		// happens once and tells us nothing about steady-state frame structure.
		
		
		CommandListData *data_for(command_list *cmd_list)
		{
			auto *data = cmd_list->get_private_data<CommandListData>();
			return data != nullptr ? data : cmd_list->create_private_data<CommandListData>();
		}

		shaders::Kind kind_of(uint64_t handle)
		{
			if (handle == 0)
				return shaders::Kind::none;

			const uint32_t count = s_tracked_count.load(std::memory_order_acquire);
			for (uint32_t i = 0; i < count && i < k_max_tracked; ++i)
			{
				if (s_tracked_handle[i].load(std::memory_order_relaxed) == handle)
					return static_cast<shaders::Kind>(s_tracked_kind[i].load(std::memory_order_relaxed));
			}
			return shaders::Kind::none;
		}

		// ---- pipeline lifecycle ---------------------------------------------------------------------

		// Dump a matched shader's DXBC blob, once per kind.
		//
		// The decisive evidence for "is t86 the current colour or the TAA history" is inside the
		// shader itself - how it samples each register. Resource pointers cannot express intent;
		// the disassembly states it outright.
		//
		// We already hold the bytecode here: it is the very buffer we CRC-32. So this costs one file
		// write per matched shader and needs no external tool, no frame capture, and no swapping the
		// game's mod stack to something else.
		//
		// The bytecode is the GAME's, not ours. It is read locally for interoperability recon -
		// exactly what the §5a hashes and slot mapping already are - and never redistributed.
		// `*.cso` is gitignored, so a dump cannot be committed by accident.
		
		void on_init_pipeline(device *dev, pipeline_layout, uint32_t subobject_count,
			const pipeline_subobject *subobjects, pipeline handle)
		{
			DLSS_TRACE("init_pipeline");
			for (uint32_t i = 0; i < subobject_count; ++i)
			{
				if (subobjects[i].type != pipeline_subobject_type::pixel_shader)
					continue;

				const auto *desc = static_cast<const shader_desc *>(subobjects[i].data);
				if (desc == nullptr || desc->code == nullptr || desc->code_size == 0)
					continue;

				const uint32_t hash = compute_crc32(static_cast<const uint8_t *>(desc->code), desc->code_size);
				s_pixel_shaders_hashed.fetch_add(1, std::memory_order_relaxed);

				// P4-031 (ARCHITECTURE §14): a per-texel particle material gets the game's per-sample permutation beside it.
				if (dev != nullptr && dev->get_api() == device_api::d3d11)
					transparency::on_init_pixel_shader(reinterpret_cast<ID3D11Device *>(dev->get_native()),
						desc->code, desc->code_size, handle.handle);

				shaders::Kind kind = shaders::kind_for_hash(hash);
				// P4-030: the vignette's pass, by name (its permutations need not share a hash).
				if (kind == shaders::Kind::none && vignette::is_hdr_lighting_pass(desc->code, desc->code_size))
					kind = shaders::Kind::hdr_lighting;

				// Matched at PIPELINE CREATION, whatever route its draws later take. That is what
				// lets the route canary tell "the hash is wrong" from "the hash is right and its
				// draws are not reaching us".
				if (kind == shaders::Kind::taa)
					s_taa_shader_seen.store(true, std::memory_order_relaxed);
				else if (kind == shaders::Kind::composite_sdr || kind == shaders::Kind::composite_hdr)
					s_composite_shader_seen.store(true, std::memory_order_relaxed);
				if (kind == shaders::Kind::none)
					continue;

				// Reuse a slot cleared by destroy_pipeline before growing the array.
				uint32_t slot = UINT32_MAX;
				const uint32_t count = s_tracked_count.load(std::memory_order_acquire);
				for (uint32_t j = 0; j < count && j < k_max_tracked; ++j)
				{
					uint64_t expected = 0;
					if (s_tracked_handle[j].compare_exchange_strong(expected, handle.handle))
					{
						slot = j;
						break;
					}
				}

				if (slot == UINT32_MAX)
				{
					slot = s_tracked_count.fetch_add(1, std::memory_order_acq_rel);
					if (slot >= k_max_tracked)
					{
						s_tracked_count.store(k_max_tracked, std::memory_order_release);
						log::once("tracked-overflow",
							"WARNING: more than %zu matched shaders alive at once - not tracking further",
							k_max_tracked);
						continue;
					}
					s_tracked_handle[slot].store(handle.handle, std::memory_order_relaxed);
				}

				s_tracked_kind[slot].store(static_cast<uint8_t>(kind), std::memory_order_release);

				log::write("shader: matched %s hash=0x%08X handle=0x%llX (pixel shader #%u)",
					shaders::kind_name(kind), hash,
					static_cast<unsigned long long>(handle.handle),
					s_pixel_shaders_hashed.load());

			}
		}

		void on_destroy_pipeline(device *, pipeline handle)
		{
			DLSS_TRACE("destroy_pipeline");
			transparency::on_destroy_pipeline(handle.handle);
			const uint32_t count = s_tracked_count.load(std::memory_order_acquire);
			for (uint32_t i = 0; i < count && i < k_max_tracked; ++i)
			{
				if (s_tracked_handle[i].load(std::memory_order_acquire) != handle.handle)
					continue;

				// KIND FIRST, THEN THE HANDLE. The other order (until P4-028) freed the slot before
				// clearing its kind, so an init_pipeline on another thread could claim the slot in
				// between and have its fresh TAA/composite kind wiped by this late store - a matched
				// shader silently unmatched, DLSS quietly off until the game recreated it. With the
				// handle still set, no init can take this slot until the kind is already clear.
				s_tracked_kind[i].store(static_cast<uint8_t>(shaders::Kind::none), std::memory_order_release);
				uint64_t expected = handle.handle;
				s_tracked_handle[i].compare_exchange_strong(expected, 0);
			}
		}

		// ---- command list state ----------------------------------------------------------------------

		// True only for a genuine D3D11 device. EVERY reinterpret_cast of a ReShade native handle
		// to a D3D11 interface must be behind this.
		//
		// P2-005 crashed the game at launch and this is the construct that got removed. It called
		// `reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native())->GetType()` on every
		// command list ReShade created, for every graphics API. On a D3D10 or D3D12 command list
		// that is a virtual call through a foreign vtable - undefined behaviour, and the kind that
		// crashes rather than misbehaves.
		//
		// The evidence does not actually prove this was the fault (no non-D3D11 device was logged
		// before the crash), so it is removed on the grounds that it is unsound regardless, and the
		// first-fire logging below is what will name the real culprit if it was something else.
		bool is_d3d11(device *dev)
		{
			return dev != nullptr && dev->get_api() == device_api::d3d11;
		}

		bool is_d3d11(command_list *cmd_list)
		{
			return cmd_list != nullptr && is_d3d11(cmd_list->get_device());
		}

		void on_init_command_list(command_list *cmd_list)
		{
			DLSS_TRACE("init_command_list");
			auto *data = cmd_list->create_private_data<CommandListData>();
			if (data == nullptr)
				return;

			data->id = s_next_cmdlist_id.fetch_add(1, std::memory_order_relaxed);

			// No native cast here any more, and none is needed: deferred-ness is recorded at the
			// draw, where the shader-hash match already proves we are on D3D11.
			log::once("h-init-cmdlist", "handler reached: init_command_list (first fire)");
		}

		void on_destroy_command_list(command_list *cmd_list)
		{
			transparency::on_destroy_command_list(cmd_list);   // P4-031
			cmd_list->destroy_private_data<CommandListData>();
		}

		void on_reset_command_list(command_list *cmd_list)
		{
			DLSS_TRACE("reset_command_list");
			transparency::on_reset_command_list(cmd_list);   // P4-031
			auto *data = data_for(cmd_list);
			if (data == nullptr)
				return;

			// Preserve identity across the reset - only the recorded state is cleared.
			const uint32_t id       = data->id;
			const bool     deferred = data->is_deferred;
			const bool     known    = data->context_type_known;
			*data = {};
			data->id                 = id;
			data->is_deferred        = deferred;
			data->context_type_known = known;
		}

		void on_execute_command_list(command_queue *, command_list *cmd_list)
		{
			DLSS_TRACE("execute_command_list");
			log::once("h-execute", "handler reached: execute_command_list (first fire)");

			if (cmd_list == nullptr)
				return;

			auto *data = cmd_list->get_private_data<CommandListData>();
			if (data == nullptr)
				return;

			data->carries_taa       = false;
			data->carries_composite = false;
			data->composite_scene   = nullptr;
		}

		void on_execute_secondary_command_list(command_list *cmd_list, command_list *secondary)
		{
			DLSS_TRACE("execute_secondary_command_list");
			log::once("h-execute-secondary", "handler reached: execute_secondary_command_list (first fire)");

			if (cmd_list == nullptr || secondary == nullptr)
				return;

			// P4-031 (ARCHITECTURE §14): the particle pass's PassParams + its frame's jitter, before the list runs.
			// Ahead of the private-data checks below: lists we never tagged still carry the particle pass.
			{
				void *native_primary = is_d3d11(cmd_list) ? reinterpret_cast<void *>(cmd_list->get_native()) : nullptr;
				transparency::on_execute_secondary(cmd_list, secondary,
					(native_primary != nullptr && capture::is_immediate_context(native_primary))
						? static_cast<ID3D11DeviceContext *>(native_primary) : nullptr);
			}

			auto *primary        = cmd_list->get_private_data<CommandListData>();
			auto *secondary_data = secondary->get_private_data<CommandListData>();
			if (primary == nullptr || secondary_data == nullptr)
				return;

			// Content flags flow from the executed list into the one executing it, so they survive
			// the deferred-context -> finished-command-list -> immediate-context chain.
			const bool taa       = secondary_data->carries_taa;
			const bool composite = secondary_data->carries_composite;
			primary->carries_taa       |= taa;
			primary->carries_composite |= composite;
			if (composite && secondary_data->composite_scene != nullptr)
				primary->composite_scene = secondary_data->composite_scene;

			// Is this the ExecuteCommandList side of the event, or the FinishCommandList side?
			// Pointer identity only - see capture.h's is_immediate_context for the crash that
			// asking the object cost.
			void      *native       = is_d3d11(cmd_list) ? reinterpret_cast<void *>(cmd_list->get_native()) : nullptr;
			const bool on_immediate = native != nullptr && capture::is_immediate_context(native);

			// Number this execute BEFORE anything looks at the queue. An entry marked ready in
			// this event has had its snapshot copies recorded but not submitted - ReShade fires
			// ahead of the native call - so it carries this number and the flush below refuses
			// anything that is not strictly older.
			if (on_immediate)
				capture::note_immediate_execute();

			// Advance any pending evaluate along the same chain.
			capture::on_secondary_execute(cmd_list, secondary);

			// The insertion point, measured in run 6: the TAA-carrying list has already been
			// submitted to the immediate context and the composite has not. This event fires BEFORE
			// ExecuteCommandList, so the composite's own work has not started.
			//
			// Deliberately NOT gated on "the TAA execute happened first this frame": that ordering
			// held in every traced frame but the engine owes us nothing. flush_ready() only runs an
			// evaluate whose capture is marked ready, which is the real precondition.
			// The primary is only sometimes a context. This event ALSO fires after
			// FinishCommandList, where the primary is an ID3D11CommandList - and asking that for
			// GetType() through a reinterpret_cast is what killed P3-008 on its first frame, one
			// line after the composite was recorded. ID3D11CommandList has an 8-entry vtable;
			// ID3D11DeviceContext::GetType is far past its end, so the call jumped through whatever
			// happened to follow it in memory. Pointer identity answers the question without
			// touching the object at all.
			//
			// P4-018 adds the other half of that sentence. Waiting for a composite-carrying list
			// is an assumption about frame topology, not a precondition: it says the pass that
			// consumes our delivery is always downstream of a list we can recognise. When that
			// holds, delivering here is ideal. When it does not - a frame whose final composite
			// takes a path whose shader we have not registered, or one that shares a list with
			// the TAA draw - nothing flushes, and at DLAA nothing else writes that target either,
			// so the frame presents with the previous frame's picture in it.
			//
			// Modes 1 and 2 therefore flush at the next immediate execute whatever it carries.
			// The sequence guard inside flush_ready is what makes that safe; without it, "any
			// execute" would include the one that has not submitted the capture yet.
			if (on_immediate && (composite || config::dlaa_delivery() >= 1))
			{
				capture::flush_ready(static_cast<ID3D11DeviceContext *>(native),
					composite ? primary->composite_scene : nullptr, composite);
			}
		}

		void on_bind_pipeline(command_list *cmd_list, pipeline_stage stages, pipeline handle)
		{
			DLSS_TRACE("bind_pipeline");
			// This runs for every pipeline bind in the frame. It must stay a mask test, a small
			// scan and a store - nothing else. See §10 rule 3.
			if ((stages & pipeline_stage::pixel_shader) == 0)
				return;

			if (auto *data = data_for(cmd_list); data != nullptr)
				data->current_pixel_shader = kind_of(handle.handle);

			// P4-031: after the game's PSSetShader, its per-sample permutation in its place (one table probe when the
			// shader is not a patched particle material).
			if (ID3D11PixelShader *ps = transparency::replacement_for(handle.handle); ps != nullptr && is_d3d11(cmd_list))
				reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native())->PSSetShader(ps, nullptr, 0);
		}

		// ---- the one draw that matters -----------------------------------------------------------------

		const char *format_name(format value)
		{
			switch (value)
			{
			case format::r8g8b8a8_unorm:     return "R8G8B8A8_UNORM";
			case format::r8g8b8a8_typeless:  return "R8G8B8A8_TYPELESS";
			case format::b8g8r8a8_unorm:     return "B8G8R8A8_UNORM";
			case format::r16g16b16a16_float: return "R16G16B16A16_FLOAT";
			case format::r11g11b10_float:    return "R11G11B10_FLOAT";
			case format::r32_float:          return "R32_FLOAT";
			case format::r8_unorm:           return "R8_UNORM";
			case format::r10g10b10a2_unorm:  return "R10G10B10A2_UNORM";
			default:                         return "other";
			}
		}

		
		// Everything the confirmation run needs, pulled once, on the first TAA draw we ever see.
		// Two COM getters and some logging - this runs exactly once per session.
		
		// ---- delivery-target pairing probe ----------------------------------------------------------
		//
		// Run 8 (P3-009) showed DLSS running perfectly - captured/evaluated/delivered 600/600/600,
		// jitter 100% resolved - and an image the user could barely distinguish from vanilla. The
		// machinery working says nothing about whether our result is the one that reaches the
		// screen. We deliver into the texture the TAA draw wrote; that the composite READS that same
		// texture has never been measured, only assumed.
		//
		// So: log the TAA draw's output resource and the composite draw's input resources for the
		// first few frames, and let the pointers answer it. Several frames rather than one, because
		// an engine that ping-pongs its TAA targets would make a single frame's match a coincidence.

		// Run 9 measured the TAA output PING-PONGING between exactly two textures, alternating every
		// frame. Delivery already handles that correctly - the output identity is captured per draw -
		// but the composite's input must be matched against BOTH, or a correct pairing on the odd
		// frames would read as a mismatch on the even ones.
		std::atomic<uint64_t> s_taa_output_a { 0 };
		std::atomic<uint64_t> s_taa_output_b { 0 };
		std::atomic<uint64_t> s_prev_taa_rtv { 0 };

		void note_taa_output(uint64_t res)
		{
			if (res == 0)
				return;
			uint64_t expected = 0;
			if (s_taa_output_a.load(std::memory_order_relaxed) == res ||
				s_taa_output_b.load(std::memory_order_relaxed) == res)
				return;
			if (s_taa_output_a.compare_exchange_strong(expected, res))
				return;
			expected = 0;
			s_taa_output_b.compare_exchange_strong(expected, res);
		}

		const char *taa_output_tag(uint64_t res)
		{
			if (res != 0 && res == s_taa_output_a.load(std::memory_order_relaxed))
				return "   <== THIS IS A TAA OUTPUT (we deliver here)";
			if (res != 0 && res == s_taa_output_b.load(std::memory_order_relaxed))
				return "   <== THIS IS A TAA OUTPUT (we deliver here)";
			return "";
		}

		
		// Run 10's open question, and the most important one in the project right now.
		//
		// The TAA draw reads t86 and writes rtv0, and BOTH are members of the two-texture ping-pong
		// pair. Two readings fit that equally well:
		//
		//   (a) t86 is the HISTORY - the previous frame's TAA result - and the current jittered
		//       colour arrives at some other slot. Then we have been handing DLSS an already-
		//       resolved image as its "current colour", which would produce exactly what run 8
		//       showed: an output barely distinguishable from the game's own TAA.
		//   (b) t86 really is the current colour, and the pair is merely output double-buffering.
		//       Then the colour input is correct and the fault is elsewhere.
		//
		// Formats and dimensions cannot separate these - history and current colour are both
		// display-size R8G8B8A8_UNORM, which is precisely why inheriting §5a's t86="colour" label
		// survived this long unchallenged.
		//
		// What DOES separate them: scan every slot the TAA draw binds. Under (a) there must be
		// another display-size colour-shaped texture bound that is NOT in the ping-pong pair - the real
		// current frame. Under (b) there will be no such candidate, because t86 is it.
		//
		// The same scan runs on both draws, so the two lists are directly comparable.
		
		int watched_slot(uint64_t handle);
		int watched_slot_insert(uint64_t handle, uint32_t byte_width);

		// Resolves the constant buffer this TAA draw will actually read, adds it to the watch set
		// if it is new, and copies ITS shadow - not whichever buffer was written most recently.
		// Runs once per frame, on the one draw that matters.
		// ---- SCENE-CUT DETECTION (dlss-modding B34, methodology §25) -------------------------------
		//
		// DLSS accumulates history across frames and reprojects it with the motion vectors. At a cut
		// - a loading screen ending, an area change - there IS no meaningful previous frame, so the
		// vectors point at content that has nothing to do with what is on screen now. NVIDIA's answer
		// is `InReset`, which `EvaluateParams` has carried since this project was written, with the
		// comment "history discard (resolution change, cut)", and which NOTHING HAS EVER SET.
		//
		// Found 2026-09-03 on the Origins FSR-FG sibling and confirmed present in FOUR projects at
		// once. It is B23's shape exactly: a stub that is safe when empty is a stub nobody notices is
		// empty. The symptom is a one-frame ghost at every transition, which reads as the upscaler
		// being flaky and gets blamed on the preset.
		//
		// ⚠ THIS SETS A PER-EVALUATE FLAG ON AN EXISTING FEATURE. It never creates or destroys one -
		// a distinction that matters wherever the enable/disable path (which IS feature
		// create/destroy) has been the unstable one.
		//
		// The signal is free and lands on the RIGHT FRAME: resolve_jitter already holds this
		// draw's whole TAA constant buffer, so there is no readback, no latency and no new GPU work.
		// A cut detector even one frame late has missed the only frame it was for.
		//
		// f[28..31] is `taa_consts[7]` = MaxViewDepthParams - the TAA's own far-depth threshold
		// inputs. Confirmed for THIS game from its own shader disassembly (the decode header records
		// the offset), not inherited from a sibling. Measured on the Origins FSR-FG project across
		// four sessions: exactly 2 changes per transition, 0 otherwise, no false positives.
		//
		// ⚠ COMPARE THE RAW CONSTANTS, NOT the far threshold derived from them. That threshold read
		// IDENTICALLY on both sides of a loading screen while f29 and f31 both moved - the ratio landed
		// back on the same number - so comparing the derived value would have missed the transition
		// entirely. A function of several variables can be unchanged while every variable in it moves.
		// (methodology §25.2.)
		//
		// f[12..13] is SubPixelJitter and changes every frame by design; it is excluded.
		constexpr size_t k_cut_first = 28;  // taa_consts[7].x
		constexpr size_t k_cut_count = 4;

		// The previous TAA draw's constants. Shared across recording threads - a frame's TAA draw
		// can be recorded on any of them - so the compare-and-replace below runs under a lock. Once
		// a frame, uncontended in practice; it costs nothing and makes the comparison defined.
		std::mutex            s_prev_shadow_mutex;
		float                 s_prev_shadow[k_cb5_floats] = {};
		bool                  s_prev_shadow_valid = false;
		std::atomic<uint32_t> s_scene_cuts { 0 };

		// Per-float tally of "changed materially this frame", reported periodically. This is what
		// makes the detector PORTABLE: the indices above are this game's, and on the next title they
		// will be different (methodology §21). One session of this profile names the right floats
		// instead of an argument doing it - measured on the Origins sibling, two floats of
		// thirty-two were clean, two changed every single frame, and four were motion-correlated.
		std::atomic<uint32_t> s_float_changes[k_cb5_floats] = {};

		bool materially_different(float a, float b)
		{
			const float d = fabsf(a - b);
			const float ma = fabsf(a), mb = fabsf(b);
			const float m = ma > mb ? ma : mb;
			return d > 1e-3f && d > m * 1e-3f;  // an absolute floor AND a relative test
		}

		bool detect_scene_cut(const float *shadow)
		{
			std::lock_guard<std::mutex> lock(s_prev_shadow_mutex);
			if (!s_prev_shadow_valid)
			{
				std::memcpy(s_prev_shadow, shadow, sizeof(s_prev_shadow));
				s_prev_shadow_valid = true;
				return false;  // nothing to compare against; the first frame is not a cut
			}

			bool cut = false;
			for (size_t i = 0; i < k_cb5_floats; ++i)
			{
				if (i == 12 || i == 13)
					continue;
				if (!materially_different(shadow[i], s_prev_shadow[i]))
					continue;

				s_float_changes[i].fetch_add(1, std::memory_order_relaxed);
				if (i >= k_cut_first && i < k_cut_first + k_cut_count)
					cut = true;
			}

			std::memcpy(s_prev_shadow, shadow, sizeof(s_prev_shadow));
			if (cut)
				s_scene_cuts.fetch_add(1, std::memory_order_relaxed);
			return cut;
		}

		// Resolves the jitter this TAA draw will actually be rendered with. Returns true when it
		// came from the bound buffer's own shadow, false when it fell back to the newest validated
		// value from any object (which is one frame's worth of error, not garbage).
		bool resolve_jitter(command_list *cmd_list, float &out_x, float &out_y, bool &out_scene_cut)
		{
			out_scene_cut = false;
			unpack_jitter(s_global_jitter.load(std::memory_order_relaxed), out_x, out_y);

			if (!is_d3d11(cmd_list))
				return false;

			auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
			if (ctx == nullptr)
				return false;

			ID3D11Buffer *cb = nullptr;
			ctx->PSGetConstantBuffers(5, 1, &cb);
			if (cb == nullptr)
			{
				s_jitter_unresolved.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			const uint64_t handle = reinterpret_cast<uint64_t>(cb);
			D3D11_BUFFER_DESC desc = {};
			cb->GetDesc(&desc);
			cb->Release(); // the value is an identity token from here on, never dereferenced

			// Teach the Map hook what a TAA cbuffer looks like. Until this fires, adoption is off
			// and nothing is shadowed - which is why the very first capture always falls back.
			s_cb5_bytewidth.store(desc.ByteWidth, std::memory_order_relaxed);

			const int slot = watched_slot_insert(handle, desc.ByteWidth);

			// Liveness proof: a diagnostic must be able to tell "never written" apart from
			// "written, and the value really is zero".
			if (slot < 0 || s_watched[slot].generation.load(std::memory_order_acquire) == 0)
			{
				s_jitter_unresolved.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			// This draw's own copy, on this thread's stack. It was a file-static shared by every
			// recording thread until P4-028 - nothing else ever read it after this function.
			float shadow[k_cb5_floats];
			std::memcpy(shadow, s_watched[slot].shadow, sizeof(shadow));

			// Same shadow, same frame, no extra cost - see the note above detect_scene_cut.
			out_scene_cut = detect_scene_cut(shadow);

			// §5a: f[12..13] is SubPixelJitter, ALREADY IN PIXELS. Confirmed in run 3 as an 8-phase
			// Halton(2,3) sequence. Do NOT apply a UV->pixel conversion here.
			out_x = shadow[12];
			out_y = shadow[13];
			s_jitter_x.store(out_x, std::memory_order_relaxed);
			s_jitter_y.store(out_y, std::memory_order_relaxed);
			s_jitter_resolved.fetch_add(1, std::memory_order_relaxed);


			return true;
		}

		// P4-031: indirect draws only feed the particle pass's PassParams swap; never skipped.
		bool on_draw_indirect(command_list *cmd_list, indirect_command, resource, uint64_t, uint32_t, uint32_t)
		{
			transparency::on_draw(cmd_list);
			return false;
		}

		bool on_draw_common(command_list *cmd_list, const vignette::DrawArgs &args)
		{
			DLSS_TRACE("draw");
			count_event(s_draw_events);
			// P4-031: the particle pass's PassParams -> our buffer. One thread-local test unless a transparency
			// PassParams was just written on this thread.
			transparency::on_draw(cmd_list);
			// The hot path, in full. Everything else in this file hangs off this one compare.
			auto *data = cmd_list->get_private_data<CommandListData>();
			if (data == nullptr || data->current_pixel_shader == shaders::Kind::none)
				return false;

			// P4-030: the pass that bakes the vignette into the TAA input. Issued by us with the exponent zeroed
			// while DLSS runs; the caller skips the original. Never reaches the code below.
			if (data->current_pixel_shader == shaders::Kind::hdr_lighting)
			{
				if (!is_d3d11(cmd_list))
					return false;
				return vignette::on_draw(reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native()), args);
			}

			// Deferred-ness is measured HERE for EVERY matched draw, not just the TAA one. In run 5
			// it was only measured on the TAA branch, so composite lines printed the struct's
			// default and read as "(immediate)" when nothing had been measured at all - a
			// diagnostic reporting a value it never took.
			if (!data->context_type_known && is_d3d11(cmd_list))
			{
				if (auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native()); ctx != nullptr)
				{
					data->is_deferred        = (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
					data->context_type_known = true;
				}
			}

			if (data->current_pixel_shader == shaders::Kind::taa)
			{
				s_taa_draws_this_frame.fetch_add(1, std::memory_order_relaxed);
				s_taa_draws_total.fetch_add(1, std::memory_order_relaxed);
				data->carries_taa = true;

				float jitter_x = 0.0f, jitter_y = 0.0f;
				bool scene_cut = false;
				const bool jitter_valid = resolve_jitter(cmd_list, jitter_x, jitter_y, scene_cut);

				if (is_d3d11(cmd_list))
				{
					auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
					const bool captured = capture::capture_taa_draw(cmd_list, ctx, jitter_x, jitter_y, jitter_valid, scene_cut);

					// Skip the game's own TAA resolve once we have captured its inputs. DLSS is
					// replacing that pass, so running it too is a whole full-screen temporal
					// resolve per frame whose result we then overwrite.
					//
					// It was deliberately left running through P3-018 because delivery was
					// unproven, and a skipped draw with a failed delivery leaves the previous
					// frame's content in the target. Delivery is now proven on runs 12, 13 and 14
					// - captured == evaluated == delivered at every interval, with the composite
					// confirmed to sample the texture we wrote.
					//
					// The gate is still positive and per-draw: skip ONLY when this specific
					// capture succeeded. Any failure path inside capture_taa_draw returns false
					// and the game renders its own frame, which is the whole fail-toward-vanilla
					// contract. The toggle exists so a bad interaction can be settled inside one
					// run instead of costing a rebuild.
					// UNCONDITIONAL from P4-002. The toggle existed while delivery was unproven;
					// runs 12-18 settled that, and Phase 4 makes the skip load-bearing rather than
					// an optimisation: in upscale mode the passthrough copy writes the jittered
					// colour into the TAA target, and a vanilla TAA draw running as well would
					// overwrite it with an already-resolved, unjittered image - a broken DLSS input,
					// not just wasted work.
					//
					// The gate stays positive and per-draw: skip ONLY when this specific capture
					// returned true. Every failure path inside capture_taa_draw returns false and
					// the game renders its own frame, which is the whole fail-toward-vanilla
					// contract.
					if (captured)
					{
						s_taa_draws_skipped.fetch_add(1, std::memory_order_relaxed);
						return true;
					}
				}
			}
			else
			{
				s_composite_draws_this_frame.fetch_add(1, std::memory_order_relaxed);
				s_composite_draws_total.fetch_add(1, std::memory_order_relaxed);
				data->carries_composite = true;
				// P4-032: the HDR composite decodes its scene from PQ, so DLSS's input is PQ (ARCHITECTURE §15).
				status::scene_pq.store(data->current_pixel_shader == shaders::Kind::composite_hdr,
					std::memory_order_relaxed);
				// Phase 4 recon. The scene this draw samples and the target it writes are both final
				// at draw time, which is the only moment they can be read - by the time the list
				// executes, the bindings live inside it and nothing can be queried.
				//
				// t87 is where this pass takes the scene. Confirmed on our own stack in run 17's
				// probe: the composite's t87 resolved to the same resource our own TAA-output marker
				// had flagged, while its RTV was a separate, larger target.
				if (is_d3d11(cmd_list))
				{
					auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
					if (ctx != nullptr)
					{
						ComPtr<ID3D11ShaderResourceView> srv_scene;
						ComPtr<ID3D11RenderTargetView>   rtv;
						ctx->PSGetShaderResources(87, 1, srv_scene.GetAddressOf());
						ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);

						if (srv_scene && rtv)
						{
							ComPtr<ID3D11Resource> scene_res, rt_res;
							srv_scene->GetResource(&scene_res);
							rtv->GetResource(&rt_res);

							// The pairing key, latched onto the list while it records. It has to be
							// read here: by the time the list executes, this binding lives inside it
							// and nothing can be asked what it is.
							data->composite_scene = scene_res.Get();

							ComPtr<ID3D11Texture2D> rt_tex;
							if (rt_res && SUCCEEDED(rt_res.As(&rt_tex)) && rt_tex && scene_res)
							{
								D3D11_TEXTURE2D_DESC rd = {};
								rt_tex->GetDesc(&rd);

								// THE REDIRECT. Rebind t87 to our display-resolution result right
								// before this draw records, so the composite samples the upscaled
								// frame instead of the low-res scene it was handed.
								//
								// It goes into the deferred list, which executes later - but the
								// SRV's identity is stable across NGX feature recreations by
								// construction (it views our own delivery texture, never NGX's
								// output), and its CONTENT is refreshed on the immediate context at
								// this list's own execute, immediately before it runs.
								//
								// Null means "not upscaling, or nothing delivered yet": leave the
								// game's own binding alone and it shows its own frame. That is the
								// fail-toward-vanilla path and it is the common case for the first
								// frame or two after a resolution change.
								ID3D11ShaderResourceView *upscaled =
									capture::note_composite_draw(scene_res.Get(), rd.Width, rd.Height);
								if (upscaled != nullptr)
								{
									ctx->PSSetShaderResources(87, 1, &upscaled);
									s_composite_redirected.fetch_add(1, std::memory_order_relaxed);
								}
							}
						}
					}
				}
			}

			// Phase 1 changes nothing. Returning false lets the game's own draw proceed.
			return false;
		}

		// One relaxed increment, and only for a draw that already matched a pass. Everything else
		// the game issues falls through the `default:` for the price of a compare.
		void note_route(command_list *cmd_list, std::atomic<uint32_t> &taa_route,
			std::atomic<uint32_t> &comp_route)
		{
			auto *data = cmd_list->get_private_data<CommandListData>();
			if (data == nullptr)
				return;

			switch (data->current_pixel_shader)
			{
			case shaders::Kind::taa:
				taa_route.fetch_add(1, std::memory_order_relaxed);
				break;
			case shaders::Kind::composite_sdr:
			case shaders::Kind::composite_hdr:
				comp_route.fetch_add(1, std::memory_order_relaxed);
				break;
			default:
				break;
			}
		}

		bool on_draw(command_list *cmd_list, uint32_t vertices, uint32_t instances, uint32_t first_vertex,
			uint32_t first_instance)
		{
			note_route(cmd_list, s_taa_via_draw, s_comp_via_draw);
			vignette::DrawArgs args;
			args.indexed        = false;
			args.count          = vertices;
			args.instances      = instances;
			args.start          = first_vertex;
			args.first_instance = first_instance;
			return on_draw_common(cmd_list, args);
		}

		// Still subscribed BY DEFAULT on Origins, unlike every sibling - see the counter block
		// above. `[Debug] SubscribeAllDrawRoutes=0` drops it, and the canary in note_present()
		// makes that safe to try.
		bool on_draw_indexed(command_list *cmd_list, uint32_t indices, uint32_t instances, uint32_t first_index,
			int32_t vertex_offset, uint32_t first_instance)
		{
			note_route(cmd_list, s_taa_via_indexed, s_comp_via_indexed);
			vignette::DrawArgs args;
			args.indexed        = true;
			args.count          = indices;
			args.instances      = instances;
			args.start          = first_index;
			args.base_vertex    = vertex_offset;
			args.first_instance = first_instance;
			return on_draw_common(cmd_list, args);
		}

		// ---- the jitter shadow ------------------------------------------------------------------------

		// Find only. Linear probing, bounded so a pathological table can never spin.
		int watched_slot(uint64_t handle)
		{
			size_t slot = watch_hash(handle);
			for (size_t probe = 0; probe < 16; ++probe, slot = (slot + 1) & k_watch_mask)
			{
				const uint64_t occupant = s_watched[slot].buffer.load(std::memory_order_acquire);
				if (occupant == handle)
					return static_cast<int>(slot);
				if (occupant == 0)
					return -1; // never-used slot ends the probe chain
				// A tombstone does NOT end it: the key we want may have been inserted past this
				// slot back when it was occupied. Stopping here would lose live entries.
			}
			return -1;
		}

		// Find or insert. Only ever called from the TAA draw, where b5 has just told us this
		// buffer genuinely feeds the pass - so the table only ever holds buffers we care about.
		int watched_slot_insert(uint64_t handle, uint32_t byte_width)
		{
			// Claim `slot` for `handle`, expecting it to currently hold `expected`. Returns false if
			// another thread got there first, in which case the caller keeps probing.
			const auto claim = [&](size_t slot, uint64_t expected) -> bool {
				if (!s_watched[slot].buffer.compare_exchange_strong(expected, handle))
					return false;
				s_watched[slot].byte_width = byte_width;
				s_watched[slot].mapped_ptr.store(nullptr, std::memory_order_release);
				s_watched[slot].generation.store(0, std::memory_order_release);
				const uint32_t n = s_watched_count.fetch_add(1, std::memory_order_acq_rel) + 1;
				if (n <= 8 || (n % 32) == 0)
					log::write("jitter: watching CB5 buffer #%u (0x%llX, ByteWidth=%u)",
						n, static_cast<unsigned long long>(handle), byte_width);
				return true;
			};

			size_t slot = watch_hash(handle);
			// The first reclaimable slot seen on the way. It can only be taken once the whole chain
			// has been walked without finding `handle` already present - inserting a duplicate would
			// leave two entries for one buffer and a stale shadow reachable behind the fresh one.
			bool   have_tomb = false;
			size_t tomb_slot = 0;

			for (size_t probe = 0; probe < 16; ++probe, slot = (slot + 1) & k_watch_mask)
			{
				const uint64_t occupant = s_watched[slot].buffer.load(std::memory_order_acquire);

				if (occupant == handle)
					return static_cast<int>(slot);

				if (occupant == k_watch_tombstone && !have_tomb)
				{
					have_tomb = true;
					tomb_slot = slot;
					continue;
				}

				if (occupant == 0)
				{
					// Chain end: `handle` is definitely not in the table. Prefer the tombstone we
					// passed, so freed slots are reused and the chain stays short.
					if (have_tomb && claim(tomb_slot, k_watch_tombstone))
						return static_cast<int>(tomb_slot);
					if (claim(slot, 0))
						return static_cast<int>(slot);
					return -1; // lost both races; the next map on this buffer will retry
				}
			}

			// Walked the whole probe window without an empty slot. A tombstone is still a win.
			if (have_tomb && claim(tomb_slot, k_watch_tombstone))
				return static_cast<int>(tomb_slot);

			log::once("watch-probe-fail", "WARNING: CB5 watch table probe chain full - jitter may be missed");
			return -1;
		}

		// A freed buffer's address can be handed straight back to the next allocation, exactly as
		// with pipeline handles. Without this, a stale shadow would be served for an unrelated
		// buffer - the same class of bug the pipeline table already guards against.
		void on_destroy_resource(device *, resource res)
		{
			DLSS_TRACE("destroy_resource");
			transparency::on_destroy_resource(res.handle);   // P4-031
			log::once("h-destroy-resource", "handler reached: destroy_resource (first fire)");

			// A dead address must not stay "rejected" for whatever is born there next.
			{
				// Load first: this runs for every resource the game destroys, and a failed CAS is
				// still a locked instruction.
				const size_t reject = reject_slot(res.handle);
				uint64_t expected = res.handle;
				if (s_reject_cache[reject].load(std::memory_order_relaxed) == expected)
					s_reject_cache[reject].compare_exchange_strong(expected, 0, std::memory_order_relaxed);
			}

			const int slot = watched_slot(res.handle);
			if (slot < 0)
				return;

			// Order matters: retire the contents BEFORE the key, so the slot is never advertised as
			// reusable while a stale shadow or mapped pointer is still reachable through it.
			s_watched[slot].mapped_ptr.store(nullptr, std::memory_order_release);
			s_watched[slot].generation.store(0, std::memory_order_release);

			// Tombstone rather than zero. Zeroing would truncate any probe chain passing through
			// this slot and orphan the live entries behind it; leaving the key in place (as this
			// did until run 12) leaks the slot forever. The tombstone does neither: lookups probe
			// through it, insertions may take it back.
			uint64_t expected = res.handle;
			if (s_watched[slot].buffer.compare_exchange_strong(expected, k_watch_tombstone))
			{
				s_watched_count.fetch_sub(1, std::memory_order_acq_rel);
				s_watched_reclaimed.fetch_add(1, std::memory_order_relaxed);
			}
		}

		void on_map_buffer_region(device *dev, resource res, uint64_t offset, uint64_t, map_access access, void **data)
		{
			DLSS_TRACE("map_buffer_region");
			count_event(s_map_events);

			if (data == nullptr || *data == nullptr || offset != 0)
				return;
			// P4-031: PassParams-sized maps get a cached shadow (the transparency pass's jitter, at its Unmap).
			transparency::on_map(dev, res.handle, access, data);
			if (access != map_access::write_discard && access != map_access::write_only)
				return;

			int slot = watched_slot(res.handle);

			if (slot < 0)
			{
				// Adoption. Until the first TAA capture has told us the size, do nothing at all -
				// we would otherwise shadow every constant buffer in the game.
				const uint32_t want = s_cb5_bytewidth.load(std::memory_order_relaxed);
				if (want == 0 || dev == nullptr)
					return;

				const size_t reject = reject_slot(res.handle);
				if (s_reject_cache[reject].load(std::memory_order_relaxed) == res.handle)
					return; // already size-checked and rejected

				const resource_desc desc = dev->get_resource_desc(res);
				if (desc.buffer.size != want)
				{
					s_reject_cache[reject].store(res.handle, std::memory_order_relaxed);
					s_map_rejected.fetch_add(1, std::memory_order_relaxed);
					return;
				}

				slot = watched_slot_insert(res.handle, want);
				if (slot < 0)
					return;
			}

			s_watched[slot].mapped_ptr.store(*data, std::memory_order_release);
		}

		void on_unmap_buffer_region(device *, resource res)
		{
			DLSS_TRACE("unmap_buffer_region");
			transparency::on_unmap(res.handle);   // P4-031: before anything can return - a redirected map must complete
			count_event(s_unmap_events);
			const int slot = watched_slot(res.handle);
			if (slot < 0)
				return;

			void *ptr = s_watched[slot].mapped_ptr.exchange(nullptr, std::memory_order_acq_rel);
			if (ptr == nullptr)
				return;

			// Fires BEFORE the driver's Unmap, so the pointer is still live. Each buffer gets its
			// OWN shadow: the engine reuses one cbuffer object for unrelated data, so a single
			// shared shadow captures whichever write happened last rather than the one this
			// frame's TAA draw will read.
			const size_t bytes = s_watched[slot].byte_width != 0
				? (s_watched[slot].byte_width < sizeof(s_watched[slot].shadow)
					? s_watched[slot].byte_width : sizeof(s_watched[slot].shadow))
				: sizeof(s_watched[slot].shadow);

			// Write-combined memory: reads from it are uncached, so copy once, into a local, and
			// validate from there rather than reading the mapped pointer field by field.
			float candidate[k_cb5_floats] = {};
			std::memcpy(candidate, ptr, bytes);

			// The fingerprint is what makes identity safe. Without it, a same-size buffer carrying
			// unrelated data contributes garbage as jitter.
			if (!looks_like_taa_cbuffer(candidate))
				return;

			std::memcpy(s_watched[slot].shadow, candidate, sizeof(candidate));
			s_watched[slot].generation.fetch_add(1, std::memory_order_release);
			s_map_writes.fetch_add(1, std::memory_order_relaxed);

			s_global_jitter.store(pack_jitter(candidate[12], candidate[13]), std::memory_order_relaxed);
			s_global_jitter_valid.store(true, std::memory_order_release);
		}
	}

	namespace
	{
		// ---- the periodic diagnostic block ---------------------------------------------------
		//
		// OFF at the default LogLevel=1, which is what ships. At that level this mod writes
		// lifecycle facts, first-occurrence facts and warnings, and nothing per frame.
		//
		// LogLevel=2 turns it on, and it is the only support instrument the shipping build has.
		// That matters more than it sounds. The failure classes an acceptance run CANNOT reach are
		// the slow ones - a hash table filling over an hour of play, a pending queue that stops
		// draining, jitter quietly falling back to zero, sampler clones accumulating. Every one of
		// them degrades the image with no error anywhere, and without these counters a report of
		// "it started looking wrong after a while" has nothing to read.
		//
		// P4-010 stripped this block for shipping and left LogLevel and LogIntervalFrames in the
		// ini being read, clamped, echoed into the log - and consumed by nothing. This makes both
		// settings real again, for the price of one integer compare per present while they are off.
		void write_periodic_report()
		{
			const capture::Stats   cap = capture::stats_snapshot_and_reset();
			const dlss::EvalTiming ngx = dlss::timing_snapshot_and_reset();
			const samplers::Stats  smp = samplers::stats_snapshot_and_reset();
			const reflex::Stats    rfx = reflex::stats_snapshot_and_reset();

			const uint32_t draws  = drain_volume(s_draw_events);
			const uint32_t maps   = drain_volume(s_map_events);
			const uint32_t unmaps = drain_volume(s_unmap_events);

			const int64_t  ft_total = s_frame_qpc_total.exchange(0, std::memory_order_relaxed);
			const int64_t  ft_worst = s_frame_qpc_worst.exchange(0, std::memory_order_relaxed);
			const uint32_t ft_count = s_frame_qpc_count.exchange(0, std::memory_order_relaxed);

			LARGE_INTEGER freq = {};
			QueryPerformanceFrequency(&freq);
			const double to_ms  = freq.QuadPart != 0 ? 1000.0 / static_cast<double>(freq.QuadPart) : 0.0;
			const double per_fr = ft_count != 0 ? 1.0 / static_cast<double>(ft_count) : 0.0;

			log::write("--- %s", dlss::status_text());
			log::write("  captured=%u evaluated=%u delivered=%u | motion dispatched=%u decoded=%u"
			           " | dropped aged=%u full=%u | pending=%u",
				cap.captured, cap.evaluated, cap.delivered,
				cap.motion_dispatched, cap.motion_decoded,
				cap.dropped_aged, cap.dropped_full, cap.pending_now);

			// Scene cuts, and the churn profile that makes the detector PORTABLE.
			//
			// `cuts` counts frames where the TAA depth constants moved - the signal wired to
			// NGX's InReset. `cb churn` lists every OTHER float in that buffer that changed
			// materially, with its count, so one session names the right floats on the NEXT game
			// instead of an argument doing it. Measured on the Origins FSR-FG sibling: two floats
			// changed every single frame, four were motion-correlated, two never moved, and two
			// were the clean signal.
			{
				const uint32_t cuts = s_scene_cuts.exchange(0, std::memory_order_relaxed);
				char churn[320];
				int  used = 0;
				churn[0] = '\0';
				for (size_t i = 0; i < k_cb5_floats && used < static_cast<int>(sizeof(churn)) - 16; ++i)
				{
					const uint32_t c = s_float_changes[i].exchange(0, std::memory_order_relaxed);
					if (c == 0)
						continue;
					used += snprintf(churn + used, sizeof(churn) - used, " f%zu=%u", i, c);
				}
				log::write("  SCENE CUTS %u | cb churn:%s", cuts, churn[0] != '\0' ? churn : " none");
			}
			log::write("  TAA skipped=%u | composite known=%u unknown=%u larger=%u redirected=%u"
			           " | upscale delivered=%u",
				s_taa_draws_skipped.exchange(0, std::memory_order_relaxed),
				cap.comp_scene_known, cap.comp_scene_unknown, cap.comp_rt_larger,
				s_composite_redirected.exchange(0, std::memory_order_relaxed),
				cap.upscale_delivered);
			// ---- the cutscene-flicker audit (P4-018) ----------------------------------------
			//
			// Read `blind` first and read it as frames, not events: it is the count of frames that
			// presented without a DLSS result being delivered while DLSS was running. At DLAA those
			// frames showed the previous frame's picture, because the game's own TAA resolve was
			// skipped and nothing else writes that target. Everything after it says WHY.
			//
			//   no-flush        the frame had no immediate execute we were willing to deliver at
			//   nothing-ready   we were, and no capture had been submitted yet
			//   same-execute    the only ready capture became ready in this very execute, so its
			//                   snapshot copies were recorded but not submitted (would evaluate
			//                   three-frame-old ring contents)
			//   pair match/miss whether the entry the SHIPPED rule picks is aimed at the texture
			//                   the composite actually samples. Misses are the FIFO delivering
			//                   into the wrong half of the game's rotating pair; they are counted
			//                   in every mode, because what they judge is mode 0.
			//   TAA/flush max   per-frame maxima. A mean of 1.00 hides "half the frames have two".
			log::write("  blind frames=%u episodes=%u longest=%u | no-flush=%u | flush calls=%u"
			           " nothing-ready=%u same-execute=%u",
				cap.blind_frames, cap.blind_episodes, cap.blind_longest, cap.frames_no_flush,
				cap.flush_calls, cap.flush_nothing_ready, cap.flush_same_execute);
			log::write("  pair match=%u MISS=%u unknown=%u | superseded=%u"
			           " | per frame max: TAA=%u flush=%u | DlaaDelivery=%d",
				cap.pair_match, cap.pair_mismatch, cap.pair_unknown, cap.dropped_superseded,
				cap.taa_per_frame_max, cap.flush_per_frame_max, config::dlaa_delivery());
			// The mechanism line. `stale other` IS the flicker, counted at the moment it is
			// decided; it can only be non-zero while the composite still reads the game's
			// rotating pair, so at the default (2) both stay 0 because there is no pair left in
			// the path. Zero here means "not applicable", never "measured and found none" -
			// DlaaDelivery on the line above says which.
			log::write("  no-delivery frames: composite re-read our half=%u | read the OTHER half=%u",
				cap.stale_same, cap.stale_other);
			// The saturation canary. `objects` climbing with `reclaimed` flat is the tombstone
			// broken, and it presents as jitter silently degrading - never as an error.
			log::write("  jitter own=%u fallback=%u unresolved=%u | CB5 objects=%u/%u reclaimed=%u"
			           " | map writes=%u rejected=%u",
				s_jitter_resolved.exchange(0, std::memory_order_relaxed),
				cap.jitter_fallback,
				s_jitter_unresolved.exchange(0, std::memory_order_relaxed),
				s_watched_count.load(std::memory_order_relaxed),
				static_cast<uint32_t>(k_watch_slots),
				s_watched_reclaimed.load(std::memory_order_relaxed),
				s_map_writes.exchange(0, std::memory_order_relaxed),
				s_map_rejected.exchange(0, std::memory_order_relaxed));
			log::write("  events/frame: draws=%.0f maps=%.0f unmaps=%.0f | samplers bias=%+.3f"
			           " substituted=%.0f/frame known=%u clones=%u retired=%u failures=%u devices=%u",
				static_cast<double>(draws) * per_fr,
				static_cast<double>(maps) * per_fr,
				static_cast<double>(unmaps) * per_fr,
				static_cast<double>(smp.bias),
				static_cast<double>(smp.substituted) * per_fr,
				smp.known, smp.clones, smp.retired, smp.clone_failures, smp.devices_seen);
			log::write("  frame time: mean %.2f ms worst %.2f ms over %u frames"
			           " | ngx eval: mean %.2f ms worst %.2f ms over %u calls"
			           " | its GPU time: mean %.2f ms worst %.2f ms over %u timed | indicator %s (0x%X)",
				ft_count != 0 ? static_cast<double>(ft_total) * to_ms * per_fr : 0.0,
				static_cast<double>(ft_worst) * to_ms, ft_count,
				ngx.mean_ms, ngx.worst_ms, ngx.calls,
				ngx.gpu_mean_ms, ngx.gpu_worst_ms, ngx.gpu_timed,
				dlss::indicator_state() == dlss::Indicator::on ? "ON" : "off", dlss::indicator_value());
			// ---- Reflex (P4-016) --------------------------------------------------------------
			//
			// Three lines, and each one exists to kill a specific explanation of the frame-rate
			// loss. Printed whether Reflex is on or off, because the Off state is the baseline and
			// P4-008 already shipped a measurement that could not produce one.
			//
			//  1. `calls/frame` must read 1.00 exactly. Anything above it is the documented
			//     "Sleep called more than once per frame" degradation and nothing below matters.
			//  2. `sleep` is wall-clock time blocked inside NvAPI_D3D_Sleep. `during it` is how
			//     much of the game's own per-frame work arrived while we were blocked - near zero
			//     against thousands of events per frame means the game's threads were held, which
			//     is what a sleep inside ReShade's D3D11 lock does and a sleep after Present cannot.
			//  3. `present window` is our handler's exit to finish_present: ReShade's effects plus
			//     the real Present. A DRIVER-placed Reflex wait lands there, so placement 0 is
			//     measured rather than assumed.
			log::write("  reflex %s placement=%d | sleep calls %.2f/frame mean %.2f ms worst %.2f ms"
			           " | events during it %.0f/frame",
				rfx.active ? "ON" : "off", rfx.placement,
				static_cast<double>(rfx.sleep_calls) * per_fr,
				rfx.sleep_mean_ms, rfx.sleep_worst_ms,
				static_cast<double>(rfx.events_during_sleep) * per_fr);
			log::write("  present window: mean %.2f ms worst %.2f ms over %u presents",
				rfx.present_mean_ms, rfx.present_worst_ms, rfx.present_calls);
			// The driver's own ring, roughly the last 64 frames - so it lags a live placement
			// change by about a second, unlike everything above it, which resets each interval.
			//
			// It states its own result when it has none. Run 25 printed this line zero times in a
			// whole session because it was guarded on `frames != 0`, which left "the driver gave us
			// nothing" and "the report never ran" indistinguishable - the exact defect this project
			// has now recorded four times.
			if (rfx.frames != 0)
				log::write("  reflex latency %u us = sim %u + submit %u + present %u"
				           " | driver %u | os queue %u | gpu %u us, over %u driver reports",
					rfx.total_latency_us, rfx.sim_us, rfx.render_submit_us, rfx.present_us,
					rfx.driver_us, rfx.os_queue_us, rfx.gpu_render_us, rfx.frames);
			else
				log::write("  reflex latency: unavailable - %s", reflex::latency_note(rfx.latency));

			// ---- THE LINE THAT SETTLES ORIGINS' LAST OPEN ROUTE QUESTION ----------------------
			//
			// Read it with SubscribeAllDrawRoutes=1, which is this project's default: that is the
			// only configuration in which both columns are being watched, so it is the only one
			// whose zeroes mean anything. `composite via indexed=0` across a session is what
			// licenses dropping the subscription; a non-zero there closes the question the other
			// way and the default stays where it is.
			{
				const uint32_t td = s_taa_via_draw.exchange(0, std::memory_order_relaxed);
				const uint32_t ti = s_taa_via_indexed.exchange(0, std::memory_order_relaxed);
				const uint32_t cd = s_comp_via_draw.exchange(0, std::memory_order_relaxed);
				const uint32_t ci = s_comp_via_indexed.exchange(0, std::memory_order_relaxed);

				if (s_all_draw_routes_subscribed.load(std::memory_order_relaxed))
					log::write("  TAA via draw=%u indexed=%u | composite via draw=%u indexed=%u"
					           "   <-- `composite via indexed` is the open question on this game",
						td, ti, cd, ci);
				else
					log::write("  TAA via draw=%u | composite via draw=%u | `draw_indexed` NOT"
					           " SUBSCRIBED - that route is not being watched, which is not the"
					           " same as measuring zero on it", td, cd);
			}
		}
	}

	void note_present()
	{
		capture::on_present();
		samplers::on_present();

		// Frame pacing, accumulated on the present thread. Pure instrumentation - it changes
		// nothing and it is what makes any performance claim in this project a measurement rather
		// than an opinion. Deliberately reported as a mean AND a slowest: a skipped GPU pass moves
		// the mean by a fraction of a millisecond, while a stall shows up only in the tail.
		//
		// Caveat to keep in mind before reading anything into it: this is wall-clock frame time on
		// the present thread. ACO is frequently CPU-bound in cities, and a GPU pass removed from a
		// CPU-bound frame costs exactly zero frame time. A null here is not evidence the pass was
		// free, only that it was not the limit.
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			if (s_last_present_qpc != 0)
			{
				const int64_t delta = now.QuadPart - s_last_present_qpc;
				if (delta > 0)
				{
					s_frame_qpc_total.fetch_add(delta, std::memory_order_relaxed);
					s_frame_qpc_count.fetch_add(1, std::memory_order_relaxed);
					int64_t worst = s_frame_qpc_worst.load(std::memory_order_relaxed);
					while (delta > worst &&
						!s_frame_qpc_worst.compare_exchange_weak(worst, delta, std::memory_order_relaxed))
						; // another thread raised it first; re-read and retry
				}
			}
			s_last_present_qpc = now.QuadPart;
		}

		const uint32_t n = s_topology_frames.fetch_add(1, std::memory_order_relaxed);

		// Take the unhandled-exception filter back from whoever loaded after us. Early presents
		// cover the startup window where P3-008 died; the slow cadence covers the rest.
		if (n < 8 || (n % 600) == 0)
			crashguard::rearm();

		// ---- THE ROUTE CANARY -----------------------------------------------------------------
		//
		// Inert at this project's default, where every route is subscribed. It exists so that
		// `SubscribeAllDrawRoutes=0` is a safe thing to TRY - including for someone who set it,
		// forgot, and came back a month later with "DLSS stopped working".
		//
		// The shader having been SEEN proves the hash is still right and the game's shaders are
		// being created and hashed; no draw having ARRIVED after 1 800 frames then leaves the
		// route as the only remaining explanation. Always-on, never gated on the log level, and
		// latched by hand because log::warn does not de-duplicate - without the latch it would
		// repeat every 600 frames for the rest of the session.
		if (n >= 1800 && (n % 600) == 0 &&
			config::enabled.load() &&
			!s_all_draw_routes_subscribed.load(std::memory_order_relaxed) &&
			!s_route_warning_said.load(std::memory_order_relaxed))
		{
			const bool taa_missing =
				s_taa_shader_seen.load(std::memory_order_relaxed) &&
				s_taa_draws_total.load(std::memory_order_relaxed) == 0;
			const bool comp_missing =
				s_composite_shader_seen.load(std::memory_order_relaxed) &&
				s_composite_draws_total.load(std::memory_order_relaxed) == 0;

			if ((taa_missing || comp_missing) &&
				!s_route_warning_said.exchange(true, std::memory_order_relaxed))
				log::warn("the %s shader was matched at pipeline creation but NOT ONE of its draws"
				          " has reached us in %u frames. You have [Debug]"
				          " SubscribeAllDrawRoutes=0 set, so `draw_indexed` is not being watched;"
				          " if that pass is an indexed draw it is now invisible and DLSS is doing"
				          " nothing. Set it back to 1 in ACOrigins-DLSS.ini and restart.",
					taa_missing ? "TAA" : "composite", n);
		}

		if (config::log_level() >= 2)
		{
			const int interval = config::log_interval_frames();
			if (interval > 0 && n != 0 && (n % static_cast<uint32_t>(interval)) == 0)
			{
				write_periodic_report();
				transparency::log_stats(n);
			}
		}
	}


	void register_events()
	{
		reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
		reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
		reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
		reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::register_event<reshade::addon_event::draw>(on_draw);
		// `draw_indexed` is registered from register_optional_draw_routes() instead, because the
		// ini decides it and the ini is not readable here. It is still ON by default on Origins -
		// see that function and interception.h for why this project is the exception.
		reshade::register_event<reshade::addon_event::map_buffer_region>(on_map_buffer_region);
		reshade::register_event<reshade::addon_event::unmap_buffer_region>(on_unmap_buffer_region);
		reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
		reshade::register_event<reshade::addon_event::close_command_list>(transparency::on_close_command_list);   // P4-031
		// P4-031: the particle draws are mostly indirect; the handler is one thread-local test.
		reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
		reshade::register_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
		reshade::register_event<reshade::addon_event::execute_secondary_command_list>(on_execute_secondary_command_list);

		// `bind_render_targets_and_depth_stencil` is deliberately NOT registered - a design
		// commitment, not an omission. See docs/ARCHITECTURE.md §10 rule 2.
		//
		// ⚠ `push_descriptors` USED to be on that list and no longer is: samplers.cpp registers it
		// from P4-004, for the texture mip LOD bias. That is not a free subscription. ReShade gates
		// EVERY descriptor-bind translation on one global `has_addon_event<push_descriptors>()`
		// check (d3d11_device_context.cpp), so subscribing anywhere in the process makes ReShade
		// build and dispatch an event for every sampler, SRV, constant-buffer and UAV bind on every
		// shader stage - and our handler then discards all but the pixel-stage sampler ones.
		//
		// The performance ladder that measured this mod free outside the NGX call (run 17, P3-021)
		// was run BEFORE that subscription existed, so it does not cover the shipping build. This is
		// unpriced, not proven cheap. LogLevel=2's `events/frame` line is the instrument.
	}

	// ⚠ Registered LATE, from the first init_device: register_events() runs inside DllMain under
	// the loader lock, before the ini has been read.
	//
	// Defaults to registering, which is Origins' historical behaviour. The siblings default the
	// other way; the asymmetry is evidence, not oversight - interception.h has it.
	void register_optional_draw_routes()
	{
		if (!config::subscribe_all_draw_routes())
		{
			log::warn("interception: SubscribeAllDrawRoutes=0 - `draw_indexed` is NOT subscribed."
			          " This is not the default on Origins: the UI-composite that Phase 4 redirects"
			          " has never been measured on that route. If upscaling stops working below"
			          " 100%% Resolution Modifier, this is the first thing to put back.");
			return;
		}

		reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
		s_all_draw_routes_subscribed.store(true, std::memory_order_relaxed);
	}

	void unregister_events()
	{
		reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
		reshade::unregister_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
		reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);
		reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_command_list);
		reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
		reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
		reshade::unregister_event<reshade::addon_event::draw>(on_draw);
		reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
		reshade::unregister_event<reshade::addon_event::map_buffer_region>(on_map_buffer_region);
		reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(on_unmap_buffer_region);
		reshade::unregister_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
		reshade::unregister_event<reshade::addon_event::close_command_list>(transparency::on_close_command_list);
		reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
		reshade::unregister_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
		reshade::unregister_event<reshade::addon_event::execute_secondary_command_list>(on_execute_secondary_command_list);
	}
}
