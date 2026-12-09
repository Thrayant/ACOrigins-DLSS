// P4-032 (docs/ARCHITECTURE.md §15): DLSS gets LINEAR colour when the game's scene is PQ.
//
// In HDR, AC Origins' scene - the TAA input, so DLSS's colour input - holds PQ / BT.2020 code values: the HDR UI
// composite 0x5410D34A decodes PQ from it (its disassembly; the sibling project's hudless_composite_hdr.hlsl
// transcribes it). On the vanilla game it is an R16G16B16A16_FLOAT target (run 19), and this mod handed it to DLSS
// with IsHDR as if it were linear scRGB. PQ code values read as linear light put the whole SDR range into ~0..0.58
// and the highlights barely above it, so the contrast between a character and the background revealed behind it
// is a fraction of what the network expects: preset K keeps the character's history there (a ghost trail on camera
// pans), and preset L's AutoExposure misjudges the frame (whole-frame error x1.9). Offline NGX harness,
// `--pq 4` (this mod's HDR until P4-032) vs `--pq 3` (decoded): K's trail gone.
//
//   CSDecode  render res   PQ code values (FP16, or 8-bit with an HDR mod that keeps the target) -> FP16 linear,
//                          nits / 80 (scRGB scale; primaries left as the game's)
//   CSEncode  display res  FP16 linear -> PQ code values, the exact inverse, into the texture the vignette, RCAS
//                          and the delivery copy already read
//
// Standard ST 2084 constants. The game's composite folds its Brightness setting into the decode's exponent; that
// does not matter here because CSEncode inverts CSDecode, so what reaches the composite is still the PQ it expects.
// Same maths as AC Origins DLSS (DXVK) S6-071 (its DECISIONS §69), whose offline round trip is exact on 8-bit.
//
// Two entry points, compiled through two thin files (pq_decode.hlsl, pq_encode.hlsl).

cbuffer PqParams : register(b0)
{
    uint g_w, g_h, g_pad0, g_pad1;
};

Texture2D<float4>   g_src : register(t0);
RWTexture2D<float4> g_out : register(u0);

static const float k_m1 = 0.1593017578125;
static const float k_m2 = 78.84375;
static const float k_c1 = 0.8359375;
static const float k_c2 = 18.8515625;
static const float k_c3 = 18.6875;

[numthreads(8, 8, 1)]
void CSDecode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_w || id.y >= g_h) return;
    const float4 e  = g_src[id.xy];
    const float3 ep = pow(saturate(e.rgb), 1.0 / k_m2);
    const float3 l  = pow(max(ep - k_c1, 0.0) / (k_c2 - k_c3 * ep), 1.0 / k_m1);   // nits / 10000
    g_out[id.xy] = float4(l * (10000.0 / 80.0), e.a);
}

[numthreads(8, 8, 1)]
void CSEncode(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_w || id.y >= g_h) return;
    const float4 c  = g_src[id.xy];
    const float3 l  = saturate(max(c.rgb, 0.0) * (80.0 / 10000.0));                 // nits / 10000
    const float3 lp = pow(l, k_m1);
    g_out[id.xy] = float4(pow((k_c1 + k_c2 * lp) / (1.0 + k_c3 * lp), k_m2), saturate(c.a));
}
