# DLSS SR bug catalogue — B1-B55

Every entry was hit and root-caused on a shipped integration (ACO unless stated). Numbers are never
reused. Format: **Symptom · Cause · Found by · Fix · Verify.** The physics (resource reuse,
pipelined recording, loader races, colour-space chains) are engine-independent: expect these bugs in
other costumes. If nothing matches, start a hypothesis ledger (methodology §7).

## Contents
B1-B10 image · B11-B12 performance · B13 HDR on DXVK · B14-B18 DXVK and environment · B19-B24
delivery and pairing · B25, B38 crashes · B26-B32 silent ports · B33 driver deadlock · B34 reset ·
B35-B37 transparents and the edge smear · B39 DXVK ≥ 2.7 × ReShade crash · B40 HDR on an SDR desktop · B41 DXVK 3.x descriptor heap × NGX ·
B42 a screen-fixed vignette in the input · B43 an unjittered transparency pass · B44 PQ as LDR ·
B45 "make DLSS lighter" · B46 the restart prompt · B47 don't patch the game's executable · B48-B51 a game with no
TAA (FH2, D3D12): viewport jitter's undrawn edge, the replay position, MVLowRes, ReShade's static samplers ·
B52 dark SDR input: K smears light that moves over a static surface · B53-B54 jitter in the wrong place ·
B55 an exposure that lifts bright skies above 1.0

---

## B1 — Black screen with DLSS on
- **Cause:** inputs captured as raw pointers at the TAA draw and read later; the engine had recycled
  them. Severity varied with scene load (reuse pressure).
- **Fix:** snapshot colour/depth/mask into private textures at the draw position, in the same command
  list. No exceptions on native D3D11: NGX reads inputs out of order with the stream (B19).
- **Verify:** stable through loading screens and heavy scenes.

## B2 — Magenta band on distant water + black loading screens + tree shimmer (one bug)
- **Cause:** evaluate deferred to Present, one frame late; the delivery copy clobbered everything the
  game drew into the TAA output after the TAA (distant water, post chain).
- **Found by:** comparing with Dishonored 2, which evaluates inline: the delta was *when*, not *what*.
- **Fix:** evaluate at the next immediate-context `ExecuteCommandList` after the TAA's list; never
  flush inside a worker's `FinishCommandList` (froze the game).

## B3 — Ghosting on anything moving
- **Cause:** zero, stale or mis-scaled MVs. **Fix:** decode the real MV texture (arithmetic verbatim
  from the TAA); `uv - mv` history ⇒ `mvs_x/y_scale = -render_w/-render_h`.

## B4 — Sky and far geometry smear on pans
- **Cause:** the MV texture is invalid past the TAA's far-depth threshold; the TAA camera-reprojects
  there instead. Predicted from the disassembly before it was seen.
- **Fix:** replicate the branch in the decode CS, dispatched at the TAA draw on the game's own
  context where the camera cbuffers are bound (integration §2-§3). Easiest part of an ACO-class
  decode to miss: a derivation only answers the questions you asked; read a reference for its cases.

## B5 — Wobble while standing still ("parts of the screen trying to move")
- **Cause, two stages:** (1) the shadow accepted every write to a buffer object the engine renames
  across unrelated data ⇒ denormal garbage as jitter; (2) keyed on one pointer while the engine
  round-robins several buffers ⇒ jitter stale for 4-8 frames.
- **Found by:** logging the jitter *value* per frame; counters ("60 captures/s") looked healthy.
- **Fix:** layout fingerprint + per-buffer-object shadow table (integration §3).
- **Verify:** jitter changes every frame through its sequence; "jitter fallback" silent.

## B6 — Flicker / HUD blink below 100% only
- **Cause:** the late evaluate paired with the wrong frame's consumer. Dead designs: single pending
  slot, claim by record order, evaluate leftovers at Present, drop leftovers at Present, newest-ready
  at execute, ping-pong theory. Key fact: frame N+1's TAA routinely executes before frame N presents.
- **Fix:** the pairing invariants in integration §4 Step 2.
- **Verify:** captures : consumers : executes = 1 : 1 : 1 per frame, dropped 0 (menus legitimately skip
  composites).

## B7 — Vignette edge darkening; moiré on dithered sky gradients
- **Cause:** transformer-preset artifact classes, not the integration. Found by A/B-ing the preset.
- **Fix:** expose the preset (and check it is forwarded). NGX sharpness is a no-op on transformers;
  use your own RCAS.

## B8 — Everything soft below 100%
- **Cause:** the whole frame renders reduced and a late pass stretches it; DLSS at the TAA was
  render-res DLAA. Found by logging dimensions (`2408x1008 -> 2408x1008`).
- **Fix:** take over the real upscale pass (integration §4). **Verify:** NGX HUD shows render → display.

## B9 — Textures soft below 100% after B8
- **Cause:** no negative mip bias; also the bias hook registered too late (`registered_samplers=0`).
- **Fix:** `log2(render/output) - 1` (NVIDIA and AMD), hook registered at load. The earlier
  hand-rolled ramp under-biased (superseded.md).

## B10 — Fire, smoke and particles ghost
- **Cause:** transparents carry no MVs. The bias-mask mitigation was run to a verdict: the mask
  arrives, preset F consumes it, toggling it changes nothing — ACO's responsive-AA mask does not mark
  its fire (it did fix the sea band). Per effect, not per game.
- **Fix:** none cheap. A self-built transparency mask is large and uncertain; with FSR FG on, half the
  frames ghost anyway. Document as a limitation. Do not confuse with B35 (blocky, not ghosted).

## B11 — Big fps loss only when CPU-bound; NGX evaluate 1-6 ms
- **Cause (VERIFIED 2026-10-07):** NVIDIA's on-screen DLSS indicator
  (`HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` `ShowDlssIndicator`). Luma ACO port, native D3D11,
  Ampere GPU, DLSS 310.9.1, preset K, 50% render scale: on = evaluate 1.1 ms at a 160 fps cap and
  4.9-5.7 ms in the CPU-bound city, 73-80 fps; off = 0.06-0.10 ms, 90-95 fps. Same build, same spot, ten
  minutes apart; the off numbers match three earlier sessions. The cost scales with scene weight because the
  indicator waits on the GPU.
- **Found by:** the tester, after eight runs had ruled out feature level, input bind flags, FSR in the
  build, driver, DLL, GPU clocks, presentation, RTSS and threaded optimization. The fast and slow
  sessions differed only in this registry value; the key's last-write time dated the change.
- **Fix:** keep it off for measurement and play; log its value at startup.
- **Verify:** evaluate ≤ 0.2 ms flat across scenes.
- Earlier explanations (a structural NGX sync, "first submission blocks", "unfixable on D3D11",
  "port to D3D12/Vulkan") were fitted to indicator-on data: `superseded.md`. Independently true:
  DXVK's safe Vulkan submit path drains DXVK's CS thread (~5.4 ms) and the async-submit bridge removes
  it (`dxvk-vulkan.md` §2).

## B12 — The framework costs 15-20% CPU-bound fps with SR off (Luma)
- **Found by:** an A/B ladder (no mod / mod SR off / mod), then draw hooks registered with EMPTY
  handlers: fps stayed high ⇒ emission innocent, handler bodies guilty. The empty-handler probe is
  reusable everywhere.
- **Fix:** compile core's draw handlers out; lean game handlers (integration §5). Mind the ordering
  trap (module handlers run before core's).
- **The same class, a co-installed add-on — VERIFIED 2026-11-09 (ACO on DXVK 2.5.3, CPU-bound city):** DXVK
  alone 120+ fps; + our ReShade fork alone 120s; + RenoDX (Origins/Odyssey mod, 2026-07-14 build) 75-80. RenoDX's
  `mods::shader` (pipeline cloning, cbuffer injection) turns on per-draw and per-bind tracking (`utils::state`,
  `command_action`, `descriptor`, `pipeline_layout`) on all ten deferred-context threads, and its in-game "Off"
  keeps every hook. Our own DLSS add-on added only ~5 fps on top. **Rule:** before blaming your mod for a
  CPU-bound loss, walk the ladder with each co-installed add-on alone (ReShade alone first); the empty
  overlay of a UI-stripped ReShade fork with no add-ons is expected, not a failed load.
  **Fixed by a current RenoDX:** the 2026-11-09 nightly (`github.com/clshortfuse/renodx` releases,
  `nightly-YYYYMMDD`) runs at 120s in the same place. The game mod's own source had not changed since
  July (Nexus shows July); the cost was in RenoDX's shared framework, which nightlies rebuild every
  mod against. Check a RenoDX's build date before measuring anything CPU-bound.

## B13 — HDR blown out, crushed blacks, calibration sliders dead (DXVK)
- **Cause, three nested:** `dxgi.enableHDR` missing; the game never calls `SetColorSpace1` (native
  DXGI auto-negotiates, DXVK does not); and the HDR test runs had DLSS disabled, which disabled
  exclusive fullscreen, the only mode NVIDIA's Vulkan driver exposes HDR in. DXVK's `Presenter:`
  block (still `R8G8B8A8_UNORM / SRGB_NONLINEAR`) outranked every upstream success message.
- **Fix:** `dxvk-vulkan.md` §6. **Rule:** when a fix at layer N does not move the symptom, check that
  layer N+1 consumed it.

## B14 — DXVK: crash at DLSS enable — five causes with distinct log signatures
missing push_descriptor; NVX extensions dropped by DXVK 3.0; probe-device NGX churn (2/5 runs,
`nvcuda64.dll+off`); queue lock held across NGX Init (hang); DXVK 3.x interop heap corruption.
Table in `dxvk-vulkan.md` §4. Compare module+offset every time; never accept "same crash again".

## B15 — DXVK: DLSS greyed out
- **Cause:** NGX's GPU query answered by the real NVAPI; the app-local dxvk-nvapi lost the loader's
  basename race. nvngx log stops before "Loading NGXCubin kernels"; no dxvk-nvapi log at all.
- **Fix:** a dinput8 proxy that statically imports nvapi64.dll + `dxgi.hideNvidiaGpu = False`.

## B16 — "The fix didn't work" (it was never tested)
- **Causes seen:** the game was running during the copy; a paste silently failed (byte size gave it
  away); a post-build copy failed; `setx` not inherited by a running launcher; the **release
  package** never refreshed (a crash report arrived against the previous build) and was then copied
  back over the test folder, reverting the binary and the ini.
- **Fix:** a build stamp in every log's first lines; verify all three places a build lives (output,
  release package, game folder) by reading the marker out of each binary, never by timestamp; never
  copy the release package into the test folder; check a crash report's build line first.

## B17 — ~160 shader-creation errors and asserts per launch
ReShade probe devices (WARP, D3D10 with a null immediate context). Harmless; keep expensive init
lazy so probes cannot trigger it (B14 #3).

## B18 — Startup crash or "freeze" with overlays (DXVK)
- **Cause:** RTSS's implicit Vulkan layer faults inside the NVIDIA ICD in DXVK's instance.
- **Fix:** the shim sets `DISABLE_RTSS_LAYER=1` (the manifest's own kill switch; the env var
  `VK_LOADER_LAYERS_DISABLE` was ignored on loader 1.4.350). Vanilla-DXVK tests must disable overlay
  layers too (`HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers`); killing RTSS.exe does not work
  (Afterburner respawns it); the durable user fix is RTSS's per-app Detection Level = None.

## B19 — Flicker + random-texture garbage below 100%, pairing counters healthy (native D3D11)
- **Cause:** the upscale evaluate's colour was the game's LIVE TAA output (3 rotating textures,
  rewritten by the post chain). NGX D3D11's network reads inputs when it runs, not where the
  evaluate sits in the stream, so a recycled texture yielded another frame's content. Appeared after
  a CPU optimisation deepened pipelining. Seven output-side fixes failed; a CPU drain "fixed" it by
  accident.
- **Fix:** snapshot the finished frame into a private ring (≥3) right before the evaluate; deliver
  through a stable private texture.
- **Rule:** a timing-dependent NGX D3D11 artifact after a perf improvement is an input-lifetime bug.

## B20 — Luma: DLSS never evaluates, no error
`sr_type` was still `None` (SR never initialised for the module), so the staging textures created
inside an `sr_type != None` guard stayed null. Initialise SR first; never null the output texture
after use; log the evaluate count periodically, not only the first frames.

## B21 — Fault inside NGX at feature creation after Init and the availability query succeeded
- **Cause:** the capability parameter block (`GetCapabilityParameters`) passed to Create/Evaluate.
  Features need their own `AllocateParameters` block. Same C type, no error, a hard fault.
- **Fix:** two clearly named variables. Check this before queues, layouts or sync.
- **B21a:** adding a second backend, every `if` reading the first backend's state is a candidate
  (three null/default reads in a row; one rebuilt the feature every frame). When a log stops at a
  boundary, add a log line inside the next function.

## B22 — Lifting the mod off its framework drops cross-process contracts (no symptom)
- **Case:** Luma published `Local\LumaSuperResolutionBusy` around feature creation; the frame
  limiter skipped limiting while set. The Luma-free rebuild never published it; the limiter blocked
  the present thread across every feature create.
- **Fix:** grep the *old framework* for `CreateFileMapping/Mutex/Event`, `RegisterWindowMessage`,
  named pipes; give optional links a warning when the partner is absent; RAII + refcount for
  nestable flags.

## B23 — A port stub nobody filled, because the fallback made it safe
The HDR peak setter had zero call sites; the consumer fell back to a hardcoded peak luminance (the
developer's own monitor's EDID value) while the log said `auto`. Grep your own `set_*/publish_*` for zero call sites at
the end of a port; a precise physical constant is someone's measurement — query it at runtime; log
which branch chose a value, not the setting.

## B24 — Cutscene flicker at native res only, every pairing counter zero
- **Cause:** the engine runs no TAA resolve on 15-25% of cutscene frames and re-presents; which half
  of its rotating output pair the composite read decided what showed.
- **Found by:** the identity `frames-with-nothing-to-deliver == frames - captured`, exact every
  interval; three delivery hypotheses died in one run.
- **Fix:** deliver DLAA through one texture of your own, as the upscale path does (free at 1:1).
- **Rules:** find the counter that did NOT change after the fix — it names the bug; the engine is not
  obliged to resolve every frame it presents; interval totals cannot see per-frame pairing faults.

## B25 — Crash at launch or on enabling in a menu, fine if enabled in-game
- **Cause:** one file-static `device*` set by whichever device last created a sampler (any API —
  ReShade raises `init_sampler` for D3D10/11/12/Vulkan), never cleared on destroy, used for a
  virtual call and cross-device binds. Overlays and probes create devices in loops (35 in
  2 min on one machine, 90 in 19 s on another).
- **Read crash reports as a set:** different arbitrary addresses = use-after-free; one repeated small
  offset = null deref; small unaligned READ / EXECUTE at 0 = a virtual call on a dead object
  (methodology §20).
- **Fix:** owner per entry, the acting device from the live object, drop entries in `destroy_device`;
  unknown owner ⇒ leave the game's object alone. Check every subsystem caching a device against the
  destroy handler's call list.
- **Verify:** a monotonic census of distinct devices creating the cloned resource, shipped in release
  builds; confirmed from one reporter log by timing (the log ends 1 ms after the only event that arms
  the path). A live-set counter cannot see churn.

## B26 — Perfect counters, nothing on screen: `CopyResource` across mismatched formats
A silent no-op. Wildlands resolves into R10G10B10A2, the AC games into R8G8B8A8. Derive the output
format from the delivery target, put it in the feature key, check typed-UAV support, log a mismatch.

## B27 — Delivery copy into a texture still bound as a render target
Inline evaluators only: unbind the output merger around evaluate and delivery; restore from a
destructor (early returns).

## B28 — The velocity buffer covers moving objects only
- **Symptom:** everything the camera passes smears; movers fine. **Invisible from a trace.**
- **Cause:** Wildlands writes velocity for movers and reprojects static pixels from depth inside the
  TAA, branching on a flag. A zero MV means "history is right here", the worst lie during a pan.
- **Fix:** a compose pass transcribing both branches; borrow the game's sampler (`PSGetSamplers`);
  keep the game's 5%-of-screen velocity guard as a live switch.

## B29 — A TYPELESS depth buffer cannot be handed to the upscaler
`R32G8X24_TYPELESS` cannot be viewed with a null desc nor `CopyResource`d to R32F. Write the depth
from a compute pass (`Load` at the pixel). It makes that pass load-bearing: re-check its gates.

## B30 — Picture frozen on frame one, HUD live
A per-recording latch released only by deferred-context events, on a pass that runs on the immediate
context (never reset, never a secondary). Use a frame stamp. Audit every lifetime expressed as an
event when the context type changes.

## B31 — Jitter never arrives: the cbuffer is filled with `UpdateSubresource`
- **Symptom:** none — a tester reports "DLAA works well". DLSS gets (0,0) and blurs pleasantly.
- **Cause:** the shadow watched only `map/unmap`; Wildlands' DEFAULT cbuffer arrives as
  `update_buffer_region`. Which CPU API wrote a buffer is in no bytecode.
- **Fix:** watch all three routes (integration §3); `unresolved` and `fingerprint-rejected` counters.

## B32 — Jitter sign inverted; a symmetric pattern hides it
- **Symptom:** fine wobble in motion only, nothing still. A symmetric 2-phase pattern maps onto itself
  when negated, so only the frame-to-phase assignment flips.
- **Cause:** the MV scale was flipped for a `uv + mv` engine and the jitter was not (guide §3.7.3:
  "same co-ordinate and direction system as motion vectors"; §8.4.1.6.c prescribes negating).
- **Derive it:** the TAA samples `p - j` for pixel `p` ⇒ the projection displaced the image by `-j` ⇒
  pass `-j`.
- **Settle in one run:** a live control (as-is, −X, −Y, −both, zero; optionally ×0.5/×2), resetting
  history on each change, **minutes per position** (methodology §23); log value read and value sent.

## B33 — Layered-on-DXGI present method deadlocks the title (DXVK); no app-side fix
- **Symptom:** black window, zero presents ever; a second `VkDevice` from d3d11.dll ~200 ms after the
  swapchain; ~29 threads on one SRW wait, nvoglv64 and DXVK's d3d11 at identical addresses.
- **First move:** reproduce on vanilla DXVK with your stack absent (Wildlands hung identically; four
  builds and five runs were spent after that repro existed).
- **Ship:** present method Auto/native; tell users VRR is unavailable on that title (`dxvk-vulkan.md`
  §10). Upstream: dxvk#5429.

## B34 — `InReset` never set: history carried across loading screens and area changes
- Find cuts for free in the TAA cbuffer you already shadow: on ACO `MaxViewDepthParams` f29/f31 —
  2 detections per transition, 0 otherwise, no false positives over a session. Compare the raw
  inputs, not the derived threshold (it read 1200.19 on both sides of a loading screen). Prove which
  floats are usable with a per-float change tally. Latch the reset onto the capture, behind an ini
  key, logged per detection; verify `InReset` arrived in the evaluate's own parameter dump.

## B35 — Blocky transparents, much worse below 100% (spatial, not ghosting)
- **Cause:** ACO's half-render-size transparency target is 4x MSAA = one sample per render pixel, de-interleaved 1:1
  (`ld_ms` at `threadID>>1`). Draws whose PS declares `dcl_input_ps ... sample` shade per sample;
  the rest shade once per texel and become 2x2 blocks. Measured: intra-block equal 14.6% vs
  inter-block 0.23%.
- **Rules:** a target's dimensions are not its resolution — multiply by the sample count and read the
  resolve; the game's particle setting is not the lever (the resolve has no cbuffer).
- **Fix (VERIFIED in game 2026-11-13, ACO on DXVK - tester: fire and smoke "practically native", 262 materials
  upgraded; the jitter half of B43 was not yet paired right, so this is the visible gain):** look for the game's OWN per-sample
  permutation of the same material before writing a resolve. ACO ships both (14045 per-texel, 14043 per-sample):
  they differ only in `sample` on every `dcl_input_ps[_siv]` and `sample` -> `sample_b ..., cb1[55].x`
  (gradientAdjustMipBias = -1 in that pass: half-res quads are two render pixels wide, so the per-texel draws are
  also one mip soft). Rewrite the DXBC (mode bits 11-14: 2/3 -> 6, 4/5 -> 7; opcode 69 -> 74 + a cb operand
  `0x0020800A, slot, row`; recompute the container checksum), create it beside the original at init_pipeline and
  bind it at bind_pipeline (ReShade fires it after the game's PSSetShader). Oracle: patched 14045 == 14043 token
  for token, plus the real D3D11 runtime's CreatePixelShader (it validates the checksum). Harness (B43's): -43%
  smoke error standing still, -42% panning, together with B43's jitter.
- **Check B43 too:** the same pass is usually also unjittered.

## B36 — The K/J border smear on pans is not history starvation
- **Refutation 1 (free):** F and L see the identical starved set and do not smear.
- **Refutation 2 (measured):** starved pixels are 8-11% of the frame and 1.1-6.7% of the
  output-vs-current disagreement — depleted, because a no-history pixel gets a trained spatial
  fallback. A post-pass blending starved pixels toward the current frame (96-99% over 17.8%) repaired
  nothing and added a seam.
- **Answer:** the preset. K (sharp, smears), F (clean, cheaper, softer), L/M (clean, ~50% fps at DLAA
  on Ampere), or a newer DLL's J/K weights.
- **2026-11-10 update (VERIFIED offline, ground-truth harness):** not the starved
  strip alone — K draws SEAMS between the strips of content that entered on successive frames (one strip per
  frame of reveal) and drags dark edges through them; the age bands form the reported quadrilateral. A one-frame
  real guard band still shows the next seam; replacing only age-0 pixels cannot help. **Lever under test
  (HYPOTHESIS until a run):** evaluate F beside K and show F where content is young, by a per-pixel content-age
  buffer (0 when the reprojection leaves the frame, +1 per frame), feathered back to K over N frames
  It helped the sky, not the sand; the real cause was B42 (a vignette in DLSS's input), and once that was fixed
  this "Edge assist" was removed. Check B42 FIRST.
  A mirrored/clamped FAKE guard band is much worse (DLSS trusts it).
  Harness traps: jitter sign and jitter-free MVs (`prev - (centre + jitter)`) — check a still camera first.
- **K is ~4x more sensitive to motion-vector error than F (VERIFIED offline 2026-11-10):** 3% scale or 0.5 px
  offset = K +60% error over the moving image, F +15%; jitter left in the MVs = K +44% panning, +83% still.
  A mod's reconstructed/decoded MVs that F tolerates can make K smear where a native integration does not —
  measure the MVs (still camera: mean |mv| should be ~0) before blaming the preset.
- **Exposure is not the edge cause (VERIFIED offline 2026-11-10):** the 310.6 guide (§3.9) says only J and K read
  `pInExposureTexture` (L always auto-exposes) — a tempting match for "K/J smear, L clean". Harness HDR input
  (scRGB x2.54, IsHDR): edge profile identical for exposure 1.0, the guide's formula and AutoExposure. At x8 a fixed
  1.0 costs ~16% interior error and auto restores it — worth AutoExposure on very bright post-tonemap HDR input.
- **Check what the colour input carries when DLSS sits at a late stretch:** a mod that upscales at the final
  composite feeds DLSS the FINISHED low-res frame. Screen-anchored post effects (vignette, lens, grain) do not follow
  the MVs and a history-trusting preset smears them at the edges. Diff the pre-post TAA input against the finished
  frame before tuning the preset (found from an ACO input capture).

## B37 — B36 confirmed from FSR FG's blend overlay (2026-09-05)
A frame-border band under FG has two co-located causes: FSR's outside gates (outpainting) and the
K/J smear. Only the preset is a lever. Show whole-frame visualisations to the tester without saying
what to look for.

## B38 — Crash after ~an hour: ACCESS_VIOLATION READ at a page-aligned address, same offset
- **Cause (Wildlands 1.1.1):** for a tracked cbuffer the shadow copied the buffer's ByteWidth (320)
  from the game's pointer, but the engine writes 160-304-byte boxes; the over-read faulted only when
  the source ended a committed region. The driver never faulted (it reads exactly the box).
  `fprint-rejected=600` per 600 frames had been showing the over-reading writes for two weeks.
- **Fix:** bound by the callback's `size` (`UINT64_MAX` = whole buffer); SEH-guard the one memcpy
  from game memory (never be the first reader to fault); `short/partial/faults` counters; print each
  distinct write length once. Make breadcrumbs `thread_local`; have crash reports write registers,
  bytes at `rip` and a module+offset walk.

## B39 — DXVK ≥ 2.7 under ReShade: the process vanishes at the first `GetVulkanImageInfo`
- **Symptom:** on a DXVK 2.7+ (any 3.x, forks included) the game dies a few ms after the add-on first
  resolves a texture's VkImage — NO WER Event 1000, no crash log of yours, no shutdown line (the game's
  own exception filter, installed after yours, ends the process silently). The add-on log stops at the
  first `IDXGIVkInteropSurface::GetVulkanImageInfo` caller. DXVK 2.5.3 is immune.
- **Cause (CONFIRMED offline 2026-11-08, ACO on DXVK):** since upstream `2be42894` (DXVK 2.7)
  that call pins the image with `static_cast<D3D11Device*>(resource->GetDevice())->LockImage(...)`.
  ReShade 5.9+ hooks `GetDevice` (vtable slot 3) of every DXVK texture — yours too, the vtable is
  shared — to return its PROXY device, so DXVK calls its own member on a ReShade object: access
  violation. The same hook's other symptom: a DXVK fork's interop refusing the call because the texture
  reports the wrong owner device (Wildlands' `src/reshade_owner.cpp` resolves the owner).
- **Found by:** reading the callee's source at the line where the log stopped, then a headless repro:
  a DXVK 3.x `d3d11.dll`, a fake proxy behind a patched slot 3. Unguarded = `0xC0000005`; guarded = PASS;
  no hook = PASS. Very likely also the "moving heap corruption" that had DXVK 3.0 shelved earlier.
- **Fix:** route every `GetVulkanImageInfo` through one guard: if the texture reports a device other
  than DXVK's and that device is positively a wrapper of it (it answers QueryInterface with the same
  `IDXGIVkInteropDevice`; the pointer is the primary vptr), point the object's vptr at a private
  vtable copy whose `GetDevice` returns DXVK's device for the duration of the call, then restore it
  (game textures are queried too, so nothing may stay patched). Unidentifiable = refuse, never call.
- **Verify:** the repro's three arms; in game, one `interop: GetVulkanImageInfo is guarded … -> 0x0`
  line and no exit. In game CONFIRMED 2026-11-08: that line, no exit — then B41.

## B40 — HDR "blown out / very dark" whatever DLSS and the render scale do (DXVK Vulkan present)
- **STATUS 2026-11-09: NOT the cause on ACO DXVK.** A run with Windows HDR ON from launch (layered present,
  DXVK 2.5.3) still showed the wrong picture; Windows switches itself (and the monitor) to HDR when the game
  turns HDR on. The guard below was removed - it only took HDR away from a launch on an SDR desktop. The
  mechanism (DXVK claims HDR10) is true; the cause of the symptom was isolated to NVIDIA's Vulkan presentation
  of an FP16 EXTENDED_SRGB_LINEAR swapchain on one driver release (native DXGI FP16 right on the same system
  and game). Discriminating test: one test card presented through DXGI FP16 / Vulkan FP16 / Vulkan HDR10 /
  DXGI HDR10. Ask the player what their system does before inferring it from reads taken between sessions.
  In that case a driver profile setting ("allow promoting DXVK to DXGI") turned out to decide it. The text
  below is the superseded diagnosis.
- **Symptom:** the game's HDR looks wrong — dark, highlights clipped — with DLSS off, at any scale,
  and RenoDX's tonemapping barely moves it.
- **Cause (mechanism CONFIRMED in source 2026-11-08; in-game fix HYPOTHESIS):** on DXVK's Vulkan
  present path `dxgi.enableHDR = True` makes DXVK report the desktop as HDR10 UNCONDITIONALLY — it
  re-implements DXGI and cannot ask Windows (`dxgi_monitor.cpp`, `DefaultColorSpace`, upstream and
  forks alike). With Windows HDR off the game still switches itself to HDR and its scRGB picture lands
  on an SDR desktop. The test system had Windows HDR off (DisplayConfig; DXVK's own log `HDR=0`).
- **Found by:** a read-only DisplayConfig query — after a full cycle of shader comparisons and a DRS
  change that it would have made unnecessary. Ask Windows before any present-path theory.
- **Fix:** Windows HDR on (the player's Win+Alt+B), or a presenter that reports the truth: a DXVK fork
  with a native DXGI presenter does (`dxvk-vulkan.md` §12). Log Windows' state at every swapchain
  event and warn in the overlay when the game is HDR on an SDR desktop.
- **Guard (verified headless):** DXVK reads its options once, at the game's first DXGI
  factory, and the `DXVK_CONFIG` environment variable overrides dxvk.conf. A proxy DLL that loads before
  d3d11 (ACO's dinput8 preload) reads every active display's advanced-colour state in its DllMain
  (QueryDisplayConfig/DisplayConfigGetDeviceInfo, user32 as a STATIC import so it is initialised first)
  and appends `dxgi.enableHDR = False` when none is in HDR: the game stays SDR instead of broken HDR.
  A probe calling IDXGIOutput6::GetDesc1 through a chosen dxgi.dll showed DXVK 2.5.3's luminance values
  identical to Windows' - only the colour space lies.
- **Verify:** `windows-hdr: … Windows HDR ON` and a correct picture; the overlay line appears when
  Windows HDR is turned off mid-game on the Vulkan path; `hdr-guard:` names the launch decision.

## B41 — DXVK ≥ 3.0: black screen / GPU fault right after DLSS's first frame (descriptor heap)
- **Symptom:** on DXVK 3.x (3.1.1 tested) the game freezes to black within a second of the first DLSS
  evaluate; `nvlddmkm` event 153 tens of ms after it, a second one ~2.3 s later, then
  `VK_ERROR_DEVICE_LOST` (a vkQueueSubmit2 that blocked ~1.8 s); a fork with a native DXGI presenter also
  logs a removed D3D12 device. VK_EXT_device_fault has no record. After the loss the game cannot be
  closed (Alt+F4 does nothing). Offline the same recording gives NO fault: every output pixel black.
- **Cause (mechanism CONFIRMED offline 2026-11-08, then in game):** DXVK ≥ 3.0 binds its own `VK_EXT_descriptor_heap` heaps on NVIDIA driver ≥ 595.84.
  NGX's CUDA kernels (and any `vkCmdCuLaunchKernelNVX`) index the DRIVER-MANAGED heap through
  `vkGetImageViewHandleNVX` handles; recorded with no legacy descriptor binding, they read DXVK's heap.
  DXVK switches back for CUDA work it records itself (`DxvkCommandList::prepareExternalDescriptorBindings`),
  not for a mod's own command buffer. 2.5.3 had no heap.
- **Found by:** the GPU-error event's timing against the shim's `inject-ngx` breadcrumbs (29 ms), then
  DXVK's source for its CUDA path, then a headless repro (DXVK 3.1 DLLs, NGX DLSS 310.9.1 preset K in our own
  command buffer on DXVK's queue after DXVK's work).
  Heap model as recorded: all black at DLAA and 50%, with and without waiting. One empty set bound first:
  correct. Descriptor-buffer and legacy models: correct without it.
- **Fix:** one real empty descriptor set with a matching pipeline layout per device, bound on the compute
  bind point right before every NGX create/evaluate and CUDA launch you record (never a null layout —
  it crashed NVIDIA's driver in testing; never a zero-count bind). Harmless on the other models. Fallback without code: `dxvk.enableDescriptorHeap = False`
  + `dxvk.enableDescriptorBuffer = False` (legacy model; costs DXVK's newer CPU path).
- **Verify:** the repro's arms; in game `dlss/vk: driver descriptor heap bind READY`, no nvlddmkm 153
  after the first evaluate, a correct picture at DLAA and below.

## B42 — K/J smear and "quadrilateral" bands on textured ground while panning (the screen-fixed vignette)
- **Symptom:** after B36's Edge assist, the sky is clean but sand/ground still smears on pans, on the side content
  ENTERS and the side it LEAVES, with nested rectangular bands. F and L show none of it.
- **Cause (VERIFIED 2026-11-10, an ACO input capture + RenderDoc):** a SCREEN-FIXED effect baked into DLSS's colour
  input. ACO's TAA input is post-tonemap and its `HdrLightingPass` applies the vignette
  `pow(1 - |uv-0.5|^2, cameraParams.x)` before the LUT. Content changes brightness as it crosses the screen, which no
  motion vector describes; K trusts history and lags it (4-5.5/255 low-frequency lag), F/L reject it.
- **Found by:** a capture of DLSS's real inputs replayed offline (matched the game's output to 0.1/255), then
  regressing the input's frame-to-frame change on screen displacement: a smooth symmetric profile = a vignette.
  `blur(output) - blur(input)` maps show the lag. Then the writer of the TAA input in a RenderDoc capture.
- **Fix (VERIFIED in game 2026-11-13, ACO on DXVK - tester: "Smearing is completely gone"):** take the
  effect out of DLSS's input at its source (here: that draw issued with a cbuffer copy whose exponent is 0) and
  re-apply it after DLSS through the game's own LUT (grey-axis inverse + LUT delta). This was the WHOLE pan smear in
  ACO: with it fixed, B36's Edge assist (preset F beside K by content age) was no longer needed and was deleted.
- **Re-application traps:** (1) give the post-DLSS pass its OWN view of DLSS's output - the first build borrowed the SRV
  that only RCAS created, so at Sharpness 0 it silently never ran ("After DLSS looks like Off"); (2) gate it on
  "the source pass was patched recently", not "the patched count moved since the last evaluate" - recording
  threads run a frame ahead/behind the evaluate. Verify the maths offline against the game's own formula as the
  oracle, with a poison arm (exponent 0 = no vignette) (PQ LUT: 0.4/255 mean at the edges vs 17.5 without).
- **Generalises:** in any late-TAA engine (post-tonemap TAA), list everything the TAA input carries that is anchored
  to the screen (vignette, lens dirt/flares, grain, chromatic aberration) before tuning the preset.
- **Second game, same family (2026-11-13):** Ghost Recon Wildlands' tonemap `0x0B34EFD7`
  (AnvilNext 2) has it too, read straight off the bytecode: `V = (1 - ((u-.5)^2 + min(v-.5,0)^2))^cb5[1].x` - the
  vertical term only in the TOP half - before a closed-form curve with no LUT. There the re-application inverts
  the grade analytically (saturation keeps Y, so it is a fixed point; the curve is a quadratic) - 0.06/255 from
  the game's offline; highlights clipped by contrast > 1 cannot be recovered. Port the METHOD per game
  (Wildlands: this repository's `src/vignette.cpp`, `docs/ARCHITECTURE.md` §6): gate on the pass writing the encoding
  you verified (UNORM) and leave FP16/HDR chains and other mods' replacements as shipped.

## B43 — Smoke, fire, dust stay blurry under DLSS while everything else sharpens (an unjittered pass)
- **Symptom:** below 100% the transparents look like a plain upscale of the render-res frame (soft, some blocks -
  B35), standing still too, while opaque detail reconstructs. Reactive / particle masks change nothing on K (B10).
- **Cause (VERIFIED in the capture 2026-11-13, ACO; in-game effect HYPOTHESIS until a run):** the transparency pass is
  rendered WITHOUT the TAA jitter. ACO's opaque passes carry it in `PassParams.projMatrix(2,1)` (0.000231 = 1/6 px);
  the transparency pass's own PassParams (gradientAdjustMipBias -1, half size) has 0 there and in every field the
  jitter feeds. The game's TAA wants that (it treats those pixels as responsive); DLSS is told the whole frame is
  jittered, so the layer is registered at the wrong sub-pixel offset every frame and never accumulates. NVIDIA's
  guide: "Ensure that all input to DLSS is properly jittered. This includes secondary passes that might otherwise
  have not been jittered."
- **Found by:** diffing the per-pass constant buffer of an opaque draw against a transparent draw in one capture
  (`cbuffer` on both, raw floats): only jitter-derived fields and pass-specific ones differ.
- **Fix:** apply the same frame's jitter to that pass's constants, only while DLSS is on. On ACO it touches seven
  matrices: proj (2,0..1) = J; viewProj, viewNoTranslationProj and both PrevFrame versions, columns 0-1
  += worldToView[Prev](r,2)*J; inverse-proj row 3 += J*C2V(c,c); clip-to-world row 3 += Jx*row0 + Jy*row1
  (frustum planes left). Applied to the transparency buffer with the opaque buffer's J it reproduced the game's own
  jittered matrices EXACTLY - derive, then prove it that way.
- **Pair the jitter by EXECUTION order, not recording order (VERIFIED wrong the other way, ACO, 2026-11-13):**
  patching at Unmap with "the newest jittered pass seen" agreed with the TAA's jitter on 13% of frames = chance for
  an 8-phase sequence. The particle list held no jittered pass of its own and the game records lists on several
  threads in no fixed order. What works: read the game's constants at Unmap (a
  cached shadow - DXVK's mapping costs microseconds a row to read) without changing them; each list notes the jitter
  written while it was recorded (attach at close_command_list); bind your own constant buffer in place of the
  pass's (ACO binds slot 1 once per pass) and keep its contents with the list; ReShade raises
  execute_secondary_command_list BEFORE the real ExecuteCommandList, so on the immediate context set the frame's
  jitter from noted lists and UpdateSubresource your buffer (contents + jitter) before the particle list runs. Do the
  health check at execution too (the TAA list's jitter vs its frame's), and show it on the overlay in a silent build.
- **The health check itself was wrong twice (VERIFIED in game 2026-11-13: 100% after the fix):**
  it required ONE sign convention for both axes, and the capture fixed only y's (its frame's x jitter was 0) - with
  x flipped, a correct jitter matches only on the Halton phase whose x is 0, ~1 frame in 8, which reads exactly like
  chance; and it converted NDC with the size of whichever pass left the note (a 128x128 side pass), not the render
  size. Count the four per-axis sign conventions separately and show the last frame's raw numbers beside the
  percentage, so a screenshot separates "the check" from "the pairing".
- **What the player sees (ACO, 2026-11-13):** "the image looks about the same, the biggest visual upgrade was from
  particle resolution" - as the harness says: B35's fix is 3-4x the jitter's. Set expectations before the run.
- **Measured (ground-truth harness, K, 50%, smoke with the mod's -2 LOD bias):**
  jitter alone -10% smoke error (static), -6% walking, ~-2% animated; with B35's fix -43%/-42% still/pan. Animated
  effects stay the worst whatever is done: no history helps content that changes every frame.
- **Generalises:** any pass drawn after the main camera's constants were built (particles, decals, water, UI-in-world,
  outlines) can have its own camera copy - diff its projection against the opaque pass's before blaming DLSS.
- **Before porting B35/B43 to a sibling engine, check what happens to the MSAA buffer (VERIFIED 2026-11-13,
  Wildlands):** Origins DE-INTERLEAVES its half-res 4x MSAA transparency target (sample = full-res pixel), so per-sample
  shading restores full resolution. Wildlands (same engine family) RESOLVES it - the reader's viewport and target are
  half the render size, then a half-res filter and a full-res composite - so per-sample shading is averaged away and the jitter
  is moot: nothing to port. One trace line (the reader's viewport and RT size) decides it.

## B44 — Preset K ghosts behind things the camera pans past; F and L do not (PQ handed to DLSS as LDR)
- **Symptom:** in HDR, with K only, a moving camera leaves the foreground's texture smeared over the background it
  reveals (third-person orbit: the character's light bands trailed into the sand). F, L and an SDR session are clean.
  Easy to dismiss as "K just ghosts": K does ghost more than L in native games too, so check this first anyway.
- **Cause (VERIFIED offline 2026-11-17, ACO DXVK; in-game HYPOTHESIS until a run):** the game's HDR colour grading
  writes the scene PQ-encoded into an 8-bit target, and that target is DLSS's colour input with IsHDR off. PQ puts
  SDR-range content in ~0..0.58 of the code range, so the contrast between foreground and revealed background that
  DLSS's history rejection keys on is roughly halved; K, which trusts history most (B36: ~4x F's sensitivity),
  keeps the foreground's history there.
- **Found by:** a harness scene with DISOCCLUSION (a camera orbiting a character; a pure rotation reveals nothing
  behind anything and cannot show it), then one input at a time: linear depth, the game's 12-bit motion packing, and
  8-bit PQ. Only PQ produced the ghost; the per-side error near the silhouette and a zoomed crop both show it.
- **Find it in your game:** what format and encoding is DLSS's colour input in HDR mode? An 8-bit or 10-bit UNORM
  target in an HDR session is PQ (or another curve) until proven otherwise; the pass that reads it later (the
  composite) decodes it, and its disassembly names the curve. `hdr` from "format is FP16" misses this case.
- **Fix:** decode to linear (ST 2084 -> nits/80) into an FP16 ring before the evaluate, evaluate with IsHDR +
  AutoExposure (exposure 1.0, the guide's formula and auto were equally clean offline), write NGX's output to an FP16
  texture and re-encode it to the target's curve before anything downstream reads it. Gate per frame on what the game
  says (ACO: the HDR composite shader drew), so an SDR session keeps LDR mode. Offline: 0/262,144 channels differ
  over the round trip with the mod's own bytecode. K's revealed-side error -22%, occlusion-edge -31%; L/F unchanged.
- **Re-encode into 10 bits when the result goes to a texture you own:** 8-bit PQ keeps 18 levels between
  100 and 200 nits (8-bit sRGB: 69), so quantising DLSS's FP16 output back to 8-bit PQ re-bands skies that its
  temporal accumulation had smoothed. R10G10B10A2 costs the same 32 bpp; check nothing blends with the scene's alpha
  (2 bits) and keep 8 bits where the result is copied into the game's own 8-bit target. Cost of the round trip
  ~0.1 ms at 50% render scale, 1440p-class output (Ampere); AutoExposure itself measured free.
- **The same bug in FP16 (VERIFIED offline 2026-11-17, ACO native D3D11):** on the vanilla game's NVIDIA HDR path
  the scene is an R16G16B16A16_FLOAT target - and still PQ: the HDR composite decodes PQ from it, and an earlier
  run's picture was right. A mod deriving `hdr` from "format is FP16" passed PQ values to DLSS
  with IsHDR as if they were light. Harness (`--pq 4`): K's trail 41 (as bad as the 8-bit case), preset L's whole
  frame error x1.9 (L always runs AutoExposure, which misreads PQ values as light); decoded: K 28, L back to normal.
  Same fix, decoding from the FP16 snapshot and encoding back into the FP16 output (round trip within one FP16 step).
  Also check anything else written for "FP16 = linear": ACO's RCAS had an scRGB paper-white round trip for HDR
  (now its [0,1] path on PQ), and a vignette re-application had refused FP16 as "a different encoding".
- **SDR is not affected:** the same harness in SDR (gamma 8-bit as LDR) shows no trail; its 0-8 px error is a
  one-pixel silhouette line also present after the fix.
- **Timing a LUT pass offline:** feed a graded LUT and a spatially coherent frame. A flat LUT (every lookup one cache
  line) read ACO's vignette pass at 0.18 ms, a noise frame at 0.37 ms; a game-like frame 0.14 ms.

## B45 — "Make DLSS lighter" / "rewrite DLSS like the FSR 4 shader overrides"
- **Measured (2026-11-17, ACO on DXVK, NGX Vulkan, 50% render scale to a 1440p-class output, Ampere):** E 0.65,
  F 0.67, J/K 1.56, M 2.99 (dlssg_for_sm86 INT8 kernels 2.41), L 3.68 ms per frame. K at render scales 33%..100%:
  1.55-1.60 ms - the cost is set by the OUTPUT size; a higher render scale costs DLSS nothing.
- **M and L are different: their cost grows with the RENDER size (VERIFIED 2026-12-06, same bench, DLL 310.9.1,
  HDR input, same output):** at 80% K 1.58, F 0.73, M 6.08, L 7.67 ms; at 50% K 1.56, F 0.67.
  dlssg_for_sm86 0.4.3's faster M/L kernels (`[SuperResolution] Mode` `M-INT8` / `M-PERF` / `L-INT8` / `L-PERF`, through
  its `version.dll` proxy; they run on NGX Vulkan too, `sr_family mvlo_hdr` / `mvlo_hdr_perf` in its log): at 80% M-INT8
  4.23, M-PERF 3.78, L-INT8 5.91, L-PERF 4.75; at 50% M-PERF 2.01, L-PERF 2.49 ms. The PERF tier is the advertised ~1.6x
  over NVIDIA's M/L, and still never below K. They do NOTHING for K, J, F or E, and refuse LDR input by design
  (`mvlo_ldr`): only IsHDR features qualify. So for a player on K they are a quality option (M at ~1.3-2.4x K's cost),
  never a speed-up.
- **Why no FSR-4-style rewrite:** FSR 4's network ships as replaceable DXIL/SPIR-V; DLSS's is compiled CUDA (cubins), and
  the DLSS SDK licence (2a-2b) forbids reverse engineering, disassembly, modification and derivative works. The levers
  are the preset and the output size.
- **Tensor precision, measured (VERIFIED 2026-11-18, Ampere GeForce):** run DLSS SR through NGX's
  public CUDA API (its D3D/Vulkan kernels are invisible to Nsight Compute) and read
  `sm__ops_path_tensor_src_*` counters.
  - E/J/K/L/M are 100% FP16->FP16: GeForce's half-rate FP32 accumulate never applies, so a pro card at matched
    clocks is no faster.
  - Tensor time at peak is 29% of K's evaluate, 47% of M's and 58% of L's. Counters, not disassembly: the SDK
    licence (§4a) forbids disassembly for any purpose.

## B46 — "The game crashes when I change a graphics setting" - it is the game's restart prompt
- **VERIFIED 2026-11-19 (ACO, DXVK stack and vanilla D3D11):** Environment quality "crashed" the game: no WER event,
  no dump, a first-chance exception handler saw nothing all session. It was the game's own "restart to apply"
  prompt, answered yes: the game saves the setting and quits so its launcher can restart it; when no launcher
  relaunches it, it simply closes (and the setting is lost if the answer beats the save).
- **Ask first:** before building an instrument for a "crash", ask what was on screen just before, step by step. This
  one cost four builds that one question would have saved. If instrumenting anyway: no exception anywhere means an
  exit, not a crash; record who calls `ntdll!NtTerminateProcess`.

## B47 — The game no longer launches after the mod patches one of its own imports
- **VERIFIED 2026-11-21 (ACO):** pointing an entry of the game executable's import table at a mod function made
  the game exit at launch with no crash record; the same build with that one patch switched off by an ini key
  launched. Hooks inside system DLLs (as ReShade itself installs) were always fine.
- **Rule:** never write into the game executable's own image (IAT, code, .rdata) - some executables verify
  themselves and refuse to start. Intercept at the API level in your own module or the system DLL, keep every new
  hook behind an ini key read at start (so "flip the key, launch once" is the whole diagnosis), and when you wrap
  a system function, forward every argument the real caller passes - read the caller's stores, not only the
  documented signature.

## B48 — Viewport jitter leaves the far row / column undrawn: a flickering band at the bottom edge
- **Symptom (FH2, 2026-11-27):** a flickering, "vignette / DoF"-looking band along the bottom of
  the screen at speed; gone with jitter off; not the preset, sharpening or LOD bias (the player's own A/Bs).
- **Cause (VERIFIED, in-game input captures + a WARP harness):** GPUs clip to the viewport's extent rounded DOWN. A scene
  viewport displaced by -0.13 px ends at 1439.87, so row 1439 is never drawn although its pixel centre
  (1439.5) is inside; it keeps the main pass's clear (black, far depth) and its replayed motion vector came
  out 170 px off the row above. Negative x jitter does the same to the right column. Half of all frames per
  axis. DLSS's output row dropped from luminance 0.23 to 0.05-0.13 on those frames, and the game's motion
  blur (after DLSS) clamps its taps to that edge and smeared the dark row up the bottom of the screen.
  Positive displacements are safe: the top/left edge rounds down to 0 and is always drawn.
- **Fix:** before the evaluate, copy the neighbouring row / column over the undrawn one in colour, motion
  vectors and depth (depth-stencil resources can only be copied whole: copy depth into an R32_FLOAT texture
  and give DLSS that). A subresource cannot be the source and the destination of one copy: go through a
  1-row / 1-column scratch. Shifting the jitter range to [0, 1) instead would lose the top/left edge on
  fullscreen draws (their edge sits exactly on the viewport) and offset the picture by half a pixel.
- **Verify:** harness capture: the filled row equals its neighbour bit for bit in all three inputs; with the
  fill off the row is stale. In-game result of the fix: VERIFIED 2026-11-28 (FH2, tester: the band
  is gone - "no DLAA artifacts anymore, all of them are fixed").

## B49 — Motion vectors replayed from the pixel centre while the scene was jittered
- **Symptom:** shimmer where the view expands fast (the road under a car at speed, objects passing close),
  with jitter on only. Invisible on a pan.
- **Cause (VERIFIED offline 2026-11-27, FH2):** a full-screen pass that reconstructs motion from depth
  (here a full-resolution replay of the game's motion-blur reprojection) took the current position as the
  pixel centre `p + 0.5`, but with viewport jitter the pixel holds the scene at `p + 0.5 - j`, and that is
  where its depth came from. Error = `(dF/dp - I) * j`, where F maps a current position to its previous one
  at fixed depth: zero on a pan, ~0.4 * j on FH2's road at 30 fps (the view expands ~1.7x per frame there),
  a different ~0.2 px every jitter phase. K is ~4x more sensitive to MV error than F (B36).
- **Fix:** draw the reconstruction pass through a viewport displaced by the same jitter: the interpolated
  UV becomes the sample's unjittered position, and `Load` still lands on p (|j| < 0.5). Report MVs as
  unjittered (MVJittered off): the error is position-dependent, so the flag cannot absorb it.
- **Verify:** a harness scene whose motion depends on position (zoom + pan): mean residual 0.000 px vs the
  unjittered model, exactly `(zoom - 1) * j` vs the pixel-centre model (a negative control that must fail).
  A pure pan passes both, which is how the first build shipped it (methodology §34). In-game effect: VERIFIED
  2026-11-28 together with B48 and B50 (FH2: the tree shimmer at speed is gone; the three fixes
  shipped at once, so this one is not separated from B50).

## B50 — Thin geometry ghosts (an aerial, pine needles): MVLowRes not set
- **Symptom (FH2 input capture):** a car's aerial faint in DLSS's output with a faded copy one frame's
  background motion away; shimmer at tree edges at speed. Its motion vectors were right (the aerial carried
  the car's zero motion).
- **Cause:** the feature was created without `NVSDK_NGX_DLSS_Feature_Flags_MVLowRes`. Then NGX takes the
  vectors as display-resolution ones the engine already dilated and does not dilate them (guide §3.6.2);
  render-resolution vectors are undilated, so a thin object's edges carry the background's motion (guide
  §3.6.4: "DLSS will incorrectly associate the previously drawn image of that object with the motion vector
  of the background"). At DLAA render == display, which is why the flag looked irrelevant. The ACO mod sets
  it; the FH2 mod, written fresh, did not.
- **Fix:** set MVLowRes whenever your vectors are at the render resolution, DLAA included. Status: cause
  from the guide and a code comparison; in-game effect VERIFIED 2026-11-28 (FH2: the aerial no
  longer ghosts). OPEN: a 1-px aerial still reconstructs worse under DLAA than with no AA on presets K
  and F; only L (much more expensive) does better - thin geometry under jitter, not a wrong input.

## B51 — D3D12 ReShade add-on: biasing samplers in `create_sampler` rebuilds root signatures
- **Symptom (VERIFIED offline 2026-11-27, FH2 harness, D3D12 debug layer):** PSO creation / draws fail
  with "CBV b1 not bound" right after adding a mip LOD bias; in game every pass would lose its bindings.
- **Cause:** ReShade raises `create_sampler` for root-signature static samplers too; when an add-on
  modifies one, ReShade rebuilds the root signature from the static samplers alone and every other
  parameter (CBVs, tables, constants) is gone.
- **Fix:** bias in `init_sampler`, rewriting the descriptor natively (`CreateSampler` at the same handle);
  static samplers never reach it. Shared samplers code from the D3D11 mods does not carry over as is.

## B52 — K smears light that moves over a static surface in dark SDR scenes (the glow and shadow behind a car at night)
- **Symptom (Wildlands, DXVK build, preset K, 2026-12-06):** driving at night, the light the vehicle carries over
  the road - its shadow, contact AO, tail-light and headlight pools - trails behind it. Stills look like a dark or
  red smear behind the car; brightened, a pool brighter than it should be behind the light. The game's own TAA does
  not show it. F, L and M are much cleaner on the same inputs (B36: K trusts history most).
- **Cause (VERIFIED offline 2026-12-06, in-game HYPOTHESIS until a run):** the light moves with the vehicle, the
  surface under it does not; the motion vectors are right for the SURFACE and say "the history is here", so the
  old lighting is carried along unless the network rejects it on brightness. Post-tonemap SDR input in LDR mode
  puts a night scene in the bottom few percent of [0,1], and those differences are too small for K's rejection.
  Not a wrong input: the encoding is what LDR mode expects (methodology §16: "no artifact" ≠ "correct input").
  An edge-gated 2-frame TAA (Wildlands `0xB7909055`) lags a lighting change by half a frame, which is why vanilla is
  clean.
- **Found by:** a ground-truth harness (chase camera, night road, a box vehicle carrying a
  moon shadow, AO and lamp pools; the game's tone curve, 2-phase jitter, 80% scale) with a TRAIL mask (ground whose
  carried light changed visibly in the last 6 frames) and a no-history floor (InReset every frame): K's trail error
  was 14x the floor (1.013 vs 0.072), all history. A daylight control and an exposure sweep pinned it on darkness.
- **Fix (Wildlands 1.2.0):** keep the colour exactly as it is (the UNORM display values go in unchanged; NGX's
  output stays in the input's encoding, nothing downstream changes), create the feature with **IsHDR**, and feed
  `pInExposureTexture` a 1x1 R32F from a one-group CS each frame: exposure = clamp(1.0 / mean display luma, 1, 32),
  eased 0.1 in log space, in a ring of textures (NGX D3D11 reads late, B19). K at night: trail 1.013 -> 0.137, the
  whole lower frame 0.375 -> 0.147; dusk 0.68 -> 0.29, day 1.07 -> 0.86, noon 1.33 -> 1.35 (the one loss); K in LDR
  also lags whole-scene brightness changes (night->day ramp 3.1 -> 1.2). Exposure == pre-scaling the input by the
  same factor (identical results), so it is the network's view that changes, not the picture.
- **Rejected, measured:** gamma -> linear + IsHDR + NGX AutoExposure (worse in the darks, sqrt-weighted); NGX
  AutoExposure on display values (right at night, worse than LDR in daylight); any fixed exposure (the best value
  tracks scene brightness: night 16-32, dusk 8, day 4, noon 1). L and M get ~10% worse with it - keep them on LDR.
- **Verify:** a harness night scene with a carried light and a trail mask, LDR vs IsHDR + exposure, plus a
  daylight and a noon control; on DXVK/Vulkan also a whole-frame positive control (an absurd exposure must change the
  output, or the texture never arrived). In game: a live toggle that recreates the feature, ticked/unticked at night.
- **Amended 2026-12-09 (B55):** uncapped, this exposure streaks daylight skies with K; cap it at the highlights
  (brightest 2% <= 1.0). The tester never saw the night smear change either way; the harness result stands.


## B53 — Below 100% the engine's TAA jitter constant is not the jitter it rendered with (checker/sizzle at low scale)
- **Symptom (Wildlands, 2026-12-09, preset K):** at 50% fine detail "sizzles" (rotor, foliage, hair, edges in a
  regular dotted pattern) and, after standing still 3-4 s, rows of checkerboard settle into the sky and distant
  trees along the gradient's banding. Much milder at DLAA. Looks like the 2-phase-jitter coverage limit, and it is
  not only that.
- **Cause (VERIFIED from an in-game capture):** the TAA cbuffer said +-0.25 render px; the projection in the
  engine's per-view cbuffer displaced the frame by `-cb5*r` around `((1-r)/2, -(1-r)/2)` (r = render/display):
  +-0.25 DISPLAY px plus an alignment of render samples to display pixel centres. The two agree only at 100%. DLSS was
  told twice the real sample spacing and misplaced every new sample by 0.125 px, alternating - a checker its
  history locks into on a still camera. Independent check: the sub-pixel image shift between two consecutive frames
  of a still scene (least-squares on gradients, calibrated on synthetic shifts) was 0.25 px, not 0.5.
- **Fix:** hand NGX the projection's displacement - here `(-cb5.x*rx + (1-rx)/2, -cb5.y*ry - (1-ry)/2)` (x right,
  y down) - not the TAA constant. Keep a live A/B and log the projection's measured value beside the formula at
  whatever scale runs. Harness at 50%: still error 1.35 -> 0.99, flicker 0.086 -> 0.049.
- **Lesson:** the TAA's jitter field is what the TAA un-jitters with, not necessarily what the projection did -
  an engine's own 2-frame TAA hides a 2x error as slight blur. Read the projection (P[0][2], P[1][2]) from the
  cbuffer writes in an input capture before trusting any jitter field, and re-check at a second render scale. A
  sign/scale sweep judged at one scale (Wildlands' was done at 100%) cannot see a scale-dependent error.
- **Verify:** capture two consecutive frames + every cbuffer write (methodology §35); find the projection rows by
  value (P11 is unique), compare its jitter terms frame by frame with the field you pass; shift-estimate a still scene.
- **Status (2026-12-09):** real input errors, measured from captures and fixed; the tester saw no visible change
  from either live switch - the artifacts reported were B55 and preset K's history trust (B36).

## B54 — The game's TAA adds the current jitter to mover vectors; DLSS gets movers that vibrate every frame
- **Symptom (Wildlands, 2026-12-09):** grass, hair, characters and vehicles shimmer at every scale including DLAA;
  static geometry is calm. The game flags wind-animated vegetation as movers (colour alpha), so it hits foliage most.
- **Cause (VERIFIED from captures):** the compose transcribed the game's mover branch `prevUV = uv + mv + cb5.zw`.
  The velocity buffer is already jitter-free; the bias suits the game's own resolve, not DLSS. Idle movers' vectors
  read (+0.11,+0.21) then (-0.40,-0.31) px - alternating with the jitter's sign - and (-0.14,-0.05) both frames once
  the jitter is subtracted. The static (depth-reprojection) branch was clean, which hid it: whole-frame MV stats
  looked fine.
- **Fix:** drop the bias for DLSS (mover and static vectors must share one convention: jitter-free). Harness, truck
  pixels: flicker 0.709 -> 0.076 at 100%, 1.315 -> 0.113 at 50%.
- **Verify:** in a capture of a still scene, split vectors by the mover flag and compare consecutive frames: an
  alternation matching the jitter's sign is this bug. "Transcribe the TAA verbatim" is right for the decode, not for
  terms that serve the TAA's own resolve.
- **Status (2026-12-09):** real input errors, measured from captures and fixed; the tester saw no visible change
  from either live switch - the artifacts reported were B55 and preset K's history trust (B36).

## B55 — K + an IsHDR exposure that lifts bright content above 1.0: streak rows lock into still skies after motion
- **Symptom (Wildlands, 2026-12-09, preset K, 50%):** after the camera moves and stops, flat bright
  areas (daylight sky) settle within seconds into horizontal dotted streak rows that stay while the view is still.
  Neither the jitter nor the motion-vector fixes (B53/B54) change it.
- **Cause (VERIFIED by replaying an in-game capture):** B52's exposure (1/mean display luma) is 2.1-2.7 in daylight,
  putting the sky at 1.5-2.4 in DLSS's IsHDR view; K then builds the rows into its history once motion stops.
  Exposure 1.0/1.25 clean, 1.4+ streaks; LDR partial; J/F/L/M clean on the same inputs.
- **Fix:** cap the exposure at the highlights - `e = clamp(min(1/mean, 1/bright98), 1, 32)`, bright98 the luma where
  the brightest 2% of the samples begin (a 64-bin histogram in the same one-group pass). Night scenes keep a high
  exposure (few bright samples; harness night trail unchanged), daylight stays ~1.
- **Verify:** a replay that reproduces it - see methodology §36: a still loop of captured frames is clean, a pan then
  a still hold is not.
