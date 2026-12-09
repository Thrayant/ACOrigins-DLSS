# Methodology — how to run this work

The doctrine behind every integration in this family, each rule with the incident that taught it.
Section numbers are stable anchors (other skills cite them). §34-§35 are the newest.

## Contents
§1 economics · §2 ground truth · §3 verify the experiment · §4 decision tables · §5 falsify ·
§6 confounders · §7 hypothesis ledger · §8 reading logs · §9 crashes and hangs · §10 threads and
lifetimes · §11 cleanup · §12 parking · §13 finished builds · §14 commit first · §15 price the real
configuration · §16 optional inputs and controls · §17 readback probes · §18 classify failures ·
§19 session markers · §20 crash reports as a set · §21 porting · §22 numbers beside verdicts ·
§23 dwell time · §24 self-dumping and lying instruments · §25 constants · §26 edit the output ·
§27 overlap is not mechanism · §28 instruments fixed by construction · §29 ports as perf fixes ·
§30 patch scripts · §31 frame budgets · §32 snapshot the machine · §33 check the precondition ·
§34 a harness must exercise the error's derivative · §35 capture the inputs in the player's run

## §1 The economics
You cannot attach a debugger; a tester plays for a minute and reports. Test runs are the scarce
resource, so maximise information per run: answer statically whatever can be (disassembly, source,
file sizes, DXVK source); never spend a run on a build you have not verified loads; one behavioural
change per run, unlimited cheap diagnostics; write the decision table first.

## §2 Ground truth, in order
Disassembly/reflection > captured traces > this run's logs > readable vendor source > user reports
(real observations, unreliable diagnoses) > your priors. ACO's "motion-vector pass" was water
lighting for weeks; one reflection dump settled it. When you write "probably" about a resource's
identity, dump it.

## §3 Verify the experiment before the theory
First suspects when "the fix didn't work": (1) stale binary (game running at deploy); (2) the copy did
not take (byte size); (3) the setting is not what you think (log effective settings at boot; `setx`
does not reach a running launcher); (4) the diagnostic gated itself out.
**Build the stamp on day one:** every binary writes `compiled <__DATE__ __TIME__> | module <name>
<size> B, written <mtime>` as the second line of its log, from the truncation branch. `__DATE__` cannot
go stale (a git hash from a generation step can); size and mtime are read from disk at runtime; each
binary stamps itself, so a mismatched pair is visible at a glance.

## §4 The decision table
Before every run write: purpose; the single change (or "diagnostic only"); added diagnostics;
predictions "if A ⇒ H1 confirmed/dead, next X; if B ⇒ H2; if neither ⇒ the model is wrong earlier";
tester instructions with what success and failure look like; rollback. If the outcomes do not
discriminate, redesign. Exemplar: three exact-match counters of one predicate at three observation
points (bind, push, draw) separated three event-ordering hypotheses in one run.

## §5 Falsify
Prefer the test that kills a hypothesis outright: disable the whole pass; force SR off; register
empty handlers. A probe build that answers a binary question beats three realistic runs. Make fix
predictions specific ("evaluate drops to X **and** fps rises"); a half-confirmed fix is a diagnostic
gift (an early Flush cut the timer but not the fps, which killed the original diagnosis).

## §6 Confounders
List everything that changed between last-good and first-bad: code, config, files, driver settings,
reboots, overlays, where in the world the measurement was taken. ("G-Sync broke after the reboot" =
DLSS set to None the same hour; "DXVK 3.0.1 is 27% faster" = a different area.) For intermittent
bugs demand several runs per configuration (2-of-5 reproduction means one clean run proves nothing).
Compare the actual signature (module+offset, log lines) before saying "same crash".
**§6b When an A/B comes out backwards, decompose the frame.** Subtract the terms the variable cannot
reach (driver sleep, upscaler evaluate) and compare the rest against the within-arm spread. A residual
gives an upper bound even for a null. A column you did not instrument prints "not subscribed", never 0.

## §7 The hypothesis ledger
CONFIRMED (with evidence), DEAD (with what killed it), OPEN (ranked by probability × cost, each with
its test). Dead stays dead without new evidence. When every hypothesis dies, say so and widen — that
is a result.

## §8 Reading logs
Rates, not instances (×251 in 3 min at 60 fps = every other frame). Ratios between counters
(captures : consumers : executes = 1:1:1). Log payload values when staleness is suspected. Absence is
evidence only when presence was guaranteed. Rate-limit every always-on warning (an unbounded logger
turned an AV storm into a 38 MB log).

## §9 Crashes and hangs without a debugger
Crashes: a vectored handler for severe codes + unhandled filter writing code, module+offset, thread,
hard-capped; WER LocalDumps as backup; correlate timestamps across all logs. Hangs: the tester leaves
it frozen; dump the live process (`MiniDumpWriteDump`); scan thread stacks for return addresses into known
modules (over-reports; read as "involved"). A GPU device loss looks like a hang (§18).

## §10 Threads and lifetimes — answer before writing a hook
Which thread runs it and what does it hold (a lock fine on one thread deadlocks another); the
lifetime of every captured handle (games create and destroy devices); when delayed work runs relative
to captured state (snapshot at capture); what happens with garbage state (degrade to "do nothing this
frame"); registration order (module `OnLoad` handlers run before Luma core's — verify with sequence
numbers).

## §11 Cleanup
- Strip only what is answered, as its own verified change; a strip is a change (a "no-op" copy was
  load-bearing GPU initialisation).
- Strip with a compile-time switch, verified by grepping the built binary for a string that must
  survive and one that must not (stubbing the log wrapper also deletes code computed only to be
  printed; anything that must survive calls the host's log directly).
- Config strips: enumerate keys with a regex that matches digits (`^[A-Za-z_][A-Za-z0-9_]*=`);
  removing a key is safe only if the code default equals the removed value (a dropped `fg_v2=1` with
  default 0 switched architectures).
- A build that carries a live experiment keeps a ~6-line surviving channel: build stamp, the state
  the result depends on (preset), the experiment's arrived/ignored line.
- Name the failure classes the acceptance run could not see (slow decay, exhaustion, drift) and keep
  the instrument that would catch them; a per-frame CSV survived ACO's strip by accident and carried
  the whole 1.50× decay diagnosis.
- Phase-end sweep: WER keys, env vars, launcher scripts, A/B leftovers, diagnostic builds.

## §12 Parking
Set the checkpoint before the hole ("two more runs, then park"). Restore the known-good build, write
state + dead list + next probes, tell the user what it costs them, and document permanent
limitations in source at the code site a future attempt would touch.

## §13 Working on a finished build
Default to "do not break it". Get a discriminator first (SDR stable, HDR crashes ⇒ one path differs).
Ask what the existing code's choice protects against (a removed `InterlockedIncrement` was preventing
the collision it was blamed for). One variable per run; prefer a runtime toggle to a claimed fix;
restore the known-good the moment an experiment fails.

## §14 Commit before you experiment
Everything in git, committed per change; check for nested repos (a gitlink commits nothing) and
detached heads; never push.

## §15 Price the configuration the runtime actually runs
Read it from the runtime's own log (render size from the actual input texture; preset from NGX's log),
never the settings file. DLAA × transformer preset × no FP8 path is three multipliers at maximum.
Price GPU time per frame, not fps, and check GPU utilisation at the player's settings first (at a cap
with the GPU at 35%, savings go to idle).

## §16 Optional NGX inputs, controls, and the edge smear
- **The border smear on pans is a preset behaviour** (B36): J/K smear, F/L do not, identical inputs.
  Not resolution (50% and 100% measured identical), not FG, not starvation. Present K vs F vs L to
  the user; it is their trade.
- **A preset is a different network with different consumed inputs.** `pInBiasCurrentColorMask`:
  whole-frame 1.0 shimmers on F, does nothing on K — confirmed on three integrations and both
  backends. `pInIsParticleMask` and the "research purposes" block are inert; `DLSS.TransparencyLayer`
  is a `#define`, not a feature. Never record "input X is inert" without the preset.
- **Sweep protocol:** whole-frame control first (must look obviously wrong, or the input is inert),
  then a routing null (a 1-2 px band), only then real widths.
- **"No visible change" has three explanations:** ignored, never arrived (optional NGX inputs are
  nulled silently when their resolve fails — log each one's fate), or the game's own mask does not
  mark what you assumed. The whole-frame control separates them; a positive control on a proven input
  (MVs at 0%/200%) proves the delivery path once and for all.
- **No MV value means "no history":** zero means "history is right here". Compute a region with MVs,
  signal it with the mask.
- "No history" is a per-pixel test (reproject, did it leave the frame?), not a fixed band; a ramped
  band in a motion field is a shear.
- To see a set, drive an existing parameter to an absurd value — but not past a clamp (amplifying an
  already out-of-bounds vector paints nothing).
- **"Can't really tell" is an absent instrument:** ask what it was compared against; make the
  variable hot-swappable and rerun.

## §17 GPU→CPU readback probes fail silently — five ways
Gated on an assumed condition (a deferred context cannot Map); the instrument starves itself
(`DO_NOT_WAIT` with a copy always in flight); stale staging read as fresh; a trigger that requires
leaving the scene (an ini edit = alt-tab = pause menu); ungated per-pixel cost. A diagnostic carries
identity (generation stamp), liveness (a field that cannot be zero) and integrity (contributor count),
and fails loudly naming which half broke. Source reading was consistently right in that session;
causal intuition was not.

## §18 Classify the failure before debugging it
A device loss freezes the picture and spins the runtime forever: identical to a hang. Two commands
first: nvlddmkm events in the System log (153 alone = hung work; 13 + 153 = a different signature) and
the first `VK_ERROR_DEVICE_LOST`/`DXGI_ERROR_DEVICE_RESET` in the runtime logs. The subsystem that
reports first submits most often; it is not the cause. `VK_EXT_device_fault` saying nothing still
separates hung work from invalid access; the next instrument is a breadcrumb ring. Creating an HDR
swapchain and scanning one out are two claims.

## §19 A log without a session marker is not this session
Every log gets a banner and per-launch truncation decided from state that survives module reloads
(log mtime vs process creation time), never a static flag. Find the banner above any line you quote.
A logging feature you know you added, missing from the log, dates the binary.

## §20 Read crash reports as a set
| across reports | meaning |
|---|---|
| same small offset every time | null + member |
| different arbitrary addresses | use-after-free |
| same instruction, page-aligned READ (`…000`) | fixed-size copy over-reading a smaller source (B38) |
| small unaligned READ, or EXECUTE at 0 | a virtual call on a dead object (a much smaller search space) |
The user's workaround names the gate (ask what it must be gating). "I can't reproduce it" is not
absence when the trigger is a race set by the user's overlays. Measure the mechanism's precondition,
not a proxy (creating a device is not creating a sampler). A true negative from a machine without the
disease is evidence about that machine. A live-set counter cannot see churn — ask what erases it and
when it is sampled. Confirm from one log by timing: the path can first run only after event E; E is
logged; the log ends at E + 1 ms (and exclude whatever else was new in that window; check the build
number first). Breadcrumbs written by every thread name the busiest handler; make them thread-local.

## §21 Porting to "the same engine"
Origins → Odyssey moved a few constants; Odyssey → Wildlands moved all of them. "Same engine" is
lineage, not layout. Seven silently-wrong inherited facts:
| # | fact | catalogue |
|---|---|---|
| 1 | which context the pass runs on | B30 |
| 2 | delivery format | B26 |
| 3 | MV convention (`uv ± mv`) | B3 |
| 4 | what the velocity buffer contains | B28 |
| 5 | depth type, ordering, typelessness | B29 |
| 6 | which CPU API writes the constants (not in any bytecode) | B31 |
| 7 | the upscaler's linked conventions (jitter sign follows MV sign) | B32 |
Also: draw kind (`DrawInstancedIndirect` reaches an add-on only through `draw_or_dispatch_indirect`),
render-target count, helper shaders run several times a frame. **Port the method that produced a
constant, not the constant:** read the whole disassembly; re-derive every number with its source
instruction; diff the two games' facts in a table; audit gates and latches for the events that
release them; grep new code for objects created and never bound.
**§21a** Look for the shader container first (Wildlands: 1932 DXBC blobs in
`shadercontainer_engine_win64_f.dll`, CRC-32 = the add-on's hash; Phase 0 closed offline in a
second). **§21b** Delete controls the new game cannot need; a default-off landmine is not harmless.

## §22 Print the measurement beside the verdict
A probe printed `NO MATCH` 184 times; its numbers on the same line showed the real relationship
(the jitter in UV, exactly half). Verdicts encode what you believed; numbers are what you measured.
Log both sides of any transform (value read, value sent). Retarget a probe rather than deleting it.

## §23 Dwell time
A control that resets a temporal accumulator measures the transient for seconds after each change.
Forty switches in three minutes said "no difference"; two minutes per setting found B32. Put the dwell
in the test instructions and check it from the log's timestamps. **§23a** Report intervals (120, 600)
and jitter periods (2, 8, 16) are commensurate by default: log N consecutive frames from a ring.

## §24 When the hang is unreachable, make the process dump itself
A watchdog + `MiniDumpWriteDump` (dbghelp resolved at use; thread stacks only, ~1.2 MB; every failure
logged by name) + an arm-before-launch watcher that kills the game when a dump appears.
Instruments that lied on the way: **24a** two modules share a base name in every proxy stack
(`d3d11.dll`, `dxgi.dll`) — tag by path; a return-address scan shows neither direction nor truth.
**24b** a report budget spent by startup noise (10 694 first-chance exceptions in 78 ms) — re-arm at
first present; a count from an instrument that stopped counting is not a measurement. **24c** an A/B
must not eat its control (`CREATE_ALWAYS` logs: keep a `.prev`). **24d** stripping an extension name
does not strip the extension (neutralise feature bits; unlink pNext at swapchain/present). **24e** a
build-script default naming a version you no longer ship.

## §25 Constants
**25.1** A scale-free epsilon cannot bound a quantity with units (`abs(w) < 1e-5` rejected 0% while
MVs hit 122 M px): use the physical predicate (`w <= 0`, below the near plane), and read the guard
you already have (`abs(pw) < 1e-8` let every negative w through). **25.2** Test the inputs, not the
derived quantity. **25.3** Prove usable fields with a per-field change tally.

## §26 Edit the output, not an input (technique valid, target was wrong)
When an artifact survives every NGX input, the output is a texture you own that no preset can
decline. Built for the edge smear and it repaired nothing — the starved set was the wrong target
(B36). Keep the technique; a colour-blend ramp is fine where a motion ramp is a shear.

## §27 A set that overlaps the artifact is not a set that explains it
**27a** During a pan everything interesting sits at the leading edge. Compare the set's share of the
signal with its share of the area; find the configuration axis (a preset) that would refute it for
free. **27b** Write what the metric reads if the hypothesis is false before building it.
`|output − upscale(input)|` measures detail reconstruction; compare at matched frequency (Luma Graphics
Analyzer `recon_export.hpp`).

## §28 An instrument fixed by construction agrees with itself
A GPU span from first execute to present is the frame period: it printed GPU-BOUND at 70% load. Ask
what reading would falsify it; believe the tester's crude external number over a precise internal one.

## §29 Ports proposed as performance fixes
Ask what the port changes about the cost you are trying to remove, and measure that cost cleanly
first. The "native D3D11 NGX tax" that made D3D12 and Vulkan ports look necessary was NVIDIA's DLSS
indicator (B11, §32). Independently true: DXVK's safe Vulkan submit path drains DXVK's CS thread, and
joining DXVK's own submission (the async bridge) removes that.

## §30 A patch script that exits before writing discards edits it reported "ok"
Write per successful edit or collect failures; then grep the file for what you added.

## §31 A duration around a call cannot name a limit — build a frame budget
`frame = cpu busy + blocked-in-upscaler + blocked-in-present`, measured per frame, before optimising.
GPU-limited, CPU-limited and de-pipelined all read the same around one call. **31a** A block that
relocates without changing the frame was never the cost; and a removed wait that leaves the frame
unchanged does not prove GPU-bound (flip-model throttling moves it to Present).

## §32 Snapshot the machine when a result is too good (2026-10-07)
Luma runs L1-L3 measured NGX's D3D11 evaluate at 0.06-0.10 ms against a "known" 1-6 ms; the numbers
were recorded, the session was not, and the cause was hunted in code for eight runs. It was NVIDIA's
on-screen DLSS indicator, a registry toggle. When a known cost vanishes or appears between sessions,
capture the session before theorising: boot time, debug overlays and their registry values
(`ShowDlssIndicator`, with the key's last-write time), GPU clocks/pstate during the run
(`nvidia-smi`), the process list, driver and runtime DLL versions, the driver profile (a DRS export).
Then A/B the same build in another session before crediting the code.

## §33 Check the precondition holds before trusting a lever
L3 A/B'd the device's maximum frame latency 1 vs 3 and saw no change; the swapchain was a waitable
flip-model one that nobody waited on, so the device value was never applied. Before a run whose
answer depends on a mechanism firing, confirm the mechanism can fire in that configuration (read the
API rules, log the effective value).

## §34 An analytic harness must exercise the error's derivative (2026-11-27, FH2)
FH2's harness checked the replayed motion vectors against a scene that only panned, so every position
had the same vector, and a replay computed at the wrong position (B49: off by the jitter) passed
exactly. A zoom in the scene's reprojection made position matter: the right model then fits to 0.000 px
and the wrong one is off by exactly `(zoom - 1) * j`. For each input, ask which mistake would leave this
scene's expected value unchanged, and add the motion (zoom, rotation, depth parallax) that changes it.
Run the known-wrong variant as a negative control every time: a check that cannot fail is not a check.
The same harness caught B51 and B48's undrawn edge, so mirror the game's draw *geometry* too (viewport
offsets, edges), not only its shaders.

## §35 Capture the inputs in the player's run (2026-11-27, FH2)
Three artifacts the player described in words ("a vignette-like band", "trees shimmer", "the antenna
ghosts") were settled from two key presses: F8 read back three consecutive frames of everything DLSS got
and gave (colour, depth, vectors, stencil, output) plus a JSON of jitter, flags and preset, written four
frames later by a worker thread. Offline, per-row and per-column statistics found the undrawn edge
(B48), a crop of the aerial showed the ghost one frame's motion away with correct vectors (B50, and it
killed the "missing stencil class" theory), and the vector magnitudes (220-350 px per frame) located the
B49 error. Build the capture before the second artifact report, not after a third guess; health-check
it in the harness (the decoded stencil classes, exact vectors) before handing it over. Its hotkey must
not collide with another add-on's (FH2's lamp probe also used F8).

## §36 Replay a capture through NGX - and give the replay the motion history (2026-12-09, Wildlands)
A capture (§35) holds a few frames of what DLSS got and gave; feeding them back through NGX offline (the same DLL,
D3D11 and the add-on's own Vulkan backend gave byte-identical outputs) separates "DLSS makes this from these inputs"
from "something else on the path does". Loop a still camera's frames in jitter order (Wildlands: 0,1). The trap: a
still loop converges clean, and the in-game artifact (sky streaks) needed HISTORY - a slow pan (integer shift of the
captured frame with matching vectors) then a still hold reproduced it exactly, and then every lever (exposure, LDR,
preset, jitter) could be scored in minutes. Fresh dither per frame, exposure drift and frame time did not matter.
Score with a direction-aware metric (row vs column differences) when the artifact has a direction.
