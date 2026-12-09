# Superseded beliefs

What this skill once said, why it was believed, and the evidence that killed it. Check here before
re-proposing an idea; the main files state only the current truth.

| belief | held | killed by |
|---|---|---|
| NGX's D3D11 evaluate does a structural CPU↔GPU rendezvous (1.2-6 ms, ~35% fps CPU-bound); unfixable on native D3D11 (B11) | 2026-07 → 2026-10-07 | Luma ACO runs F7/F8: the cost was NVIDIA's on-screen DLSS indicator; off = 0.06-0.10 ms. Every earlier measurement very likely had it on (one DXVK note says the overlay was visible) |
| NGX on D3D12 would avoid B11 because its evaluate is record-only | 2026-07 → 2026-09-04 | a D3D12 prototype: seam 6.27 ms vs 5.83 ms on D3D11 (indicator state unrecorded) |
| B11 is "the render thread's first submission of the frame blocking against the queued-frame limit"; ask who calls submit | 2026-09-04 → 2026-10-07 | an interpretation fitted to indicator-on numbers; see the first row |
| the fix for B11 is NGX's Vulkan backend on DXVK | 2026-07 → 2026-09-04 → 2026-10-07 | the safe Vulkan path paid ~5.4 ms too (a DXVK CS drain); the async bridge removed that; on native D3D11 there was nothing to fix once the indicator was off |
| NGX D3D11 "drains the render queue", so Reflex has nothing to do on D3D11 stacks (`reflex-injection` R11) | 2026-08 → 2026-10-07 | same indicator finding; unmeasured with it off |
| the Luma port's fast evaluate came from core's `SetMaximumFrameLatency(1)` | 2026-10-05 → 2026-10-06 | run L3: 1 vs 3 changed nothing (and the lever was inert on a waitable swapchain nobody waited on) |
| FSR's feature-level bump (11.0 → 11.1) made DLSS slow | 2026-10-06 → 2026-10-07 | run F2: 11.0 with the indicator on was just as slow |
| a UAV-capable depth input made NGX sync | 2026-10-07 | run F3: the plain depth path was just as slow |
| hand-rolled mip-bias ramp `-3*(1 - clamp(r/o, .5, 1))` (0 at DLAA) | about a year → 2026-08-08 | NVIDIA's `log2(r/o) - 1`; the ramp under-biased everywhere and pinned below 50% |
| the border smear on pans is history starvation; a guard band or starved-set repair fixes it | 2026-08-05 → 2026-09-04 | F/L see the identical starved set and do not smear; starved pixels are depleted in the artifact; the repair (96-99% over 17.8%) did nothing |
| the preset axis is CNN vs transformer; no need to sweep J/L/M | → 2026-08-06 | L (transformer) is clean; the axis is model generation |
| blocky transparents = a half-resolution transparency buffer | → 2026-09-03 | half-render-size × 4x MSAA = one sample per render pixel, de-interleaved; per-draw shading rate is the cause (B35) |
| B35's fix would be a replacement resolve that interpolates equal-sample texels | 2026-09-03 → 2026-11-13 | never built: the game ships the per-sample permutation of the same material; rebuilding it from the per-texel one is exact (token-identical) and also restores the mip bias the resolve could not |
| soft transparents under DLSS are only B10's missing motion vectors; nothing to do on K | 2026-08 → 2026-11-13 | the transparency pass was unjittered (B43); harness: jitter + B35's fix -43% smoke error still, -42% panning (animated effects stay bounded by B10) |
| feeding DLSS a correct reversed-Z [0,1] device depth beats the game's linear depth | 2026-08 | measured less stable on ACO; linear depth stays |
| "DXVK 3.0.1 is 27% faster" | 2026-07 | a different benchmark area |
| dxvk#5356 excludes DXVK 2.6-2.7 on ACO | 2026-07 | it was an AMD-driver bug; vanilla 2.7.1 is clean on NVIDIA; the shim is the blocker |
| "set G-Sync to Fullscreen and Windowed" gives VRR on native Vulkan present | 2026-08-07 → 2026-08-26 | VRR needs independent flip; native Vulkan WSI lands in composed flip |
| the jitter sign does not measurably matter on a 2-phase pattern | 2026-08 | a too-fast sweep (seconds per setting); minutes per setting found B32 |
| the B25 hazard was armed on the developer's machine (device counts) | 2026-08 | creating a device is not creating a sampler; the census read 1 |
| DXVK 2.5.3 is the only DXVK that runs the modded stack; 2.7+/3.0 crash in "NGX × DXVK interop" or the shim | 2026-07 → 2026-11-08 | B39: DXVK ≥ 2.7's `GetVulkanImageInfo` locks the image through `GetDevice`, which ReShade hooks; reproduced headless on DXVK 3.1.1 and guarded (2.6.2's July crash stays OPEN) |
| "Prefer layered on DXGI swapchain" is part of the ACO DXVK stack and the first fix for blown-out HDR | 2026-10-16 → 2026-11-08 | the HDR came from Windows HDR being OFF while DXVK claimed HDR (B40); the present method is the player's setting and does not apply to a fork's native DXGI presenter |
| on DXVK's Vulkan present the HDR picture is broken because Windows HDR was OFF while DXVK claimed HDR10 (B40), fixed by a launch guard | 2026-11-08 → 2026-11-09 | a run with Windows HDR ON from launch still had wrong HDR; Windows switches to HDR with the game; the guard only removed HDR from SDR-desktop launches and was taken out |
| on DXVK 3.x the descriptor heap is on by default on NVIDIA ≥ 595.84 and NGX coexists with it | 2026-11-08 → 2026-11-08 | true only for CUDA work DXVK records itself; NGX recorded in a mod's own command buffer reads DXVK's heap (B41) |
| a game without TAA has no jitter, no motion vectors and no insertion point, so DLSS needs one first (session start) | → 2026-11-27 | FH2's first build: viewport jitter + a full-resolution replay of the motion-blur velocity pass + an evaluate after it ran "much better than the other DLAA mod" (integration §10) |
| MVLowRes does not matter at DLAA because render == display | → 2026-11-27 | it also tells NGX whether to dilate: without it, undilated render-res vectors are taken as pre-dilated (B50) |
