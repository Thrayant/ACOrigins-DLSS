#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11Texture2D;

// The NGX D3D11 layer: initialise, create the DLSS feature, evaluate, tear down.
//
// Everything here runs on the IMMEDIATE context. NGX's D3D11 evaluate synchronises internally and
// cannot be recorded into a deferred command list, which is the whole reason Phase 3 needs the
// snapshot ring and the pending queue (docs/ARCHITECTURE.md §10 rule 4).
//
// Failure is always silent and total: if anything here fails, `evaluate` returns false, the caller
// leaves the game's own TAA result in place, and the frame is vanilla. Nothing in this file may
// throw, and nothing may leave the device in a modified state.
namespace dlssdx11::dlss
{
	struct EvaluateParams
	{
		ID3D11Resource *color      = nullptr; // pre-TAA, jittered, this frame
		ID3D11Resource *depth      = nullptr;
		ID3D11Resource *motion     = nullptr; // R16G16_FLOAT UV-space; may be the zero texture
		ID3D11Resource *exposure   = nullptr; // 1x1 R32_FLOAT holding 1.0

		uint32_t render_width  = 0;
		uint32_t render_height = 0;

		float jitter_x = 0.0f;                // in PIXELS, as the game stores it
		float jitter_y = 0.0f;

		bool  reset = false;                  // history discard (resolution change, cut)
	};

	// True once NGX reports DLSS is available on this adapter. A property of the machine: it says
	// nothing about whether DLSS is running right now - see faulted().
	bool available();

	// ---- the failure latch ------------------------------------------------------------------
	//
	// A failed feature creation or evaluate LATCHES, keyed on the configuration that failed. While
	// it stands, the capture declines (so the game's own TAA draw runs), the composite is not
	// redirected and nothing is evaluated: the picture is exactly the Enabled=0 picture, which is
	// the path P4-012 made correct. Before P4-028 a failure stopped only the evaluate, so the game's
	// TAA stayed skipped and the composite kept sampling our last delivery - a frozen scene under a
	// live HUD (review finding R1) - and a failed creation was retried every frame, because
	// release_feature() cleared the latch one line before ensure_feature() read it (R2).
	//
	// The latch lifts when the configuration changes (render size, display size, HDR, preset),
	// or when the player re-ticks Enabled. A configuration that has failed is never retried as-is.
	bool faulted();

	// Called by the capture, with the configuration the next evaluate would run at, before it
	// touches the frame. True: a failure latched for exactly this configuration stands, so decline.
	// A different configuration lifts the latch here, and that is the retry.
	bool blocked(uint32_t render_width, uint32_t render_height, bool hdr);

	// The player asked for a retry (Enabled ticked again). Lifts the latch.
	void clear_fault();

	// Discard DLSS's history on the next evaluate. For the Enabled toggle: the feature survives a
	// disable, and so does its history, which is of wherever the camera was when it was switched off.
	void request_reset();

	// The latched failure, for the overlay. False when nothing is latched.
	bool fault_text(char *out, size_t size);

	// One-shot per device. Safe to call repeatedly; only the first call on a real (swapchain-owning)
	// device does anything. Never call this for a probe device.
	bool initialise(ID3D11Device *device);
	void shutdown();

	// Creates or reuses the feature. Recreated only when the resolution, the preset or the colour mode changes.
	// `pq` (P4-032, ARCHITECTURE §15): the scene holds PQ code values - DLSS then gets it decoded to linear
	// (IsHDR + AutoExposure) and its result is re-encoded, so everything downstream still reads PQ.
	bool ensure_feature(ID3D11DeviceContext *immediate, uint32_t render_width, uint32_t render_height,
		uint32_t out_width, uint32_t out_height, bool hdr, bool pq);

	// The display-resolution result, for the upscale delivery copy. Null until a feature exists.
	ID3D11Resource *output_texture();
	uint32_t        output_width();
	uint32_t        output_height();

	// Runs DLSS. `out_color` receives the result; it is owned by this module and lives until the
	// feature is released. Returns false on any failure, having changed nothing observable.
	bool evaluate(ID3D11DeviceContext *immediate, const EvaluateParams &params, ID3D11Resource **out_color);

	// A short human-readable description of the current feature, for the overlay and the log.
	const char *status_text();

	// ---- evaluate timing ----------------------------------------------------------------------
	//
	// Wall-clock CPU time spent INSIDE NGX_D3D11_EVALUATE_DLSS_EXT, and nothing else. One QPC pair
	// per frame, so the instrument cannot meaningfully perturb what it measures.
	//
	// What it is for: NGX's D3D11 evaluate is documented to rendezvous with the GPU internally, and
	// the signature of that is a cost that SCALES WITH SCENE WEIGHT (light ~1 ms, heavy ~6 ms on the
	// reference project) rather than sitting flat like a fixed submission cost. A flat number here
	// would falsify that outright, which is why the worst is reported next to the mean - an average
	// alone cannot tell a steady cost from a spiky one.
	//
	// CORRECTED 2026-10-08: on the Luma port of this mod the "rendezvous" cost (4.9-5.7 ms in a city)
	// turned out to be NVIDIA's DLSS on-screen indicator - with it off, the same evaluate took
	// 0.09 ms (see indicator_state() below). The GPU time next to it (LogLevel=2) says what DLSS
	// itself costs the graphics card.
	struct EvalTiming
	{
		uint32_t calls   = 0;
		double   mean_ms = 0.0;
		double   worst_ms = 0.0;
		// GPU time of the same call, from timestamp queries read back a few frames later. `gpu_timed`
		// is how many were read: 0 with evaluates running means the instrument is off (LogLevel<2) or
		// broken, never "free".
		uint32_t gpu_timed    = 0;
		double   gpu_mean_ms  = 0.0;
		double   gpu_worst_ms = 0.0;
	};

	EvalTiming timing_snapshot_and_reset();

	// ---- NVIDIA's DLSS on-screen indicator --------------------------------------------------------
	//
	// HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore ShowDlssIndicator. The release DLSS DLL draws
	// it at 1024 (0x400); smaller positive values only affect NVIDIA's debug DLLs. Read at NGX
	// initialisation and at every feature creation (always-on warning when it is on), and shown in
	// the panel, because on DirectX 11 it is a large CPU cost that looks exactly like a slow mod.
	enum class Indicator { unknown, absent, off, debug_only, on };
	Indicator indicator_state();
	uint32_t  indicator_value();
}
