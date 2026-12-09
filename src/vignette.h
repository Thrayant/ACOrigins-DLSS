#pragma once
// P4-030: ACO's vignette, moved out of DLSS's input. Ported from AC Origins DLSS (DXVK) S6-062..S6-064, where
// Thrayant's run settled it: "Smearing is completely gone now so it was the vignette effect."
//
// The game's HdrLightingPass (the pass that writes the TAA input) applies
//     V = pow(max(1 - dot(uv - 0.5, uv - 0.5), 0), cameraParams.x)        // cameraParams.x = 2.0
// to the scene BEFORE its LUT. That darkening is anchored to the screen, not to the world, so while the
// camera turns every pixel changes brightness as it crosses the screen and no motion vector says so.
// Preset K trusts its history and lags it: the smear and nested "rectangles" on sand and ground while
// panning. A native integration puts DLSS before the vignette; here it is baked into DLSS's input.
//
// The fix: with DLSS running, that one draw is issued by us with a copy of its constant buffer whose
// cameraParams.x is 0 (V = 1 exactly), and the same vignette is re-applied after DLSS, at display
// resolution, through the game's own LUT (shaders/vignette_inverse.hlsl, vignette_apply.hlsl). The look
// is unchanged; DLSS never sees the vignette. docs/ARCHITECTURE.md §13.
//
// Only where verified: the pass must write an 8/10-bit UNORM target (SDR, or RenoDX's PQ-in-RGBA8). The
// game's own HDR output (FP16 linear TAA input) is a different encoding and is left exactly as shipped.

#include <cstddef>
#include <cstdint>

#include <d3d11.h>

namespace dlssdx11::vignette
{
	struct DrawArgs
	{
		bool     indexed        = false;
		uint32_t count          = 0;   // vertices, or indices when `indexed`
		uint32_t instances      = 0;
		uint32_t start          = 0;   // first vertex, or first index when `indexed`
		int32_t  base_vertex    = 0;   // indexed only
		uint32_t first_instance = 0;
	};

	// init_pipeline: is this pixel shader the game's HdrLightingPass (by its reflection names)?
	bool is_hdr_lighting_pass(const void *code, size_t size);

	// The HdrLightingPass draw, on the game's context, before it records. Returns true when it issued the draw
	// itself (exponent zeroed for that one draw, binding restored) - the caller then skips the original.
	bool on_draw(ID3D11DeviceContext *ctx, const DrawArgs &args);

	// After DLSS, before RCAS, immediate context, display resolution. Returns the re-vignetted target and its
	// SRV, or null to leave `src` standing (the lighting pass has not been patched lately, or a failure).
	ID3D11Resource *apply(ID3D11Device *device, ID3D11DeviceContext *immediate, ID3D11Resource *like,
		ID3D11ShaderResourceView *src, ID3D11ShaderResourceView **out_srv);

	void release();   // device teardown
}
