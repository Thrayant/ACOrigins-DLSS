// P4-030 (docs/ARCHITECTURE.md §13): ACO's VIGNETTE, moved from inside DLSS's input to after it. Ported from
// AC Origins DLSS (DXVK) S6-062..S6-064, where the maths was verified offline against the game's own formula
// (re-applied vs the game: 0.4/255 mean at the edges with a PQ LUT, 0.7 with an SDR LUT).
//
// The game's HdrLightingPass (the pass that writes the TAA input) does, per pixel:
//     V   = pow(max(1 - dot(uv - 0.5, uv - 0.5), 0), cameraParams.x)        // cameraParams.x = 2.0
//     lut = saturate(log2(colour * V) * 0.058824 + 0.527878) * 0.96875 + 0.015625
//     out = acesLUT(lut) + dither
// The mod gives that draw cameraParams.x = 0 (V = 1), and this pass puts the vignette back on DLSS's output
// through the SAME LUT:
//     x   = the LUT coordinate that produced each channel (inverse of the LUT's grey axis, CSInverse)
//     out = out + LUT(x + log2(V) * 0.058824 * 0.96875) - LUT(x)
// Exact on the grey axis; a first-order delta elsewhere. The exponent is read from a copy of the game's own
// constant buffer taken before it was zeroed.
//
// Two entry points, compiled through two thin files (vignette_inverse.hlsl, vignette_apply.hlsl):
//   CSInverse  1024 threads  - per channel, the grey-axis LUT coordinate whose output is i/1023
//   CSApply    display res   - the re-application

cbuffer GameHdrLighting : register(b0)   // a copy of the game's HdrLightingPass_cbuffer (cb5), unmodified
{
    float4 g_lighting_params;
    float4 g_camera_params;              // .x = vignette exponent
};
cbuffer VignetteParams : register(b1)
{
    uint g_w, g_h, g_pad0, g_pad1;
};

Texture3D<float4>   g_lut     : register(t1);
Texture2D<float4>   g_inv     : register(t2);   // 1024 x 1
Texture2D<float4>   g_src     : register(t0);
SamplerState        g_linear  : register(s0);
RWTexture2D<float4> g_inv_out : register(u1);
RWTexture2D<float4> g_out     : register(u0);

static const float k_lo = 0.015625;
static const float k_hi = 0.984375;

[numthreads(64, 1, 1)]
void CSInverse(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 1024) return;
    const float target = id.x / 1023.0;
    float3 res;
    [unroll] for (uint ch = 0; ch < 3; ++ch)
    {
        float lo = k_lo, hi = k_hi;
        [loop] for (uint i = 0; i < 16; ++i)
        {
            const float mid = 0.5 * (lo + hi);
            const float v = g_lut.SampleLevel(g_linear, float3(mid, mid, mid), 0)[ch];
            if (v < target) lo = mid; else hi = mid;
        }
        res[ch] = 0.5 * (lo + hi);
    }
    g_inv_out[uint2(id.x, 0)] = float4(res, 1.0);
}

[numthreads(8, 8, 1)]
void CSApply(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_w || id.y >= g_h) return;
    const float4 c = g_src[id.xy];
    const float2 d = (float2(id.xy) + 0.5) / float2(g_w, g_h) - 0.5;
    const float r = max(1.0 - dot(d, d), 0.0);
    const float e = g_camera_params.x;
    if (!(e > 0.0) || r >= 1.0 || r <= 0.0)
    {
        g_out[id.xy] = c;
        return;
    }
    const float shift = e * log2(r) * 0.058824 * 0.96875;   // log2(V) in LUT-coordinate units (<= 0)
    float3 x;
    [unroll] for (uint ch = 0; ch < 3; ++ch)
        x[ch] = g_inv.SampleLevel(g_linear, float2(saturate(c[ch]) * (1023.0 / 1024.0) + 0.5 / 1024.0, 0.5), 0)[ch];
    const float3 a = g_lut.SampleLevel(g_linear, x, 0).rgb;
    const float3 b = g_lut.SampleLevel(g_linear, clamp(x + shift, k_lo, k_hi), 0).rgb;
    g_out[id.xy] = float4(saturate(c.rgb + (b - a)), c.a);
}
