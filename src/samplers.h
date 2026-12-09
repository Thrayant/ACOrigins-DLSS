#pragma once

#include <cstdint>

namespace reshade::api { struct device; struct command_list; }

// Texture mip LOD bias — bug B9.
//
// At a reduced render resolution the game's samplers pick mips for the SMALL image, so DLSS
// reconstructs already-blurry textures: geometry edges come out crisp while surface detail
// (armour, terrain, cloth) stays soft. Sharpening cannot recover it — the detail was never
// sampled. A negative bias makes those samplers read higher-detail mips instead.
//
// **The formula is NVIDIA's, from the DLSS Programming Guide §3.5:**
//
//     DlssMipLevelBias = NativeBias + log2(RenderX / DisplayX) - 1.0 + epsilon
//
// `NativeBias` is the sampler's OWN existing bias, which is why this is applied as an offset to
// each sampler rather than as an absolute value. Overwriting would silently change any material
// the game deliberately biased.
//
// Note NVIDIA's value is -1.0 even at 100% render scale: DLAA still benefits from detail its
// jitter can resolve. The reference implementation on this game deliberately used 0.0 there
// instead; we follow NVIDIA at the user's explicit direction (2026-08-07).
//
// **Why bind-time substitution and not just create_sampler.** D3D11 sampler states are immutable
// and the game creates them once at load, before any render resolution is known — and the user can
// change the Resolution Modifier at any time afterwards. So we keep a clone of every sampler with
// the bias folded in, and swap the clones in as they are bound. ReShade's D3D11 wrapper calls the
// game's PSSetSamplers BEFORE it raises the event, so the handler re-binds rather than intercepts.
namespace dlssdx11::samplers
{
	void register_events();
	void unregister_events();

	// Recomputes the bias from the current render and display size. Called once per capture;
	// cheap and idempotent, and only does real work when the value actually changes.
	//
	// Passing 0 for either dimension, or a render size larger than the display, means "DLSS is not
	// upscaling" and sets the bias to 0 - which restores every original sampler. That is the
	// fail-toward-vanilla path and it must stay: a mod that leaves a -2.0 bias applied after it
	// stops running would shimmer the game's own rendering.
	void update_for(uint32_t render_width, uint32_t display_width);

	// A device is going away - drop every sampler it owns. MUST be called from the add-on's own
	// destroy_device handler; without it this file keeps entries pointing at freed devices, which
	// is the crash P4-020 fixed. See the ownership note at the top of samplers.cpp.
	void on_destroy_device(reshade::api::device *dev);

	// Turns substitution off and restores originals. For the master Enabled toggle.
	void disable();

	// Once per present, from the present thread. Releases clones a bias change replaced, once no
	// recording thread can still be between looking one up and binding it.
	void on_present();

	// What NVIDIA's formula would pick for the current ratio, whether or not it is in use. The
	// overlay shows it as the slider's reference point.
	float optimal_bias();

	struct Stats
	{
		float    bias;              // what we are currently applying, in mip levels
		uint32_t known;             // samplers we have a desc for
		uint32_t clones;            // biased clones currently live
		uint32_t retired;           // replaced clones still waiting out k_retire_frames
		uint32_t substituted;       // bind calls we re-issued this interval
		uint32_t clone_failures;    // clone creation failures (falls back to the original)

		// Distinct devices that have created a sampler in this process. >1 means the P4-020
		// ownership hazard was armed here: another module (a Steam or Discord overlay, a capture
		// tool, one of the game's own probe devices) is making samplers alongside the game.
		uint32_t devices_seen;
	};
	Stats stats_snapshot_and_reset();
}
