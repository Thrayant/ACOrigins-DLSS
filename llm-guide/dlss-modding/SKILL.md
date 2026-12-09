---
name: dlss-modding
description: Retrofitting NVIDIA DLSS Super Resolution (DLAA and upscaling) into DX11 or D3D12 games that never shipped it, by replacing the game's TAA (or, with no TAA, adding jitter and motion vectors) from a ReShade add-on, a Luma Framework game module, or DXVK with NGX's Vulkan backend; also FSR 3.1 through Luma. Use when adding DLSS or FSR to a game, porting an integration, or debugging DLSS ghosting, smear, wobble, flicker, edge bands, blur, black screens, blocky transparents, fps loss, mod crashes, or DLSS with HDR, DXVK, exclusive fullscreen or G-Sync. Distilled from Assassin's Creed Origins, Odyssey, Ghost Recon Wildlands and Forza Horizon 2.
---

# DLSS Super Resolution modding

DLSS replaces a game's TAA resolve: you find the TAA pass, hand NGX the same inputs the TAA reads,
skip the draw and deliver NGX's output where the TAA output would have gone. The work is mostly
recon and lifetime discipline; the failures are silent pictures, not errors.

**Scope.** DLSS SR (DLAA + upscaling) and FSR 3.1 SR through Luma. Frame generation (DLSS-G,
FSR FG) and Reflex injection are out of scope here.

## Where these lessons come from

| game | host | notes |
|---|---|---|
| Assassin's Creed Origins | native D3D11, ReShade add-on, NGX D3D11; also a Luma Framework module and a DXVK build with NGX Vulkan | the most hardened integration: deferred-context TAA, packed motion vectors, PQ HDR. **Its full source is the repository this guide ships in** (`src/`, `docs/ARCHITECTURE.md`) |
| Assassin's Creed Odyssey | native D3D11, a port of the Origins mod | same engine family |
| Ghost Recon Wildlands | native D3D11 and DXVK, ReShade add-on | a different engine generation; the port that taught methodology §21; source at github.com/Thrayant/Wildlands-DLSS |
| Forza Horizon 2 (PC port) | D3D12, ReShade add-on, NGX D3D12; **a game with no TAA** | integration §10 |

## Standing warnings

1. **A wrong input never errors; the artifact names the input.** Wobble = jitter, ghosting =
   motion vectors, flat/wrong-coloured bands = mask or clobbered colour, flicker = staleness or
   pairing. Use the contract table below as the diagnostic instrument.
2. **Turn NVIDIA's on-screen DLSS indicator off before measuring any CPU cost.**
   `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` `ShowDlssIndicator`: on, the native D3D11
   evaluate costs 1-6 ms of CPU per frame (73-80 fps in ACO's CPU-bound city); off, 0.06-0.10 ms
   (90-95 fps). It was mistaken for a structural NGX tax for two months (B11).
3. **Snapshot every input into your own textures at the draw position; never hand NGX a live game
   texture.** Engines recycle resources, and NGX D3D11 reads its inputs out of order with the
   command stream (B1, B19). (NGX D3D12 recorded on the game's own list reads in order: integration §10.)
4. **Read the replaced pass's whole disassembly before writing code, and on a port re-derive every
   constant.** Six of the seven facts a port inherits fail in silence (methodology §21).
5. **Verify the experiment ran before theorising:** the build stamp in the log names the binary,
   the setting is logged as on, the game was closed when you deployed (methodology §3, B16).

## Session start

- **Continuing an integration:** read the project's `CLAUDE.md` and `docs/ROADMAP.md`, then the
  log's build-stamp line. The ROADMAP's dead hypotheses are not to be retried without new evidence.
- **New game:** recon before code. (1) DX11 or D3D12? (Luma and the ACO/Wildlands hosts are
  DX11-only; D3D12 = a ReShade add-on with NGX D3D12, FH2.) (2) Does it have TAA? Without one, look for
  a per-pixel velocity pass (motion blur): viewport jitter + a full-res replay of that pass + an evaluate
  after it (integration §10). (3) Does it render below display
  resolution with a late stretch (ACO), or upscale in its TAA? (4) Are its shaders plain DXBC in a
  container DLL or loose files? Then Phase 0 is offline (`tools-reference.md`, first section).
  (5) Closest existing module: Dishonored 2 (minimal deferred-context TAA swap), FFXV (MV-decode
  CS), ACO (everything hardened). (6) Ask: SDR or HDR, which host, which GPU.
- **Porting to "the same engine":** read methodology §21 first, then do the full recon anyway.
- **A reported symptom:** triage table below, then `bug-catalog.md`. Check the symptom is the mod's
  at all: B24 (the engine skips its own resolve), B25 (another module's device), B33 (the driver),
  B40 (the Vulkan presentation, not the machine's HDR switch - see its status line). Read the machine settings it depends on — read-only; they are
  the player's, never a deploy's to change.

## The input contract

| input | requirement | wrong ⇒ |
|---|---|---|
| colour | pre-TAA, jittered, this frame; a private snapshot | post-TAA: double filtering, smear |
| motion vectors | whole-frame, previous − current in pixels via `mvs_x/y_scale`; render-res vectors need **MVLowRes** (DLSS dilates them) | ghosting; inverted = backwards smear; movers fine but world smears = **B28** (movers-only velocity buffer); thin objects ghost = no MVLowRes (**B50**); computed from depth at the pixel centre under jitter = **B49** |
| depth | the TAA's own depth; `inverted_depth` matches its order; typed | patchy dragging at silhouettes; typeless = B29 |
| jitter | this frame's offset in render pixels, **same direction system as the MVs** (guide §3.7.3) | wobble; in motion only = sign (**B32**); no artifact, just soft = never arrived (**B31**); added by viewport offset: the far row/column goes undrawn (**B48**) |
| exposure | 1×1 R32F, 1.0 for post-tonemap input in LDR mode; an SDR game with dark scenes: IsHDR on the same values + exposure = 1 / mean display luma per frame (**B52**) | brightness flicker; K smears moving light at night (**B52**) |
| bias mask | optional; consumed by CNN presets (F) only | see methodology §16 |
| reset | `InReset` on cuts and loading screens | ghost on the first frames after a cut (**B34**) |

Conventions that are routinely wrong:
- `hdr` means "input colour is linear". The format alone does not say: 8-bit post-tonemap ⇒ false,
  FP16 scRGB ⇒ true, but an HDR game can store PQ in 8-bit AND in FP16 (ACO does both, B44). Read the
  encoding off the pass that consumes the colour (the composite's disassembly), not the format.
- If the TAA fetches history at `uv - mv`, pass `mvs_x/y_scale = -render_width/-render_height` and
  the jitter as stored. If it fetches at `uv + mv`, flip **both** the MV scale and the jitter.
  `-1/-1` scales are almost always a bug.
- The TAA's jitter field may not be what the projection did (B53: 2x off below 100% on Wildlands): read the
  projection's jitter terms from an input capture and check at a second render scale.
- Jitter units: the game's un-jitter expression decides (`uv * size - jitter` = pixels). |jitter|
  must stay within ~0.5 px. Log 16 consecutive frames to see the pattern; never one sample per
  interval (methodology §23a). A 2-phase pattern (Wildlands) caps reconstruction; say so to users.
- "Sharper" is not "more detail": a jitter stuck at (0,0) looks sharp and antialiases less.
- Mip LOD bias: `log2(render/output) - 1` (NVIDIA guide §3.5 and AMD alike; −2.0 at 50%, −1.0 at
  DLAA). Ease toward `log2(render/output)` where textures shimmer.

## Phases (each gates the next)

0. **Recon.** Find the TAA pass, dump it, read the whole disassembly: history fetch direction (MV
   sign), the no-velocity branch (B28), the far-depth branch (B4), depth ordering, output count.
   `integration.md` §1.
1. **Replace the TAA draw at native resolution (DLAA).** Snapshot inputs, skip the draw, evaluate
   on the immediate context at the TAA's pipeline position, deliver into the TAA output.
   `integration.md` §2.
2. **Wire inputs one at a time,** each behind a live toggle: colour + depth + jitter with zero MVs
   (stable, ghosty), then real MVs, then the mask. `integration.md` §3.
3. **Upscaling.** Measure where render and display resolution diverge, find the pass that stretches
   the frame, take it over; pair by texture identity at execute time. `integration.md` §4, B6, B8.
4. **Performance.** Indicator off; then framework per-draw hooks (B12). `integration.md` §5.
5. **HDR.** Re-verify hashes, formats, linearity and the composite pass from an HDR trace.
   `integration.md` §6.
6. **Ship.** Strip with a compile-time switch, keep rate-limited anomaly warnings and one
   instrument for failures an acceptance run cannot reach (methodology §11).

## Triage

| symptom | cause | read |
|---|---|---|
| black screen with DLSS on | stale or recycled input resources | B1 |
| magenta/flat band on distant water, black loading screens | evaluate deferred to Present clobbers post-TAA rendering | B2 |
| ghosting on movers | zero/wrong MVs | B3 |
| K only ghosts behind things on pans in HDR; F/L clean (or L soft/off-exposure in HDR) | PQ colour given to DLSS as LDR, or as linear in FP16 | B44 |
| sky/far pixels smear on pans | MV texture invalid at far depth | B4 |
| wobble standing still | stale or garbage jitter shadow | B5 |
| wobble in motion only | jitter sign | B32 |
| soft, stable, "looks great" | jitter never arrived (UpdateSubresource cbuffer) | B31 |
| flicker below 100% only, pairing counters bad | evaluate/consumer mispairing | B6 |
| flicker + random-texture garbage below 100%, pairing healthy | live NGX input | B19 |
| flicker in cutscenes at 100% only, counters clean | engine skips its resolve on some frames | B24 |
| everything soft below 100% | DLSS ran at render res before a stretch | B8 |
| textures soft below 100% | no negative mip bias | B9 |
| blocky transparents, worse at low scale | per-draw shading rate in an MSAA de-interleave | B35 |
| fire/particles ghost | transparents carry no MVs; the game's mask may not mark them | B10 |
| vignette, sky moiré | preset artifact class | B7 |
| border band smears on pans (K/J) | a screen-fixed effect in the input first (B42), then the preset | B42, B36 |
| K/J smear on ground while panning, sky clean, bands on both sides | screen-fixed effect (vignette) in DLSS's input | B42 |
| K: a car's shadow / tail-light glow trails behind it at night (SDR); vanilla TAA clean | dark LDR input: too little contrast for K to reject light that moves over a static surface | B52 |
| flickering band at the bottom (or right) edge in motion, gone with jitter off; viewport jitter | the far row/column is undrawn on negative offsets; motion blur smears it | B48 |
| shimmer where the view expands fast (road under the car), jitter on only; MVs reconstructed from depth | the reconstruction used the pixel centre, not the jittered sample | B49 |
| aerial / needles ghost: a faded copy one frame's motion away, their MVs correct | MVLowRes missing: DLSS did not dilate | B50 |
| D3D12 add-on: "CBV not bound" / every pass loses bindings after adding a LOD bias | ReShade rebuilt root signatures from static samplers | B51 |
| perfect counters, unchanged picture | `CopyResource` format mismatch, or copying into a bound RT | B26, B27 |
| picture frozen on frame one, HUD live | deferred-context latch on an immediate-context pass | B30 |
| ghost for a frame after loading screens | `InReset` never set | B34 |
| big CPU-bound fps loss, evaluate 1-6 ms | DLSS indicator on; then framework hooks | B11, B12 |
| crash at launch / enabling in a menu, different addresses per report | file-static "current device" pointer | B25 |
| crash after ~an hour, page-aligned READ address, same offset | fixed-size copy over-reads a smaller write | B38 |
| crash or fault at NGX feature creation after Init succeeded | capability block passed as the feature block | B21 |
| DXVK: crash at DLSS enable / DLSS greyed out | five causes / nvapi basename race | B14, B15 |
| DXVK: black screen, zero presents, layered present method | driver deadlock, not your mod | B33 |
| game "crashes" on a settings change, no crash record, no exception | its restart prompt answered yes; ask what was on screen | B46 |
| the game stops launching after the mod patches one of the game's own imports (IAT) | some executables verify their own image; leave the game's module alone and intercept at the API level | B47 |
| DXVK ≥ 2.7 / 3.x under ReShade: game gone silently, log stops at the first VkImage lookup | `GetVulkanImageInfo` × ReShade's GetDevice hook | B39 |
| HDR dark / blown out whatever DLSS and the scale do (DXVK) | OPEN: NVIDIA's Vulkan presentation of FP16 scRGB (native DXGI right); NOT Windows HDR off | B40 (status line) |
| DXVK 3.x: black screen / GPU fault (nvlddmkm 153, device lost) right after DLSS's first frame; offline DLSS output all black | NGX in your own command buffer reads DXVK's descriptor heap | B41 |
| DXVK fork with a native DXGI presenter: frame generation or a present hook never runs | native DXGI presenter, no VkSwapchain | `dxvk-vulkan.md` §12 |
| "the fix didn't work" | stale binary, untaken copy, stale release package | B16 |
| checker/sizzle at low render scale, checker rows settle into a still sky; milder at DLAA | the TAA's jitter field ≠ the projection's jitter below 100% | B53 |
| grass/hair/vehicles shimmer at every scale, static geometry calm | mover vectors carry the jitter (a term for the game's own resolve) | B54 |
| streak rows settle into a still bright sky after motion, preset K, IsHDR + exposure | exposure lifts the sky above 1.0 | B55 |
| "make DLSS lighter" / cost per preset / rewrite DLSS like FSR 4 overrides | measured costs; not rewritable | B45 |
| "hang" | classify it first: a GPU device loss looks identical | methodology §18 |
| a tester says "can't really tell" | absent instrument; make the variable hot-swappable | methodology §16 |

## File map

| file | read it when |
|---|---|
| `references/integration.md` | doing the integration: recon, TAA replacement, inputs, upscaling takeover, performance, HDR, ship; FSR 3.1 through Luma (§8); a game without TAA on D3D12 (§10) |
| `references/bug-catalog.md` | any symptom: B1-B55, symptom → cause → fix → verify |
| `references/methodology.md` | designing a run, reading logs, porting (§21), crashes you cannot reproduce (§20), instruments that lie (§17, §22, §27-§28), harness scenes (§34), in-game input capture (§35), replaying a capture through NGX (§36) |
| `references/dxvk-vulkan.md` | the game runs on DXVK: load chain, vulkan-1 shim, NGX Vulkan backend, async submit, FSE/VRR/HDR trade, DXVK 3.1 changes, forks with a native DXGI presenter (§12) |
| `references/tools-reference.md` | concrete commands: shader extraction, disassembly, DLL forensics, builds, crash/hang capture, the DLSS SDK docs |
| `references/superseded.md` | before re-proposing an idea: what was believed, and the evidence that killed it |

**Marking:** VERIFIED = measured (date, game, build); HYPOTHESIS = reasoned, not run.
