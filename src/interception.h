#pragma once

#include <cstdint>

// Phase 1 + Phase 2's confirmation run. Identifies the TAA draw by shader hash, reports the
// pipeline facts we need before Phase 3 can be designed, and CHANGES NOTHING about the image.
//
// The handler shape is dictated by docs/ARCHITECTURE.md §10 rules 2 and 3, and it is the whole
// reason this project can afford per-draw events on a CPU-bound game:
//
//   - We do NOT subscribe to push_descriptors or bind_render_targets_and_depth_stencil. Those are
//     the two highest-frequency events ReShade emits. We pull the state we need with two COM
//     calls, on the ~1 draw per frame that matters.
//   - Identification is pipeline-HANDLE identity, not a per-draw hash-map lookup. `draw` opens
//     with a load and a compare against a tiny array, and returns.
//
// The question this build exists to answer is in `docs/ROADMAP.md` Phase 1: is the TAA draw
// recorded on the IMMEDIATE context or a DEFERRED one? It decides Phase 3's entire data flow.
namespace dlssdx11::interception
{
	void register_events();
	void unregister_events();

	// Subscribes `draw_indexed` unless `[Debug] SubscribeAllDrawRoutes=0` asks it not to.
	//
	// 🔴 NOTE THE POLARITY, WHICH IS DELIBERATE AND IS THE OPPOSITE WAY ROUND FROM THE SIBLINGS.
	// The key means the same thing everywhere - "subscribe every draw route" - but Wildlands and
	// Odyssey default it OFF, because both have evidence that nothing they match is an indexed
	// draw. Origins has that evidence for its TAA (a plain Draw(4)) and NOT for the UI-composite
	// that Phase 4 redirects: no trace of this game survives, and the one that would have
	// answered it is gone.
	//
	// So the default stays where it has always been and the periodic report grows a line that
	// settles it. `composite via indexed=0` over a session is what licenses the change here.
	//
	// Late, from the first init_device: the ini has not been read inside DllMain.
	void register_optional_draw_routes();

	// Emitted from `present` on the ini's slow cadence. Never called per draw.

	// Called from `present` every frame. Costs one relaxed increment once the opening
	// frame-topology trace has finished.
	void note_present();
}
