#pragma once

#include <atomic>

// Plain .ini next to the game exe, plus the live settings the overlay writes. See
// docs/ARCHITECTURE.md §7.
//
// Two rules that matter:
//  - NOTHING here may do file I/O on the present thread at frame rate. load() runs once off the
//    loader lock; save() runs only when the user lets go of a control. File I/O on the wrong
//    thread has deadlocked a game in this family of mod.
//  - The live values are atomics because the overlay writes them from the present thread while
//    the render thread reads them. A torn read of the sharpness float is a real bug, not a
//    theoretical one.
namespace dlssdx11::config
{
	// ---- live settings: written by the overlay, read by the renderer -----------------------

	extern std::atomic<bool>  enabled;    // master on/off
	extern std::atomic<int>   preset;     // NGX render-preset value, see presets() below
	extern std::atomic<float> sharpness;  // 0..1. 0 = sharpening pass skipped entirely.

	// Texture mip LOD bias.
	//   `mip_bias_auto` true  - the value is computed from the render/display ratio by NVIDIA's
	//                           formula every frame, and `mip_bias` is ignored.
	//   `mip_bias_auto` false - `mip_bias` is used verbatim, in mip levels, and stays put when the
	//                           Resolution Modifier moves.
	//
	// Auto is the default and should stay it: the correct value is a function of the ratio, so a
	// fixed number is wrong at every scale but one.
	extern std::atomic<bool>  mip_bias_auto;
	extern std::atomic<float> mip_bias;

	// NVIDIA Reflex. 0 = off, 1 = on, 2 = on + boost (max GPU clocks even when mostly idle).
	// Off by default: run 17 measured this game CPU-bound where it matters, which is where Reflex
	// has least to give, so it ships as something to measure rather than something assumed.
	int  reflex_mode();
	void set_reflex_mode(int mode);

	// WHERE the once-per-frame NvAPI_D3D_Sleep goes. 0 = nowhere, and the driver does the waiting
	// inside Present itself; 1 = before Present, inside ReShade's D3D11 lock; 2 = after Present,
	// holding nothing. See reflex.h - this exists because Reflex was costing 27-29% of the frame
	// rate against NVIDIA's own 4% budget, and the placement is the suspect.
	int  reflex_sleep_placement();
	void set_reflex_sleep_placement(int placement);

	// HOW the DLAA (100% Resolution Modifier) result reaches the screen. Upscaling has its own
	// shape and is not affected by this key at all.
	//
	// It exists because of one reported defect: at DLAA only, real-time cutscenes flickered from
	// time to time, and below 100% they never did. Run 26 settled it, and the cause was none of
	// the three suspects the modes were built to separate.
	//
	// THE CAUSE. The game runs no TAA pass at all on 15-25% of cutscene frames - `nothing-ready`
	// matched (interval - captured) exactly, in every interval of the run. There is therefore
	// nothing to deliver on those frames and never was; no amount of better flushing or better
	// pairing can invent one. What reaches the screen is decided instead by which half of the
	// game's rotating output pair the composite samples, and only one of the two holds our last
	// result. Read the other and the player sees a two-frame-old picture: the flicker.
	//
	// THE FIX is therefore not to deliver harder but to take that rotating pair out of the
	// delivery path, which is exactly what the upscaling path has always done and exactly why
	// upscaling never flickered.
	//
	//   0 - as shipped in 1.0.x. Deliver by copying the DLSS result into the game's own TAA
	//       target, and do it only when a command list carrying the UI-composite draw executes.
	//       KNOWN DEFECT: flickers in cutscenes. Kept only as an escape hatch.
	//   1 - the same delivery, flushed at the next immediate-context ExecuteCommandList whatever
	//       it carries, never on the one that made the capture submittable, and paired to the
	//       composite's own scene texture. MEASURED WORSE THAN 0. Kept for the record; the
	//       measurement is the point - it is what rules out flush timing and pairing as causes.
	//   2 - the upscale path's shape: write this frame's colour into the TAA target at the draw,
	//       read the finished frame back out of it at evaluate time, and redirect the composite
	//       to our own single texture. No rotation, so nothing to land in the wrong half.
	//       MEASURED CLEAN. The default since P4-019.
	//
	// ⚠ INI-ONLY SINCE 2026-09-04. The overlay dropdown is gone (overlay.cpp): 2 is correct, has
	// been the default since P4-019, and gameplay is signed off, so the control offered a choice
	// between "correct" and "the pre-fix bug". A control a player cannot act on does not ship.
	//
	// The key stays in `[DLSS]` and is still read at load and written by save(), so 0 remains
	// reachable as an escape hatch. `set_dlaa_delivery` now has no caller in the overlay; it is
	// kept because load() uses it for its clamping, and because the escape hatch is the point.
	int  dlaa_delivery();
	void set_dlaa_delivery(int mode);

	// ---- the preset table ------------------------------------------------------------------
	//
	// One table, shared by the overlay and (from Phase 3) the NGX code, so the label the user
	// picked and the value NGX receives can never drift apart. `ngx_value` is written to the ini
	// verbatim, so reordering this table does not silently change anyone's setting.
	//
	// Values and their comments come from the DLSS SDK's own nvsdk_ngx_defs.h, not from folklore.
	struct Preset
	{
		int         ngx_value;
		const char *label;
	};

	const Preset *presets();
	int           preset_count();
	int           preset_index_of(int ngx_value); // -1 if unknown
	const char   *preset_label_of(int ngx_value);

	// ---- diagnostics: ini-only, not exposed in the overlay ----------------------------------

	int log_level();

	// `[Debug] SubscribeAllDrawRoutes`. Means the same thing in every project in this family -
	// "subscribe every draw route" - but this is the ONE that still defaults to 1, because
	// Origins is the one game whose composite draw route has never been measured. See
	// interception.h.
	bool subscribe_all_draw_routes();
	int log_interval_frames();

	// Phase 3 wires DLSS's inputs one per test run, each behind its own ini key, so a suspect
	// input can be taken back out without a rebuild. 1 = decode the game's packed motion vectors;
	// 0 = feed DLSS zeroes, which is what every build up to P3-013 did.
	bool use_motion_vectors();

	// `[Debug] DlssResetOnCut`, default 1. Discards DLSS's history on the frame a scene change is
	// detected (loading screen ending, area change) by setting NGX's InReset. Before 2026-09-03
	// nothing ever set that flag, so DLSS accumulated straight across every transition - see
	// docs/ARCHITECTURE.md and dlss-modding B34. 0 restores the old behaviour, which was never a
	// decision anyone made, only an assignment nobody wrote.
	bool dlss_reset_on_cut();

	// `[Debug] FaultInject`, default 0. Makes NGX "fail" once, on purpose, so the recovery path
	// (dlss.h, the failure latch) can be watched in a real session instead of trusted:
	//   1 - the first evaluate after ~10 s of DLSS reports failure
	//   2 - the first feature CREATION after ~10 s of DLSS fails; change the preset to trigger one
	// Either way the picture must fall back to the game's own TAA - never freeze - and come back
	// when the preset is changed or Enabled is ticked again. Not in the shipped ini.
	int fault_inject();

	// `[Debug] PqLinear`, default 1 (P4-032, docs/ARCHITECTURE.md §15). The HDR scene holds PQ code values: DLSS
	// gets it decoded to linear light (IsHDR + AutoExposure) and its result is re-encoded, RCAS sharpens the PQ
	// result as the [0,1] signal it is, and the vignette's re-application also runs on the FP16 HDR target.
	// 0 = exactly P4-031: the PQ values handed to DLSS as if linear, RCAS's scRGB round trip, the vignette
	// left inside DLSS's input in HDR. Read at startup; not in the shipped ini.
	bool pq_linear();

	// ---- lifecycle ---------------------------------------------------------------------------

	// Reads the ini. Call from a render-thread callback, never from DllMain. Missing file or
	// missing keys are not an error: the defaults apply and the log says so.
	void load();

	// Writes the live values back to the ini. Call ONLY on discrete user interaction (a control
	// released), never per frame.
	void save();

	// Writes every effective value to the log, so the log records what the build actually ran
	// with rather than what the ini on disk says today.
	void log_effective_values();
}
