#pragma once

#include <cstdint>

// The AC Origins shaders we care about, identified by CRC-32 over the raw DXBC blob.
//
// These hashes are inherited fact from the previous integration (docs/ARCHITECTURE.md §5a) and
// they transfer unchanged because §4 kept the ecosystem's CRC-32 rather than inventing a hash.
// They are a HYPOTHESIS to confirm on the first run, not gospel: a game patch that changes a pass
// changes its hash, and the correct response to a miss is "the mod does nothing", never a crash.
namespace dlssdx11::shaders
{
	enum class Kind : uint8_t
	{
		none = 0,

		// The TemporalAA resolve. Same hash in SDR and HDR. This is the draw DLSS replaces.
		//   t86 colour · t87 packed motion vectors · t88 depth · t89 responsive mask
		//   CB5 TemporalAA_cbuffer, jitter at float indices [12..13], already in PIXELS
		taa,

		// The UI-composite pass, where one trilinear sample of the TAA output IS the game's
		// upscaler. This is Phase 4's redirect target, not Phase 3's. Registered now only so the
		// first run tells us whether these hashes still hold too.
		composite_sdr,
		composite_hdr,

		// P4-030: the game's HdrLightingPass (tonemap + bloom + LUT), the pass that bakes the vignette into the
		// TAA input. Matched by its reflection names, not a hash (vignette::is_hdr_lighting_pass).
		hdr_lighting,
	};

	constexpr uint32_t k_hash_taa           = 0x067B4D18u;
	constexpr uint32_t k_hash_composite_sdr = 0x0E86EA53u;
	constexpr uint32_t k_hash_composite_hdr = 0x5410D34Au;

	constexpr Kind kind_for_hash(uint32_t hash)
	{
		switch (hash)
		{
		case k_hash_taa:           return Kind::taa;
		case k_hash_composite_sdr: return Kind::composite_sdr;
		case k_hash_composite_hdr: return Kind::composite_hdr;
		default:                   return Kind::none;
		}
	}

	constexpr const char *kind_name(Kind kind)
	{
		switch (kind)
		{
		case Kind::taa:           return "TAA";
		case Kind::composite_sdr: return "composite(SDR)";
		case Kind::composite_hdr: return "composite(HDR)";
		case Kind::hdr_lighting:  return "HdrLightingPass";
		default:                  return "none";
		}
	}
}
