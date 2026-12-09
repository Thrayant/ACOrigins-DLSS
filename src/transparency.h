#pragma once
// Ported to the native D3D11 mod as P4-031 (docs/ARCHITECTURE.md §14) from AC Origins DLSS (DXVK) S6-066..S6-070
// (its DECISIONS §64-§68): the same game, the same shaders and the same ReShade 6.8.0 events. There, Thrayant:
// "The fire and smoke effects look much better now, practically native"; the jitter matched 100% after S6-068.
// S6-066 (docs/DECISIONS.md §64): smoke, fire, dust and other transparents, made reconstructable by DLSS.
//
// ACO draws its transparents into a half-resolution 4x MSAA target that it de-interleaves into the scene before
// the TAA (= DLSS's input). Two things in that pass keep DLSS from reconstructing them:
//   1. Full-resolution particles: some materials use a per-texel shader permutation, so one colour covers 2x2 render
//      pixels (blocks; skill B35) one mip softer. Each such pixel shader gets the game's own per-sample permutation
//      (src/dxbc_patch.h), created beside it and bound in its place while the switch is on.
//   2. Jitter: the pass's PassParams carries the camera WITHOUT the TAA jitter every other pass has, so DLSS registers
//      the layer at the wrong sub-pixel offset each frame and never accumulates it. PassParams maps are read from a
//      cached shadow at Unmap (never modified). S6-067: the particle pass gets our own constant buffer at slot 1, and
//      on the render thread, just before that list executes, it is filled with that PassParams plus the jitter of
//      the same frame's opaque lists, which executed before it (the seven matrices of DECISIONS §64, bit-exact
//      against the game's own jittered PassParams). Only while DLSS is on: the game's own TAA wants them unjittered.

#include <reshade_api.hpp>   // API types only: overlay.cpp must see ImGui before reshade.hpp

#include <cstddef>
#include <cstdint>

#include <d3d11.h>

namespace dlssdx11::transparency
{
	// init_pipeline / destroy_pipeline (pixel shaders only). `native` is the game's D3D11 device.
	void on_init_pixel_shader(ID3D11Device *native, const void *code, size_t size, uint64_t handle);
	void on_destroy_pipeline(uint64_t handle);

	// bind_pipeline (pixel stage), after the game's PSSetShader: the per-sample permutation, or null.
	ID3D11PixelShader *replacement_for(uint64_t handle);

	// map_buffer_region / unmap_buffer_region / destroy_resource.
	void on_map(reshade::api::device *dev, uint64_t handle, reshade::api::map_access access, void **data);
	void on_unmap(uint64_t handle);
	void on_destroy_resource(uint64_t handle);

	// Command lists (S6-067). on_draw: the recording context of a draw/dispatch; on_execute_secondary: ReShade's
	// execute_secondary_command_list, `immediate` = the native immediate context when the primary is it, else null.
	void on_draw(reshade::api::command_list *cmd_list);
	void on_close_command_list(reshade::api::command_list *cmd_list);
	void on_reset_command_list(reshade::api::command_list *cmd_list);
	void on_destroy_command_list(reshade::api::command_list *cmd_list);
	void on_execute_secondary(reshade::api::command_list *primary, reshade::api::command_list *secondary, ID3D11DeviceContext *immediate);

	// The TAA draw's own jitter (pixels), recorded with its list, for the pairing check at execution.
	void on_taa_jitter(reshade::api::command_list *cmd_list, float x_px, float y_px);

	struct Status
	{
		uint32_t shaders_patched = 0;  // per-sample permutations created
		uint32_t shaders_failed  = 0;  // patch or creation refused (the game's shader stays)
		uint64_t swaps           = 0;  // binds replaced, cumulative
		uint64_t passes_seen     = 0;  // transparency PassParams written by the game, cumulative
		uint64_t passes_jittered = 0;  // our buffer filled with the frame's jitter
		uint64_t no_camera       = 0;  // our buffer filled without one (no jittered list executed yet)
		uint64_t pair_checks     = 0;  // TAA lists compared with the jitter given to their frame's particles
		uint64_t pair_agree      = 0;  // ... that agreed under the commonest per-axis sign convention
		int      sign_x = 0, sign_y = 0;           // that convention: NDC J = sign * 2 * px / render size
		float    last_used_x = 0, last_used_y = 0; // the last frame: the particles' jitter (render px)
		float    last_taa_x = 0, last_taa_y = 0;   // ... and DLSS's (the TAA draw's)
	};
	Status status();

	void log_stats(uint32_t n);
	void release();   // device teardown: the per-sample shaders
}
