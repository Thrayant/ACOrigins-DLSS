#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11ShaderResourceView;

namespace reshade::api { struct command_list; }

// Phase 3: capture the TAA draw's inputs on the deferred context that records it, then run the NGX
// evaluate later on the immediate context, at the one moment where the TAA work has been submitted
// and the pass that consumes its output has not.
//
// The shape is forced by two measured facts (docs/ROADMAP.md "Current state"):
//   1. the TAA draw is RECORDED on a deferred context, and
//   2. its command list and the composite's are SEPARATE ExecuteCommandList calls, TAA first.
//
// NGX's D3D11 evaluate cannot be recorded into a deferred list, so the evaluate is displaced in
// time from the capture. That is precisely the case where §10 rule 4 requires private snapshots -
// the game reuses its render targets, and reading them live at evaluate time yields whatever the
// next frame happened to put there (B1/B19).
namespace dlssdx11::capture
{
	void on_init_device(ID3D11Device *device);
	void on_destroy_device();

	// Called from the TAA draw handler while recording on a deferred context. Records the input
	// copies onto that same context and queues a pending evaluate. Returns true if the capture
	// succeeded - the caller may then skip the game's own draw, though Phase 3 deliberately does
	// not (see capture.cpp).
	bool capture_taa_draw(reshade::api::command_list *cmd_list, ID3D11DeviceContext *deferred,
		float jitter_x, float jitter_y, bool jitter_valid, bool scene_cut);

	// Identity chain. `execute_secondary_command_list` fires after FinishCommandList (content moves
	// from the recording context into a new command list) and before ExecuteCommandList (that list
	// runs on the immediate context). Which one it is, is decided by whether the primary IS the
	// immediate context.
	void on_secondary_execute(reshade::api::command_list *primary, reshade::api::command_list *secondary);

	// Is this native handle the device's immediate context?
	//
	// A PLAIN POINTER COMPARE against the cached immediate context, and it must stay that way. The
	// obvious-looking alternative - reinterpret_cast the handle to ID3D11DeviceContext and ask
	// GetType() - crashed build P3-008 on its first frame. `execute_secondary_command_list` also
	// fires after FinishCommandList, where the primary is an ID3D11CommandList, whose vtable has 8
	// entries; ID3D11DeviceContext::GetType sits far past that, so the call jumped through whatever
	// followed the vtable in memory. Never cast a command_list handle to a context to find out what
	// it is - ask this instead.
	bool is_immediate_context(void *native);

	// Called on the immediate context at an ExecuteCommandList, before the native call. Runs one
	// ready evaluate and delivers its result.
	//
	// `composite_scene` is the texture the composite draw in THIS list samples at t87, or null when
	// this list carries no composite. At DLAA that texture IS the TAA output a pending entry wrote,
	// so it is the pairing key - it says which of the game's rotating targets the pass about to run
	// is going to read, which is the one question a FIFO cannot answer.
	//
	// `at_composite` says this list is the one the shipped build would have delivered at. Modes 1
	// and 2 also flush at plain executes, and without this flag every counter below would mean
	// something different in each mode - "nothing was ready" is a fault at a composite and the
	// normal case at an arbitrary execute. The audit is only taken where the two can be compared.
	//
	// Which list triggers this, and which entry it picks, depend on config::dlaa_delivery().
	void flush_ready(ID3D11DeviceContext *immediate, ID3D11Resource *composite_scene, bool at_composite);

	// One immediate-context ExecuteCommandList has begun. Returns its sequence number.
	//
	// The sequence exists to enforce the one ordering rule this design rests on: ReShade fires its
	// execute event BEFORE the native call, so a capture marked ready at execute N has still not
	// been submitted during execute N. It becomes real at N+1. Without this, a single command list
	// that carries both the TAA draw and the composite would mark an entry ready and evaluate it in
	// the same event, over ring-slot contents from three frames ago.
	uint64_t note_immediate_execute();

	// ---- Phase 4 recon: the upscale consumer -------------------------------------------------
	//
	// Called once per composite draw, while it records, with the scene texture it samples at t87 and
	// the dimensions of the target it draws into. Pure identification: it counts and logs, and
	// changes nothing.
	//
	// This exists before the redirect that will depend on it because the redirect's whole pairing
	// key is "the composite samples a TAA output we know". The reference implementation shipped that
	// key, then had to add a counter for the misses - the pending queue erases its entries, so a
	// composite recorded at the wrong moment relative to its frame's capture missed the match about
	// once a second in gameplay and constantly on loading screens, showing a raw low-res frame each
	// time. Proving the key resolves on THIS stack, at a known rate, is worth the run it costs.
	// Returns the SRV the composite draw should be rebound to at t87, or null to leave its own
	// binding alone. Non-null only in upscale mode, once the consumer is confirmed.
	ID3D11ShaderResourceView *note_composite_draw(ID3D11Resource *scene, uint32_t rt_width, uint32_t rt_height);

	// True once a display-res consumer of a low-res scene has actually been observed. Until then
	// captures stay in DLAA-at-render-res mode, so a wrong guess degrades to Phase 3's behaviour
	// instead of to a broken image.
	bool upscale_engaged();

	// Ages out entries that never became flushable, so a stall cannot leak them.
	void on_present();

	// Counters for the periodic log line.
	struct Stats
	{
		uint32_t captured;
		uint32_t evaluated;
		uint32_t delivered;
		uint32_t dropped_aged;
		uint32_t dropped_full;
		uint32_t jitter_fallback;
		uint32_t motion_dispatched; // decode dispatches RECORDED, at the TAA draw
		uint32_t motion_decoded;    // evaluates that got REAL motion; the rest fell back to zeroes
		uint32_t pending_now;

		// Phase 4 recon. `comp_scene_known` is the pairing key resolving; `comp_scene_unknown` is
		// the miss that would show a raw low-res frame once the redirect exists. `comp_rt_larger`
		// counts composites drawing into a target bigger than the scene they sample - the positive
		// identification of a display-res consumer of a low-res frame, i.e. upscaling is happening.
		uint32_t comp_scene_known;
		uint32_t comp_scene_unknown;
		uint32_t comp_rt_larger;
		uint32_t upscale_delivered;   // display-res results copied into the delivery texture

		// ---- P4-018: the cutscene-flicker audit ---------------------------------------------
		//
		// The symptom is "a frame that is not the frame it should be", and every counter above
		// reports totals over an interval, which is exactly the shape that cannot see it: 600
		// captures and 600 deliveries in an interval says nothing about whether they were paired
		// frame for frame. These are per-FRAME facts, accumulated at Present.
		//
		// `blind_frames` is the one that matters. A frame in which we captured the TAA draw,
		// skipped the game's own resolve, and then presented WITHOUT having delivered a DLSS
		// result is a frame showing whatever was left in the TAA target - the previous DLSS
		// frame. That is a stale frame, and a run of them among good ones is what flicker is.
		uint32_t blind_frames;        // captured + skipped the game's draw, but nothing delivered
		uint32_t blind_episodes;      // separate runs of them; 1 long stall reads differently to 200 blinks
		uint32_t blind_longest;       // longest run, in frames
		uint32_t frames_no_flush;     // frames in which flush_ready was never called at all
		uint32_t flush_calls;         // times it was called
		uint32_t flush_nothing_ready; // ...and found no submitted capture to evaluate
		uint32_t flush_same_execute;  // ...and the only ready entry became ready in THIS execute
		uint32_t pair_match;          // DLAA: the flushed entry's target IS what the composite samples
		uint32_t pair_mismatch;       // ...and this is the FIFO delivering into the wrong ping-pong half
		uint32_t pair_unknown;        // no composite scene to compare against
		uint32_t taa_per_frame_max;   // >1 would mean the frame has two TAA resolves, not one
		uint32_t flush_per_frame_max;
		uint32_t dropped_superseded;  // a newer capture for the same target made this one unshowable

		// ---- P4-019: what the composite reads when there is nothing to deliver ----------------
		//
		// Run 26 settled the cause and it was none of the three suspects. The game runs NO TAA
		// pass on 15-25% of cutscene frames - `nothing-ready` matched (interval - captured)
		// exactly, every interval - so on those frames there is nothing to deliver and never was.
		// What reaches the screen is then decided entirely by which half of the game's rotating
		// pair the composite happens to sample.
		//
		// `stale_same` is benign: it re-reads the half we last wrote, showing last frame's
		// picture, which is exactly what the game intends by skipping its own resolve.
		// `stale_other` is the flicker: it reads the half we did not write, two frames old.
		uint32_t stale_same;
		uint32_t stale_other;
	};
	Stats stats_snapshot_and_reset();
}
