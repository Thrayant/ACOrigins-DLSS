// P4-032 offline check of THIS mod's own compiled PQ <-> linear shaders (src/shaders/pq_decode_cs.h,
// pq_encode_cs.h), dispatched the way src/dlss.cpp dispatches them (b0 = {w, h}, t0, u0, 8x8 groups).
// Ported from AC Origins DLSS (DXVK) tools/pq-linear-test (S6-071); arms 4-5 are new: the vanilla game's HDR
// scene is PQ code values in R16G16B16A16_FLOAT (ARCHITECTURE §15), so the native mod decodes FROM FP16 and
// encodes back INTO FP16.
//   1. round trip: every 8-bit PQ triple pattern -> CSDecode (FP16) -> CSEncode (RGBA8) == the input
//   2. reference points: CSDecode of known PQ codes against ST 2084 in double precision (nits / 80)
//   3. poison arm: CSEncode run on the RGBA8 input instead of the decoded FP16 must NOT round-trip
//   4. FP16 round trip: a dense PQ ramp (65,536 values, 0..1) in FP16 -> CSDecode -> CSEncode (FP16) == the input
//   5. FP16 poison: CSEncode on the FP16 PQ input without the decode must NOT round-trip
// Exit 0 = all pass.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include "shaders/pq_decode_cs.h"
#include "shaders/pq_encode_cs.h"

using Microsoft::WRL::ComPtr;
#define HR(x) do { HRESULT h_ = (x); if (FAILED(h_)) { std::printf("FAIL %s 0x%08lX\n", #x, h_); return 2; } } while (0)

static double pq_to_nits(double e)
{
    const double m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const double ep = std::pow(e, 1.0 / m2);
    return std::pow(std::max(ep - c1, 0.0) / (c2 - c3 * ep), 1.0 / m1) * 10000.0;
}
static float h2f(uint16_t h)
{
    uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff, r;
    if (e == 0) { const float d = std::ldexp((float)m, -24); return (h & 0x8000u) ? -d : d; }   // denormal
    else if (e == 31) r = s | 0x7f800000u | (m << 13); else r = s | ((e + 112) << 23) | (m << 13);
    float f; std::memcpy(&f, &r, 4); return f;
}

int main()
{
    const UINT W = 256, H = 256;
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx));

    std::vector<uint8_t> src(W * H * 4);
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x)
        {
            uint8_t *p = &src[(y * W + x) * 4];
            p[0] = (uint8_t)x; p[1] = (uint8_t)y; p[2] = (uint8_t)((x * 7 + y * 13) & 255); p[3] = (uint8_t)((x + y) & 255);
        }

    auto tex = [&](DXGI_FORMAT f, UINT bind, const void *init, UINT pitch) {
        D3D11_TEXTURE2D_DESC d = {}; d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = f;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA sd = { init, pitch, 0 };
        ComPtr<ID3D11Texture2D> t; dev->CreateTexture2D(&d, init ? &sd : nullptr, &t); return t; };
    const UINT SU = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    auto in8  = tex(DXGI_FORMAT_R8G8B8A8_UNORM, SU, src.data(), W * 4);   // like the snapshot (SRV only in game)
    auto lin  = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, SU, nullptr, 0);
    auto out8 = tex(DXGI_FORMAT_R8G8B8A8_UNORM, SU, nullptr, 0);           // like dlss.cpp's `output`
    if (!in8 || !lin || !out8) { std::printf("FAIL textures\n"); return 2; }

    ComPtr<ID3D11ComputeShader> dec, enc;
    HR(dev->CreateComputeShader(g_pq_decode_cs, sizeof(g_pq_decode_cs), nullptr, &dec));
    HR(dev->CreateComputeShader(g_pq_encode_cs, sizeof(g_pq_encode_cs), nullptr, &enc));
    ComPtr<ID3D11Buffer> cb;
    { D3D11_BUFFER_DESC d = {}; d.ByteWidth = 16; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER; HR(dev->CreateBuffer(&d, nullptr, &cb)); }
    ComPtr<ID3D11ShaderResourceView> s_in8, s_lin; ComPtr<ID3D11UnorderedAccessView> u_lin, u_out8;
    HR(dev->CreateShaderResourceView(in8.Get(), nullptr, &s_in8));
    HR(dev->CreateShaderResourceView(lin.Get(), nullptr, &s_lin));
    HR(dev->CreateUnorderedAccessView(lin.Get(), nullptr, &u_lin));
    HR(dev->CreateUnorderedAccessView(out8.Get(), nullptr, &u_out8));

    auto run = [&](ID3D11ComputeShader *cs, ID3D11ShaderResourceView *s, ID3D11UnorderedAccessView *u) {
        const uint32_t c[4] = { W, H, 0, 0 };
        ctx->UpdateSubresource(cb.Get(), 0, nullptr, c, 0, 0);
        ctx->CSSetShader(cs, nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
        ctx->CSSetShaderResources(0, 1, &s); ctx->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        ctx->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
        ID3D11ShaderResourceView *ns = nullptr; ID3D11UnorderedAccessView *nu = nullptr;
        ctx->CSSetShaderResources(0, 1, &ns); ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr); };
    auto readback = [&](ID3D11Texture2D *t, UINT bpp, std::vector<uint8_t> &dst) -> bool {
        D3D11_TEXTURE2D_DESC d; t->GetDesc(&d); d.BindFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> st; if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return false;
        ctx->CopyResource(st.Get(), t);
        D3D11_MAPPED_SUBRESOURCE m; if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        dst.resize(W * H * bpp);
        for (UINT y = 0; y < H; ++y) std::memcpy(&dst[y * W * bpp], (uint8_t *)m.pData + y * m.RowPitch, W * bpp);
        ctx->Unmap(st.Get(), 0); return true; };

    int fails = 0;
    // 1. round trip
    run(dec.Get(), s_in8.Get(), u_lin.Get());
    run(enc.Get(), s_lin.Get(), u_out8.Get());
    std::vector<uint8_t> o, l;
    if (!readback(out8.Get(), 4, o) || !readback(lin.Get(), 8, l)) { std::printf("FAIL readback\n"); return 2; }
    size_t diff = 0; int worst = 0;
    for (size_t i = 0; i < o.size(); ++i) { int d = std::abs(int(o[i]) - int(src[i])); if (d) ++diff; worst = std::max(worst, d); }
    std::printf("round trip: %zu of %zu channels differ, worst %d/255 -> %s\n", diff, o.size(), worst, diff == 0 ? "PASS" : "FAIL");
    fails += diff != 0;

    // 2. reference points (R channel of row 0: code x)
    double worst_rel = 0; int worst_code = -1;
    for (int code : { 1, 16, 64, 100, 128, 140, 150, 160, 180, 200, 230, 255 })
    {
        const float got = h2f(*(const uint16_t *)&l[code * 8 + 0]);
        const double want = pq_to_nits(code / 255.0) / 80.0;
        // relative for real values; below 1e-4 scRGB (0.008 nits) FP16 denormal steps dominate, so absolute
        const double rel = want < 1e-4 ? std::fabs(got - want) / 1e-4 * 2e-3 / 1e-2 : std::fabs(got - want) / want;
        if (rel > worst_rel) { worst_rel = rel; worst_code = code; }
        if (code == 128 || code == 150 || code == 255)
            std::printf("  PQ code %3d -> %.5f (ST 2084 %.5f = %.1f nits)\n", code, got, want, want * 80.0);
    }
    const bool ref_ok = worst_rel < 2e-3;   // FP16 storage: ~1e-3 relative
    std::printf("reference: worst relative error %.2e at code %d -> %s\n", worst_rel, worst_code, ref_ok ? "PASS" : "FAIL");
    fails += !ref_ok;

    // 3. poison: encode the RGBA8 PQ directly (no decode) - must differ
    run(enc.Get(), s_in8.Get(), u_out8.Get());
    if (!readback(out8.Get(), 4, o)) { std::printf("FAIL readback\n"); return 2; }
    diff = 0; for (size_t i = 0; i < o.size(); ++i) diff += o[i] != src[i];
    const bool poison_ok = diff > o.size() / 2;
    std::printf("poison (no decode): %zu of %zu channels differ -> %s\n", diff, o.size(), poison_ok ? "PASS (the check can fail)" : "FAIL (check is blind)");
    fails += !poison_ok;

    // 4. FP16 round trip (the native vanilla-HDR container): PQ code v = i / 65535 per channel, FP16-quantised.
    {
        std::vector<uint16_t> ramp(W * H * 4);
        auto f2h = [](float f) {
            uint32_t x; std::memcpy(&x, &f, 4);
            const uint32_t sign = (x >> 16) & 0x8000u; const int e = int((x >> 23) & 0xff) - 127 + 15;
            uint32_t m = x & 0x7fffffu;
            if (e <= 0) { if (e < -10) return uint16_t(sign); m |= 0x800000u; return uint16_t(sign | (m >> (14 - e))); }
            if (e >= 31) return uint16_t(sign | 0x7c00u);
            return uint16_t(sign | (uint32_t(e) << 10) | (m >> 13)); };
        for (UINT i = 0; i < W * H; ++i)
        {
            ramp[i * 4 + 0] = f2h(i / 65535.0f);
            ramp[i * 4 + 1] = f2h(((i * 7919u) % 65536u) / 65535.0f);
            ramp[i * 4 + 2] = f2h(((i * 104729u) % 65536u) / 65535.0f);
            ramp[i * 4 + 3] = f2h(1.0f);
        }
        auto in16  = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, SU, ramp.data(), W * 8);   // like the game's FP16 scene
        auto out16 = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, SU, nullptr, 0);           // like dlss.cpp's FP16 `output`
        ComPtr<ID3D11ShaderResourceView> s_in16; ComPtr<ID3D11UnorderedAccessView> u_out16;
        if (!in16 || !out16 || FAILED(dev->CreateShaderResourceView(in16.Get(), nullptr, &s_in16)) ||
            FAILED(dev->CreateUnorderedAccessView(out16.Get(), nullptr, &u_out16)))
        { std::printf("FAIL FP16 textures\n"); return 2; }

        auto compare = [&](const char *what, bool expect_equal) {
            std::vector<uint8_t> o16;
            if (!readback(out16.Get(), 8, o16)) { std::printf("FAIL readback\n"); return 1; }
            double worst = 0, worst_hi = 0, sum = 0; size_t n = 0, off = 0;
            for (size_t i = 0; i < (size_t)W * H; ++i)
                for (int c = 0; c < 3; ++c)
                {
                    const float want = h2f(ramp[i * 4 + c]);
                    const float got  = h2f(*(const uint16_t *)&o16[(i * 4 + c) * 2]);
                    const double d = std::fabs((double)got - want);
                    worst = std::max(worst, d); sum += d; ++n;
                    if (want >= 16.0 / 255.0) worst_hi = std::max(worst_hi, d);   // above ~0.05 nits
                    off += d > 1.0 / 1023.0;
                }
            if (expect_equal)
            {
                const bool ok = worst_hi <= 1.0 / 1023.0 && worst < 1.0 / 255.0;   // FP16 near 1.0 steps 4.9e-4
                std::printf("%s: mean %.2e, worst %.2e (%.2f of a 10-bit code), above code 16/255 worst %.2e -> %s\n",
                    what, sum / n, worst, worst * 1023.0, worst_hi, ok ? "PASS" : "FAIL");
                return ok ? 0 : 1;
            }
            const bool ok = off > n / 2;
            std::printf("%s: %zu of %zu channels off by more than a 10-bit code -> %s\n", what, off, n,
                ok ? "PASS (the check can fail)" : "FAIL (check is blind)");
            return ok ? 0 : 1;
        };
        run(dec.Get(), s_in16.Get(), u_lin.Get());
        run(enc.Get(), s_lin.Get(), u_out16.Get());
        fails += compare("FP16 round trip", true);
        // 5. poison: encode the PQ values as if they were linear (P4-031's DLSS input), no decode
        run(enc.Get(), s_in16.Get(), u_out16.Get());
        fails += compare("FP16 poison (no decode)", false);
    }

    std::printf(fails ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    return fails ? 1 : 0;
}
