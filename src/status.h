#pragma once

#include <atomic>
#include <cstdint>

// What the add-on currently believes about the world. Written by the event handlers, read by the
// overlay so it can tell the player something true rather than something hopeful.
//
// Every field here must be a fact we observed, never a setting we asked for. "Preset K is
// selected" belongs in config; "the adapter is NVIDIA" belongs here.
namespace dlssdx11::status
{
	inline std::atomic<uint32_t> frames            { 0 };
	inline std::atomic<uint32_t> device_count      { 0 };
	inline std::atomic<bool>     adapter_is_nvidia { false };
	inline std::atomic<bool>     adapter_known     { false };

	inline std::atomic<uint32_t> display_width  { 0 };
	inline std::atomic<uint32_t> display_height { 0 };
	inline std::atomic<bool>     hdr_backbuffer { false };

	// P4-032 (ARCHITECTURE §15): the last UI composite drawn was the HDR one (0x5410D34A), which decodes its
	// scene from PQ / BT.2020 - so the scene the TAA and DLSS take holds PQ code values (in FP16 on the vanilla
	// game). Set at every composite draw.
	inline std::atomic<bool>     scene_pq       { false };

	// Cumulative, never reset - the periodic log line has its own counters that it zeroes each
	// interval, and the overlay must not consume those. These exist so the panel can report what
	// DLSS actually DID rather than a string someone typed during an earlier phase.
	inline std::atomic<uint32_t> evaluated_total { 0 };
	inline std::atomic<uint32_t> delivered_total { 0 };

	// Frame number of the most recent delivery, stored as `frames + 1` so that 0 means "never".
	//
	// A lifetime total cannot answer "is DLSS running RIGHT NOW" - once it is non-zero it stays
	// non-zero forever, so the panel kept reporting RUNNING after the Enabled toggle was switched
	// off. Current state needs a recency test, not a count.
	inline std::atomic<uint32_t> last_delivered_frame { 0 };
}
