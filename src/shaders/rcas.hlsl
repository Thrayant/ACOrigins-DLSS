// RCAS - Robust Contrast Adaptive Sharpening, applied to the DLSS output.
//
// WHY THIS EXISTS. DLSS's own sharpening was removed by NVIDIA: `InSharpness` is deprecated, the
// SDK states "Sharpness is not supported", and `DoSharpening` does nothing on the transformer
// presets. A mod that still exposes a DLSS sharpness slider is moving a dead control. Ours is a
// genuinely separate pass over the DLSS result, and it runs before the game composites its UI, so
// the HUD is never sharpened.
//
// PROVENANCE. Implemented from AMD's FidelityFX RCAS, MIT licensed (`ffx_fsr1.h` as shipped in the
// FidelityFX SDK 2.3.0, © Advanced Micro Devices). This is our own HLSL - AMD's reference is scalar
// and unrolled per channel, this is the same arithmetic vectorised, with an epsilon guard on two
// denominators theirs does not have - but the algorithm and the constants are AMD's, and
// `THIRD-PARTY-LICENCES.txt` carries their notice.
//
// Note this tracks the SDK 2.3.0 version, not the older FSR1 one: the `lower_limit` term below is
// AMD's `lowerLimiterMultiplier`, which the original FSR1 RCAS does not have.
//
// HOW IT WORKS. A 5-tap cross, no diagonals:
//
//        b
//      d e f
//        h
//
// The "lobe" is a negative weight applied to the four ring taps, so the filter is
// (e + lobe*(b+d+f+h)) / (1 + 4*lobe) - a sharpening kernel that preserves total energy. What makes
// it *robust* is that the lobe is clamped per pixel so the result cannot exceed the local min/max
// of the ring: it sharpens hard where there is headroom and backs off where it would clip, which is
// why it does not produce the bright halos an unsharp mask does.
//
// COLOUR SPACE. RCAS expects perceptually-encoded input, and gets it: the game's TAA colour is a
// display-referred gamma-encoded R8G8B8A8_UNORM buffer, because DLSS here runs after the game's own
// tonemapping. The `peakC.x = 1.0` term below assumes values in [0,1] - true for that buffer, and
// false for the FP16 one the game uses in HDR. P4-006 handles that with an encode/decode round-trip
// rather than by skipping the pass; see the HDR block below.

Texture2D<float4>   g_input  : register(t0);  // the DLSS output
RWTexture2D<float4> g_output : register(u0);  // scratch, same size and format

cbuffer RcasParams : register(b0)
{
	// Scales the lobe. 1.0 is full-strength RCAS (AMD's sharpness stop 0); 0.5 is half. The host
	// skips the dispatch entirely at 0, so this is never 0 here.
	float g_sharpness;

	// 0 = the output is UNORM and already lives in [0,1]: sharpen it directly.
	// >0 = the output is FP16 HDR, and this is the scRGB value of paper white (1.0 = 80 nits, so
	//      2.5 is 200-nit paper white). See the encode/decode pair below for what it is for.
	float  g_paper_white;
	float2 g_padding;
}

// AMD's FSR_RCAS_LIMIT: 0.25 - 1/16. The largest lobe the filter is allowed to reach before the
// result would start clipping against the ring.
static const float k_rcas_limit = 0.25 - (1.0 / 16.0);

// ---- the HDR round-trip -------------------------------------------------------------------
//
// RCAS is an LDR filter and its `peak` term is literally the constant 1.0 - the brightest value it
// believes can exist. On an FP16 HDR buffer values run past 1.0 freely, so that term stops meaning
// anything: the limiter that exists to stop the lobe pushing a bright pixel past peak instead
// computes a negative headroom, and the filter either does nothing or rings. That is why the pass
// was gated off on non-UNORM outputs until now, and why the Sharpness slider was dead in HDR.
//
// So encode into [0,1) first, sharpen there, decode back. The curve is Reinhard over paper white:
// exactly invertible, one divide each way, and monotonic - so it cannot reorder the ring's min and
// max, which is what the limiter reasons about. Sharpening in this space is also the more correct
// thing perceptually, because contrast decisions get made on something roughly display-referred
// rather than on raw linear light, where one specular highlight would dominate every neighbourhood
// it touched.
//
// Negatives are clamped away first: scRGB carries out-of-gamut colours as negative components, and
// a negative would invert the min/max comparisons the limiter depends on.
float3 hdr_encode(float3 c, float paper_white)
{
	const float3 x = max(c, 0.0) / paper_white;
	return x / (1.0 + x);
}

float3 hdr_decode(float3 y, float paper_white)
{
	// y is below 1 by construction, but the sharpened value is a weighted combination of five of
	// them and could land on 1.0 exactly. The clamp keeps the reciprocal finite rather than letting
	// an INF propagate into the swapchain.
	const float3 c = min(y, 1.0 - 1e-5);
	return (c / (1.0 - c)) * paper_white;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint width, height;
	g_output.GetDimensions(width, height);
	if (id.x >= width || id.y >= height)
		return;

	const int2 p = int2(id.xy);

	// Clamp the ring to the edges rather than sampling out of bounds. Load() returns 0 outside the
	// texture, and a black phantom neighbour at the frame border would read as an enormous local
	// contrast and sharpen the outermost row into a bright line.
	const int2 lo = int2(0, 0);
	const int2 hi = int2(width - 1, height - 1);

	const float4 centre = g_input.Load(int3(p, 0));

	// Everything below this point works in [0,1), in both modes. In HDR that is the encoded space;
	// in SDR the values are already there and the encode is skipped entirely, so the UNORM path is
	// arithmetically identical to every build since P3-020.
	const bool  hdr = g_paper_white > 0.0;
	const float pw  = max(g_paper_white, 1e-6);

	float3 e = centre.rgb;
	float3 b = g_input.Load(int3(clamp(p + int2( 0, -1), lo, hi), 0)).rgb;
	float3 d = g_input.Load(int3(clamp(p + int2(-1,  0), lo, hi), 0)).rgb;
	float3 f = g_input.Load(int3(clamp(p + int2( 1,  0), lo, hi), 0)).rgb;
	float3 h = g_input.Load(int3(clamp(p + int2( 0,  1), lo, hi), 0)).rgb;

	if (hdr)
	{
		e = hdr_encode(e, pw);
		b = hdr_encode(b, pw);
		d = hdr_encode(d, pw);
		f = hdr_encode(f, pw);
		h = hdr_encode(h, pw);
	}

	// Min and max of the ring, per channel.
	const float3 mn4 = min(min(b, d), min(f, h));
	const float3 mx4 = max(max(b, d), max(f, h));

	// Luma of each tap, times two - AMD's cheap weighting (0.5, 1.0, 0.5), not a colorimetric luma.
	// Only ratios of these are used, so the factor of two cancels.
	const float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
	const float dL = d.b * 0.5 + (d.r * 0.5 + d.g);
	const float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
	const float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
	const float hL = h.b * 0.5 + (h.r * 0.5 + h.g);

	// Noise detection. If the centre sits near the mean of its ring relative to the ring's own
	// spread, this is noise rather than an edge, and the lobe is reduced so grain is not amplified.
	const float ring_mean = 0.25 * (bL + dL + fL + hL);
	const float ring_span = max(max(max(bL, dL), max(eL, fL)), hL)
	                      - min(min(min(bL, dL), min(eL, fL)), hL);
	float nz = saturate(abs(ring_mean - eL) / max(ring_span, 1e-6));
	nz = -0.5 * nz + 1.0;

	// The two limiters. hitMin is how far the lobe can go before the darkest ring tap would be
	// pushed below zero; hitMax is how far before the brightest would be pushed past peak (1.0).
	// The lower limiter is additionally scaled by how much darker the centre is than its ring, which
	// stops thin dark features from being over-driven.
	const float2 peakC = float2(1.0, -4.0);
	const float lower_limit = saturate(eL / max(min(min(bL, dL), min(fL, hL)), 1e-6));

	const float3 hit_min = mn4 / max(4.0 * mx4, 1e-6) * lower_limit;
	const float3 hit_max = (peakC.x - mx4) / (4.0 * mn4 + peakC.y);
	const float3 lobe3   = max(-hit_min, hit_max);

	// One lobe for all three channels - the most restrictive wins, so no channel can clip.
	float lobe = max(-k_rcas_limit, min(max(max(lobe3.r, lobe3.g), lobe3.b), 0.0)) * g_sharpness;
	lobe *= nz;

	const float rcp_weight = 1.0 / (4.0 * lobe + 1.0);
	const float3 sharpened = (lobe * (b + d + f + h) + e) * rcp_weight;

	// Alpha passes through untouched. The game's UI composite reads the scene's RGB and the UI
	// layer's own alpha, so nothing downstream depends on this, but sharpening a coverage value
	// would be meaningless in any case.
	// saturate is correct in the encoded space in both modes - the encode guarantees [0,1) in HDR
	// and UNORM guarantees it in SDR - and the decode then lifts HDR back out of it.
	const float3 clamped = saturate(sharpened);
	g_output[id.xy] = float4(hdr ? hdr_decode(clamped, pw) : clamped, centre.a);
}
