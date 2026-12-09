# Integration playbook — replacing a DX11 game's TAA with DLSS (or FSR 3.1)

Verified in game on Assassin's Creed Origins (three hosts), Odyssey and Ghost Recon Wildlands. Code
to read beside this file:
- Luma Framework (public): a game module's `main.cpp`, `Source/Core/dlss/DLSS.cpp`, `Source/Core/fsr/FSR.cpp`,
  `Source/Core/includes/super_resolution.h`.
- Native ReShade add-on: this repository's `src/` (`capture.cpp`, `dlss.cpp`, `interception.cpp`) - the
  Wildlands integration, the same design as the Origins one.
- Luma reference modules: Dishonored 2 (minimal deferred-context swap), FFXV (MV-decode CS),
  Metal Gear Solid 4 and Just Cause 3 (the framework's current style).

## Contents
1. Recon · 2. Replacing the TAA draw · 3. Inputs · 4. Upscaling · 5. Performance · 6. HDR ·
7. Ship · 8. FSR 3.1 through Luma · 9. Host notes (Luma, native ReShade) · 10. A game without TAA
(D3D12, FH2)

## §1 Recon

1. **Shader bytecode first.** If the game ships plain DXBC (a container DLL, loose `.cso`, a
   plainly packed archive), extract and CRC-32 it offline (`tools-reference.md` §1). Otherwise
   capture a trace (Luma: Development build → Captured Commands → Dump Trace) on a gameplay frame.
2. **Shortlist the TAA:** a full-screen draw sampling current colour, a history texture, motion
   and depth, usually among the last full-screen passes before post/UI.
3. **Disassemble it** (`fxc /dumpbin /Fc`). The reflection names are the developers' own. ACO's TAA,
   `PS 0x067B4D18` (same in SDR and HDR):

   | slot | name | format | role |
   |---|---|---|---|
   | t86 | `TemporalAA_Color` | R8G8B8A8_UNORM (HDR: FP16 linear) | jittered colour |
   | t87 | `TemporalAA_Motion` | R8G8B8A8_UNORM | **packed** MVs |
   | t88 | `TemporalAA_Depth` | R32_FLOAT | linear view depth in metres, larger = farther (0.16-1200 m; sky 1200 or 59918) |
   | t89 | `TemporalAA_ResponsiveAA` | R8_UNORM | responsive mask |
   | t90/t91 | accumulation | | history, not needed |
   | CB5 | `TemporalAA_cbuffer` | | f[4..5] FullResSize, f[6..7] inv, f[8..9] LowResSize, f[10..11] inv, f[12..13] jitter (pixels), f[28..31] MaxViewDepthParams |

4. **Read the whole body.** What it holds that nothing else does: the MV decode arithmetic (copy it
   verbatim), the history fetch direction (`uv - mv` vs `uv + mv`: MV and jitter sign), the
   no-velocity branch (B28), the far-depth branch (B4), depth ordering, how many targets it writes.
5. **Write every fact down with the instruction it came from.** You will re-verify all of it in HDR.

## §2 Replacing the TAA draw (DLAA)

Intercept the draw by pixel-shader hash, capture, skip the draw, evaluate later, deliver.

**Context.** Engines record TAA on deferred contexts; NGX D3D11 evaluates on the immediate
context. Capture at the draw queues a pending evaluation; it runs when the immediate context
executes that command list (`execute_secondary_command_list` / Luma `OnExecuteSecondaryCommandList`).
`FinishCommandList` on a worker only re-keys the entry (deferred context → command list); flushing
there froze ACO. Wildlands runs its TAA on the immediate context and evaluates inline instead (then
B27 applies).

**Two capture laws.**
1. **Snapshot at the draw position, in the same command list:** `CopyResource` colour and depth into
   private textures; decode MVs with a compute dispatch at the same point (the dispatch is the MV
   snapshot). The camera cbuffers the far branch needs are bound only there; `Map(WRITE_DISCARD)` is
   versioned inside a deferred command list, so binding them to your CS reads this frame's values.
   Save and restore the compute stage around it (unbind the UAV before restoring).
2. **Evaluate in the same frame at the TAA's pipeline position.** Deferring to Present is a frame
   late and the delivery copy clobbers everything rendered after TAA (B2).

**Pipelined engines will** record frame N+1 before N executes (pending queue, max 3, aged out after
2 presents), overwrite single snapshots (ring of 3), rotate the TAA output through several textures
(ACO: 3-4; pair by texture identity at execute time). **Fail toward vanilla:** any missing binding ⇒
return without capturing ⇒ the game's TAA runs that frame.

**Delivery.** Output texture format copied from the TAA output's desc, never a constant (B26). On
ACO the delivery goes through one private texture the UI composite is redirected to, at every
resolution scale, because the engine skips its resolve on some cutscene frames (B24).

## §3 Inputs

Bring-up order: colour + depth + jitter with zero MVs (stable, ghosty), then real MVs, then the
mask; one test run each, each behind a live toggle.

**Jitter — three questions, in order.**
1. *Is it arriving?* D3D11 has exactly three ways to fill a cbuffer: `Map` on a DYNAMIC buffer
   (`map/unmap_buffer_region`), `UpdateSubresource` on a DEFAULT buffer (`update_buffer_region`,
   `update_buffer_region_command`), `CopySubresourceRegion` (`copy_buffer_region`). Watch all three,
   funnel them into one absorb function, count each route, and carry a liveness counter
   (`unresolved` = buffer found, never seen written). B31.
2. *Is the sign right?* Same decision as the MV sign (guide §3.7.3). B32.
3. *Is the pattern any good?* Log 16 consecutive frames; ACO is an 8-phase Halton(2,3) in pixels,
   Wildlands a 2-phase ±0.25.

Shadow rules (B5): never key on one buffer pointer (engines rename one buffer across unrelated data
and round-robin several for one logical cbuffer); keep a per-buffer-object table (ACO: 16 slots),
adopt buffers of the TAA cbuffer's byte width, validate the layout before accepting a write:

```cpp
// FullResSize x its inverse ~= 1 for both size pairs, |jitter| <= 8 px
auto rec_ok = [](float a, float inv) { return a > 8 && a < 20000 && fabsf(a * inv - 1.f) < 0.01f; };
return rec_ok(f[4], f[6]) && rec_ok(f[5], f[7]) && rec_ok(f[8], f[10]) && rec_ok(f[9], f[11])
    && fabsf(f[12]) <= 8.f && fabsf(f[13]) <= 8.f;
```

Read the shadow of the buffer actually bound at capture. Bound every copy from game memory by the
callback's own `size` (`UINT64_MAX` = whole buffer) and guard it (B38). A negative cache in the Map
hook keeps per-map descriptor queries off the hot path.

**Motion vectors.** ACO packs two 12-bit values into RGBA8: `X12 = (R8<<4)|(G8>>4)`,
`Y12 = ((G8&15)<<8)|B8`, `v = clamp(X12/2047 - 1, -1, 1)`, `motion_uv = sign(v)·v⁴·0.2`. Decode to
R16G16_FLOAT UV space in a CS (`Luma_ACO_ConvertMV_CS.hlsl`). Replicate the far-depth branch: when
depth ≥ `(f28-f29)/(f30-f31)` (= the frame's sky depth), reproject through the camera matrices
(clip at `zFrontBackValue.y` → view via `ClipXYZToViewPos` (CB1 rows 57-60) → world via viewToWorld
(CB1 rows 4-6) → previous clip via `worldViewProjPrevFrame` (CB3 rows 12-15)); `prev_w <= 0` ⇒ no
previous position (zero MV); any |mv| > 1 screen ⇒ zero (cuts). Reject non-finite values by exponent
bits. Keep a zero-MV fallback for frames before the CS compiles.

**Depth.** The TAA's own input. ACO's linear depth works for DLSS with `inverted_depth = false`;
converting it to a reversed-Z [0,1] device depth was measured *less* stable (methodology §16). FSR
is different (§8).

**Exposure** 1×1 R32F = 1.0 for post-tonemap input. **Mask** = the game's responsive-AA texture,
snapshotted; check what it marks before relying on it (B10). **Preset forwarding:** check the
render preset reaches the evaluate (ACO's dropdown was dead for weeks).

## §4 Upscaling (render < display)

**Step 0: measure the shape.** ACO at 70% reported FullResSize == LowResSize and NGX's HUD showed
`2408x1008 -> 2408x1008`: the whole frame renders reduced and one late pass stretches it. DLSS at
the TAA position is then DLAA at render res plus a cheap stretch (B8). Log render and output size at
the evaluate from day one.

**Step 1: find the consumer, and the search space is closed.** A copy cannot resize, so the stretch
is a draw or a dispatch. Scan for passes that sample a render-res texture onto a strictly larger
target, keyed by (shader hash, slot), once per key:
- require `src × 4 ≥ dst` on both axes (stale bindings of 4×4 LUTs and noise textures fill a naive
  scan; nothing upscales more than ~4× per axis);
- gate on the game actually rendering below display size; query the render target first; test
  "≤ 6 vertices, 1 instance" before SRV queries; cap probes per frame and findings in total;
- subscribe to `dispatch` only when the scan is on (subscription makes ReShade intercept it
  process-wide); make the scan state its own null; print the CRC-32 for extraction;
- cross-check each hit against the shader's reflection (stale slots produce phantom consumers).

ACO: the UI composite (`0x0E86EA53` SDR, `0x5410D34A` HDR) samples the TAA output (t87) once,
trilinear — that sample is the game's upscaler; t86 is the display-res UI. Wildlands: a 440-byte
copy shader `0xC07F32E0` samples colour and depth at the destination UV. A port's consumer may be a
different pass (Wildlands was).

**Step 2: take it over.**
- At the TAA position (below 100%): write the jittered colour into the TAA output instead of
  running TAA, so the post chain processes it; mark the entry "redirected".
- Evaluate late: at the execute that carries the consumer, copy the finished low-res frame into a
  private ring (≥3, B19) and evaluate render → display into your output.
- Redirect the consumer's scene SRV to your delivery texture (record-time rebind). Require a
  positive identification of the source (a texture you watched the TAA write); never relax it, or
  the redirect can hit the engine's final UI blit into the swapchain.
- Pairing invariants (B6): pair at execute time by texture identity; detect "is this the scene"
  against a history ring of distinct TAA outputs; Present leaves upscale entries alone (a ready one
  at Present is next frame's, waiting); age out orphans after 2 presents.
- Gate everything on the hashes: hash gone after a patch ⇒ DLAA at render res; at 100% nothing
  engages.

**Step 3: mip bias.** `log2(render/output) - 1` (Luma `SR::GetMipLODBias`), applied through the
sampler-creation hook registered unconditionally at load (gating it on a late flag left it inert:
`registered_samplers=0`). Textures only; it does nothing for particles.

## §5 Performance (CPU-bound)

1. **The DLSS on-screen indicator must be off** (`ShowDlssIndicator` = 0). On native D3D11 it adds
   1-6 ms of CPU per evaluate, scaling with scene weight (B11). With it off the Luma port measured
   0.06-0.10 ms per evaluate.
2. **Framework per-draw handlers** cost ACO 15-20% CPU-bound fps on Luma with SR off (B12). ReShade's
   event emission was free (empty handlers kept fps); Luma core's handler bodies were the cost. Fix:
   compile core's draw handlers out and register lean game handlers (hash check + dispatch,
   0.01 ms/frame). Ordering trap: handlers registered in the module's `OnLoad` run **before** core's
   on shared events and see the previous event's derived state; draw-time reads are safe,
   bind-time reads are not. (Upstream Luma now has `draw_callbacks_by_shader_hashes`.)
3. Measure with a frame budget, not a timer around one call (methodology §27).

Baseline: Luma + lean handlers + SR None ≈ no mod (122 vs 121 fps).

## §6 HDR

Detect at swapchain init from the back-buffer format (`R16G16B16A16_FLOAT` ⇒ HDR). Re-trace in HDR
with SR forced off. ACO's diff, the template of what to check:
- TAA hash unchanged; t86 became FP16 **linear** ⇒ `hdr = true`; depth/motion/mask unchanged.
- Private textures inherit formats from their sources (ACO needed zero HDR code because of this).
- The composite is a **different hash** in HDR (it bakes the output encoding); same slots.
- Sharpening needs a paper-white scale in HDR.
- DXVK presentation: `dxvk-vulkan.md` §6; test HDR only in a configuration that can display it (B13).

## §7 Ship

- One publishing build in the game folder; the build stamp in the log; deploy by script with hash
  verification; a rollback copy until the next phase settles (B16 for the three places a build lives).
- Strip diagnostics with a compile-time switch and verify by scanning the binary; keep rate-limited
  anomaly warnings (jitter fallback, starved consumer, stale drop) and one instrument for slow
  failures (methodology §11).
- Sharpness: NGX's own is deprecated (no-op on transformer presets). Run RCAS on the output with
  copy-back; it covers DLAA and upscaling alike (Luma: `Includes/RCAS.hlsl`).
- Expose the preset; K is the sane default (sharp, smears on pans), F is the clean cheaper
  alternative, L/M are clean and cost ~50% fps at DLAA on Ampere (methodology §16).

## §8 FSR 3.1 upscaling through Luma (VERIFIED 2026-10-06/07, Luma ACO port)

Luma ships FSR 3.1.2 upscaling on DX11: the FidelityFX DX11 backend is statically linked
(`ffx_backend_dx11_x64.lib`, `ffx_fsr3upscaler_x64.lib`), opt-in with `<UseLumaFSR>true</UseLumaFSR>`
in the game's vcxproj (defines `ENABLE_FIDELITY_SK=1`). No wrapper, no DLL, no D3D12.

- **Feature level 11.1 is required** (the FFX DX11 passes bind more than 8 UAVs). The core raises
  11.0 devices to 11.1 when FSR is compiled in, and `FSR::Init` refuses 11.0. The DLSS slowdown first
  blamed on 11.1 was the indicator (B11; 11.0 with the indicator on was just as slow). DLSS at 11.1
  with the indicator off is not yet measured — HYPOTHESIS: no cost.
- **FSR wants device depth, not linear depth.** It rebuilds view depth as `e / (d − c)` from the
  camera planes. From a linear depth `z` write an infinite reversed-Z device depth `N / z` (z ≤ N ⇒
  1.0) and tell FSR near = N with `inverted_depth` (Luma sets `DEPTH_INVERTED | DEPTH_INFINITE`).
  The ACO module writes it from the MV-decode CS into a UAV-capable depth snapshot, only when FSR is
  the active type. FSR 3.1 works in metres internally (`viewSpaceToMetersFactor`, Luma passes 1):
  feed metres. FSR's debug checker warns below a near of 0.075; any N works if both sides agree.
- **FOV:** FSR uses `cameraFovAngleVertical` only for the disocclusion threshold; an estimate works.
- Jitter and MV scale pass through unchanged from the DLSS settings (FSR and DLSS share the
  conventions). Sharpening is off unless `user_sharpness >= 0`.
- OPEN: distant detail "pops in" with a slow flicker under FSR at 50% on ACO; live toggles (flat
  depth, negated jitter, +1 mip bias) are in the Luma module awaiting a run.

## §9 Host notes

**Luma Framework.** Game modules subclass `Game` (`OnLoad`, `OnInit`, `OnCreateDevice`,
`OnInitSwapchain`, `OnPresent`, `CleanExtraSRResources`, `OnDestroyDeviceData`, `DrawImGuiSettings`,
`PrintImGuiInfo`); per-device state in a `GameDeviceData` subclass, freed in `OnDestroyDeviceData`.
`OnInit` runs after core registers its `create_device` callback, so a module can post-process the
feature level there. `CleanExtraSRResources` must free every private texture and cache. Probe devices
(WARP, D3D10, feature-level enumeration) are created and destroyed at boot: never run expensive init
for them. Luma upstream asks for no core edits unless proven necessary, as a separate commit.

**Native ReShade add-on.** `device->get_native()` returns the real device. Register every event
your design needs at load; ReShade dispatches `create_device` callbacks in registration order and
ORs their results. An add-on can be loaded and unloaded several times per launch (keep session
truncation decisions out of static flags). `CHECK_GRAPHICS_API_COMPATIBILITY`-style filters must
enforce, not just log (B25).

## §10 A game without TAA (VERIFIED in game 2026-11-27, Forza Horizon 2 under Azimuth, D3D12)

FH2 (the Xbox One build, translated to D3D12 by Azimuth) has no TAA: no jitter, no full-resolution motion
vectors, no history pass to replace. Its first build ran "much better than the other DLAA mod" (which
evaluated at the resolve). What made it work:

- **An insertion point after the game's own velocity pass.** FH2 computes per-pixel motion for its
  motion blur (half resolution, from depth, a per-object-class reprojection matrix indexed by the stencil
  plane). Evaluate *after* it on the resolved linear scene; a DLAA at the resolve (the earlier community
  mods) can only feed the previous frame's vectors. Identify passes by the pixel shader's DXBC digest
  (bytes 4..19), from `init_pipeline`.
- **Motion vectors: replay the velocity pass at full resolution.** A variant PSO of the game's velocity
  pipeline (same root signature, so it runs under the game's own bindings) with our pixel shader: the
  game's reprojection read off its disassembly, one exact pixel instead of its 2x2 gather, no length clamp,
  UV prev − cur, drawn into our R16G16_FLOAT target **through the jittered viewport** (B49).
  `InMVScale` = render size; **MVLowRes set** (B50).
- **Jitter: offset the viewport** (`TopLeft += j`) of every draw whose depth target is the scene's
  depth-stencil at scene size (shadow maps, probes and mirror cameras have other targets or sizes), from
  `bind_viewports` and `bind_render_targets_and_depth_stencil`; Halton(2,3), 16 phases; report +j (the
  image moves by +j, the same direction system as the vectors). Fill the far row / column a negative
  offset leaves undrawn (B48). Start jittering only after DLSS ran the previous frame.
- **NGX D3D12 on the game's command list:** it records in order, so the resolved colour and depth can be
  handed over in place (no B1/B19 snapshot); deliver by copying the output back into the scene colour.
  NGX clobbers the list's state: restore descriptor heaps (look the tables' heaps up from their GPU
  handles), graphics descriptor tables (a heap change undefines them), the compute root signature and
  parameters, PSO, render targets, viewports and scissors; then a draw under the game's state in the
  harness proves the restore (D3D12 debug layer).
- **Depth order from the scene depth-stencil's clear value** (0 = reversed Z). **Exposure:**
  AutoExposure on the linear pre-exposure scene. **Pause / menus:** when the velocity pass stops, evaluate
  at the resolve with zero vectors (history kept). **LOD bias** in `init_sampler` (B51).
- **Instruments that settled its artifacts:** an F8 capture in the player's run (three consecutive frames
  of colour, depth, vectors, stencil and DLSS's output read back four frames later, with jitter and flags
  in a JSON) analysed offline (methodology §35), and an offline harness on WARP that runs the game's own
  dumped pixel shaders under the add-on, with an analytic scene whose motion depends on position
  (methodology §34).
