# Architecture — decisions and why

Each section records a decision, the alternatives, and the reason. **Change any of it if you find
something better — but record the reason, because a decision without one gets re-litigated every
few sessions.**

---

## 1. Host: our own ReShade 6.x build, shipped as `dxgi.dll`, loading our `.addon64` beside RenoDX

> **⚠ DECISION CHANGED AGAIN 2026-08-06, by the user, on the record, with the trade-offs stated.**
> The mod now ships **our own build of ReShade** as `dxgi.dll`, with its UI stripped down to a
> single DLSS panel. §1a below records what that costs and the invariants that keep constraint 3
> (coexistence with RenoDX) satisfied *despite* the fork. Everything from 2026-08-05 downward is
> kept because the add-on half of it is unchanged and still correct.
>
> **⚠ DECISION CHANGED 2026-08-05, by the user, on the record.** The original scaffold chose a
> `version.dll` proxy + MinHook specifically to avoid depending on ReShade. The user's actual
> requirement is narrower and different: **drop Luma, keep ReShade.** The mod must ship the way
> PureDark's and RenoDX's do — a plain add-on that loads next to other people's add-ons. The
> superseded reasoning is kept below because it is still correct *for its own question*.

---

## 1a. The fork: what it is, what it costs, and the four invariants

**Decision (user, 2026-08-06): build ReShade from source, strip the UI to our DLSS panel, ship it
as `dxgi.dll`.** The alternative offered and declined was stock ReShade bundled in the archive with
our panel as one tab among ReShade's own.

**Why this is not the same mistake as Luma or PureDark.** PureDark's fork is ReShade **5.9.2**,
which predates the 6.x add-on API — RenoDX's `.addon64` physically cannot load in it. That, not the
forking, is what makes his stack exclusive. A fork of **6.8.0+ with add-on support compiled in**
still loads every third-party `.addon64` in the folder. The user chose the fork with that
distinction explained.

**What it costs, recorded honestly so nobody re-derives it as a surprise:**

- We maintain a ReShade build. Upstream fixes need re-merging.
- Our `dxgi.dll` **overwrites whatever ReShade the user already had**, including their settings and
  their other add-ons' expectations. This is the real support burden and the Nexus page must say so.
- The "published as original work" claim acquires an asterisk. ReShade is **BSD-3-Clause**
  (`Copyright 2014 Patrick Mours`, verified 2026-08-06 against upstream `LICENSE.md`), so a modified
  binary redistribution is *permitted* and *requires* reproducing the copyright notice and
  disclaimer. Clause 3 additionally forbids using the author's name to promote our mod.
  **`THIRD-PARTY-LICENCES.txt` is now mandatory, not a Phase 7 nicety, and the Nexus description
  must state that the included `dxgi.dll` is a modified ReShade.** See `docs/LEGAL.md`.

**Four invariants. Breaking any one of them re-breaks constraint 3.**

1. **Add-on support stays compiled ON**, in the full form that loads unsigned third-party add-ons.
   The moment it is off or restricted, RenoDX dies and the whole point is lost.
2. **We only ever remove UI.** No changes to the hooking layer, the add-on loader, the event
   dispatch, or the API surface. Every behavioural change lives in our `.addon64`, never in the
   fork. This keeps the fork a re-mergeable patch rather than a project.
3. **The add-on must keep working under a stock ReShade 6.8.0+.** It is a plain `.addon64` with no
   dependency on anything we added. This is the escape hatch: if the fork becomes a liability we
   drop it and lose only the UI polish. It is also what makes invariant 2 testable.
4. **The patch set is committed as diffs, never as a vendored source tree.** `external/reshade-src/`
   is a gitignored clone pinned to a tagged upstream commit; `reshade-fork/` holds our patches and
   the build script. Anyone can reproduce our `dxgi.dll` from upstream + our diff.

**Decision: build `ACOrigins-DLSS.addon64`, a ReShade add-on against the stock upstream ReShade
add-on SDK (`external/reshade/`, pinned to release **v6.8.0**, API version 20, BSD-3-Clause OR
MIT). No Luma, no framework fork, no proxy DLL of our own.**

Why this is right on merit and not merely what was asked for:

- **Coexistence stops being a design problem and becomes a property.** Several `.addon64` files
  load side by side under one ReShade. `renodx-asscreedorigins-odyssey.addon64` is already in this
  user's stack and working. A proxy DLL has to *negotiate* with ReShade; an add-on simply sits
  next to it. This was constraint 3 in `CLAUDE.md` and it is now satisfied by construction.
- **It deletes the riskiest code in the project.** The `version.dll` route obliges us to hand-write
  VMT hooks over `ID3D11Device`, the immediate context and every deferred context, plus per-context
  command-list state tracking and resource lifetime tracking. That is precisely the layer where
  this class of mod dies, and ReShade has already solved it, in public, under test, for years.
  Verified present in the pinned SDK — every event the integration needs exists:
  `init_device` · `init_command_list` / `destroy_command_list` · `init_pipeline` ·
  `bind_pipeline` · `push_descriptors` · `bind_render_targets_and_depth_stencil` ·
  `draw` / `draw_indexed` (returning `true` skips the draw) · `map_buffer_region` /
  `unmap_buffer_region` (the jitter shadow) · `execute_command_list` /
  `execute_secondary_command_list` (deferred pairing) · `present`.
- **The licence is clean.** BSD-3-Clause OR MIT, header-only, resolved at runtime out of the host
  module. We ship the notice in `THIRD-PARTY-LICENCES.txt` and every line of the add-on is ours.
- **It costs nothing measurable.** ACO bug B12 established by direct probe that ReShade's draw-event
  *emission* is free at ~113–157 draws/frame; the 15–20% tax was entirely in **Luma's** handler
  bodies. We are not shipping those. Our handlers do a hash compare and return.

Alternatives, and why not (the original analysis, still valid):

| option | verdict |
|---|---|
| **`version.dll` proxy + MinHook** | no install dependency, but we write and debug the whole D3D11 interception layer ourselves, and coexistence with ReShade add-ons becomes an open question instead of a given. Superseded. |
| **proxy `d3d11.dll`** | gives `D3D11CreateDevice` directly — **but it collides.** ReShade and DXVK both install themselves as `d3d11.dll` or `dxgi.dll`. Users have those. |
| **proxy `dxgi.dll`** | same collision, and device creation lives in `d3d11.dll` anyway. |
| **fork ReShade (what Luma does — *and what PureDark does*)** | hard no. That is the thing we are removing. |

**Verified 2026-08-06 — PureDark's mods are the *wrong* model to copy, and this settles it.**
`PureDark Collection 260108\Assassin's Creed\...\dxgi.dll` reports
`FileVersion 5.9.2.4` / `ProductVersion "5.9.2 UNOFFICIAL"` / `FileDescription "crosire's ReShade
post-processing injector for 64-bit"` / `OriginalFilename "ReShade64.dll"`. His upscaler
(`mods\ACMUpscaler.dll`, `CompanyName "PureDark"`, packed) is loaded by that fork out of a private
`mods\` folder — it carries no `ReShadeRegisterAddon` reference and is not a stock add-on.

So PureDark's shape is **a ReShade fork that owns `dxgi.dll` plus a private plugin loader** —
structurally identical to Luma, and a full major version behind the 6.x add-on API that RenoDX
requires. His stack and a RenoDX stack cannot both be installed: there is one `dxgi.dll` slot and
his fork cannot load a `.addon64`.

What is worth copying from him is the **install ergonomics** — self-contained, drop-in, no editing
anyone else's config, DLSS runtime shipped alongside. Not the host.

**Consequence — a real, accepted cost:** ReShade (6.8.0+, the build **with full add-on support**)
becomes a stated requirement on the Nexus page. That is the same requirement RenoDX carries, and
the same audience.

**Consequence — the add-on must be defensive about the host.** ReShade creates short-lived probe
devices at launch (B17); only the device that gets a swapchain is real. Never run expensive init
on a probe.

---

## 2. NGX backend: D3D11, not Vulkan

**Decision: `NVSDK_NGX_D3D11_*`.**

The previous project used NGX's **Vulkan** backend through DXVK's interop, specifically to escape
a real problem: **NGX's D3D11 `EvaluateFeature` synchronises internally**, and on a CPU-bound game
that cost measurable frame time (`dlss-modding` bug catalog, B11).

We take that cost here, deliberately:

- avoiding it requires DXVK, which this project exists to not require
- it is a *CPU* cost, and it is bounded and measurable
- most published DLSS injectors for D3D11 games live with it

**Do not treat it as a bug when you measure it in Phase 4.** It is the known price of the
no-DXVK constraint. Measure it, write the number down, and tell the user what it is.

---

## 3. Interception: ReShade add-on events, dropping to native D3D11 where needed

> **Superseded 2026-08-05 alongside §1.** The VMT-hooking analysis below is kept because it is
> correct, and because it names the exact API surface we now get from ReShade for free.

**Decision: subscribe to ReShade add-on events; call `get_native()` for the raw
`ID3D11Device*` / `ID3D11DeviceContext*` wherever we need to talk to D3D11 or NGX directly
(snapshot copies, the MV-decode dispatch, the evaluate).**

| what we need | ReShade event | the D3D11 call it stands for |
|---|---|---|
| identify the bound pixel shader at the draw | `bind_pipeline` (+ `init_pipeline` for the hash) | `PSSetShader` / `CreatePixelShader` |
| the interception point | `draw`, `draw_indexed` — **return `true` to skip the game's draw** | `Draw*` |
| the TAA input SRVs at draw time | `push_descriptors` | `PSSetShaderResources` |
| where TAA's output goes | `bind_render_targets_and_depth_stencil` | `OMSetRenderTargets` |
| the jitter, out of a dynamic cbuffer | `map_buffer_region` / `unmap_buffer_region` | `Map` / `Unmap` |
| deferred-context pairing | `execute_command_list` / `execute_secondary_command_list` | `ExecuteCommandList` |
| per-context state | `init_command_list` / `destroy_command_list` + private data | (no equivalent — we'd have written it) |

A COM wrapper class (your own object implementing `ID3D11DeviceContext` and forwarding) is the
obvious hand-rolled design and it is a trap: the game can obtain the *real* interface pointer
through `QueryInterface`, `GetImmediateContext`, or any of a dozen other paths, and then your
wrapper is silently bypassed for some calls and not others. VMT hooking avoids that — and
ReShade's own hooks already are that layer, done properly.

**Handler discipline (this is where B12's 15–20% went).** Every handler we register is: fetch our
private data, compare a hash against a two-entry list, return. No COM queries, no allocations, no
logging on the hot path outside a frame-counter gate. The tax measured on lean handlers of exactly
this shape was **0.01 ms/frame**.

**Deferred contexts are not optional to handle.** Many engines record the TAA draw on a worker
thread's deferred context and execute the command list later, sometimes for the *next* frame while
the current one is still in flight. Your interception must record onto the same context at the same
position, and it must survive more than one captured frame being alive at once. On the previous
project a single pending slot was clobbered by the next frame's capture and presented as image and
HUD flickering at reduced resolution. A small queue of pending evaluates fixed it.

---

## 4. Shader identification: **CRC-32 over the DXBC blob** — the ecosystem's hash, not our own

**Decision: on `init_pipeline`, run `compute_crc32(desc.code, desc.code_size)` over the raw
shader blob and keep a `pipeline handle → hash` map. Compare the bound pipeline's hash at draw
time; never re-hash per draw.**

**Do not invent a hash here, and specifically do not use xxHash or FNV-1a as the scaffold
originally suggested.** Verified 2026-08-05: ReShade's own `examples/utils/crc32_hash.hpp` —
plain CRC-32, polynomial `0xEDB88320`, over the whole blob — is what ReShade's shader-dump
example, RenoDX, *and* Luma all use (Luma includes that exact upstream header). It is the de-facto
identifier for this whole class of mod.

The consequence is worth more than the code it saves: **every shader hash already established for
AC Origins transfers to this project unchanged.** Recon (roadmap Phase 2) is effectively already
done — see §5a. Had we picked our own hash, all of it would have had to be re-derived.

Requirements it satisfies: stable across runs and machines (it is a pure function of the bytecode,
which ships with the game), computed once at creation, and human-quotable in an ini after a game
patch changes a pass.

The header is vendored at `external/reshade/utils/crc32_hash.hpp` (Gary S. Brown, 1986 — "use
without restriction"; no obligation, credited anyway).

**Fail toward vanilla:** if the hash does not match, do nothing at all. A game patch that changes
the TAA shader must degrade to "the mod does nothing", never to a crash or a corrupt frame.

---

## 5. What DLSS needs, and where each piece comes from

DLSS replaces the TAA resolve, so everything TAA consumed, DLSS consumes:

| input | source | notes |
|---|---|---|
| colour | TAA's own colour input SRV | pre-TAA, **jittered**, current frame |
| depth | TAA's depth input SRV | `inverted_depth` flag must match its ordering |
| motion vectors | TAA's MV input SRV | often packed/encoded — expect to write a decode compute shader |
| jitter | the TAA constant buffer | exact sub-pixel offset for *this* frame, in pixels |
| exposure | a 1×1 texture, constant 1.0 | correct for post-tonemap LDR input |
| bias/reactive mask | optional | **transformer presets ignore it entirely** — it is a CNN-era input |

**Snapshot every input whose evaluate is displaced in time from the draw.** Do not hold live
pointers *across a gap* and read them at evaluate time: the game reuses those resources, and you
will feed DLSS whatever happened to be in them later. That is bug B1/B19 in the catalog and it
presents as a black screen or random-texture garbage.

> **Amended 2026-08-06 — see §10 rule 4.** The invariant is about *time*, not about inputs. When the
> evaluate is issued inline at the draw position on the same (immediate) context — the Phase 3 DLAA
> case — nothing can rebind the resources in between and the live SRVs are safe to pass directly,
> saving four `CopyResource`s per frame. The moment the evaluate is displaced (Phase 4's late
> insertion, or a TAA draw recorded on a deferred context), snapshots become mandatory again.
> **Phase 1 must establish which case AC Origins is in before Phase 3 is designed.**
>
> ✅ **ANSWERED — and it is the displaced case. See §11a.** ACO records the TAA draw on a *deferred*
> context, always, so the inline shortcut above never applies here and snapshots are mandatory.
> The one exception is the motion-vector decode, which dispatches *at the draw* and is therefore its
> own snapshot (§11b).

---

## 5a. The target game: Assassin's Creed Origins — recon is already done

**Target confirmed 2026-08-05: AC Origins**, `ACOrigins.exe`,
native D3D11, has TAA. This is a rebuild of the working **`ACO Luma DLSS (DX11)`** mod
(build 2026-07-17) on a Luma-free foundation, not a new integration.

Everything below is **fact established by shader reflection and in-game measurement** on the
previous project — the category `docs/LEGAL.md` §1 calls free to reuse. It is not Luma source and
none of it was copied from Luma source. Because §4 keeps the ecosystem's CRC-32, the hashes are
directly usable.

**Because of this table, roadmap Phase 2 collapses from "weeks of recon" to "one run that confirms
the hashes still match".** Treat it as a hypothesis to verify on run 1, not as gospel — verify by
logging, then proceed.

### The TAA pass — PS hash `0x067B4D18` (same in SDR *and* HDR)

| slot | reflection name | format (SDR) | role for DLSS |
|---|---|---|---|
| `t86` | `TemporalAA_Color` | `R8G8B8A8_UNORM` (HDR: **FP16 holding PQ / BT.2020 code values**, not linear - §15) | pre-resolve jittered colour → DLSS colour input |
| `t87` | `TemporalAA_Motion` | `R8G8B8A8_UNORM` | **packed** motion vectors — needs a decode CS |
| `t88` | `TemporalAA_Depth` | `R32_FLOAT` | linear view-space depth, larger = farther ⇒ `inverted_depth = false` |
| `t89` | `TemporalAA_ResponsiveAA` | `R8_UNORM` | responsive/bias mask → `pInBiasCurrentColorMask` |
| `t90`/`t91` | `*Accumulation` | | history — DLSS does not need these |

> ### ⭐ Confirmed in game 2026-08-06 (build P1-003) — and one thing overturned
>
> All three hashes matched on the first run, and every input format and size matched the table
> above exactly. Two facts are new and both are load-bearing:
>
> **1. The TAA draw is recorded on a DEFERRED context.** `ID3D11DeviceContext::GetType()` says
> `D3D11_DEVICE_CONTEXT_DEFERRED`. So **§10 rule 4 resolves to the expensive branch**: Phase 3
> must snapshot every input into a ring ≥3 and queue the evaluate to execute time. The inline
> "pass the live SRVs, no copies" path is **closed** — it was only ever available on an immediate
> context. Note this also means the AC3 Remastered mod's design could not run here at all: it
> calls `Map` on the command list's native context, which is illegal on a deferred one.
>
> **2. The CB5 field layout below is CONFIRMED** (run 3, P2-004 — an earlier "failure" was entirely
> a bug in our own probe, not in §5a). The dump reads `f[4..5]` = the render size in pixels,
> `f[6..7]` = its exact reciprocals — and `f[12..13]` carries the jitter.
> `ByteWidth=128`, i.e. 32 floats.
>
> **3. The jitter is an 8-phase Halton(2,3) sequence in PIXELS**, verified frame by frame: X takes
> the base-2 values offset to ±0.5, Y the base-3 values, repeating with period exactly 8, max
> magnitude 0.4375. **§10 rule 1 is therefore demonstrated, not merely argued** — the jitter
> reaches us with no readback, no staging buffer and no GPU sync.

`CB5` = `TemporalAA_cbuffer`, float indices:
`f[4..5]` FullResSize · `f[6..7]` FullResSizeInv · `f[8..9]` LowResSize · `f[10..11]` LowResSizeInv ·
**`f[12..13]` SubPixelJitter — already in PIXELS, do not apply a UV→pixel conversion** (that was a
real shipped bug). 8-phase sequence, magnitude ≈ ±0.5.

### Motion vectors — two 12-bit values in RGBA8

```
X12 = (R8 << 4) | (G8 >> 4)
Y12 = ((G8 & 15) << 8) | B8
v   = clamp(X12/2047 - 1, -1, 1)          // 2047 encodes zero
motion_uv = sign(v) * v^4 * 0.2
```

The game samples history at `uv - motion`, so `mvs_x_scale = -render_width`,
`mvs_y_scale = -render_height` hands DLSS its `previous − current` convention unchanged.
**`-1/-1` is a bug.** The TAA disassembly also carries a **far-depth branch** that ignores the MV
texture and reprojects sky via camera matrices (`cb1[57..60]` ClipXYZToWorldPos ×
`cb3[12..15]` worldViewProjPrevFrame); replicate it in the decode CS or the sky smears on pan (B4).

> ⚠ **This paragraph was here, written and committed, before the decode shader was written without
> the far branch — and the sky duly smeared.** Implemented in `P3-016`, confirmed by run 13. The
> sign is settled with four confirmations and must not be made adjustable again. See §11b-11d, and
> read §11c for why three separate written warnings were not enough.

### Upscaling (Phase 4)

At any Resolution Modifier below 100%, **the entire frame including TAA renders reduced** and one
late pass spatially stretches to display resolution — `FullResSize == LowResSize` in CB5. So DLSS
at the TAA position alone is DLAA-at-render-res followed by a cheap stretch, i.e. blurry (B8). The
pass to take over is the **UI-composite**: PS `0x0E86EA53` (SDR) / `0x5410D34A` (HDR), where
`t87` is one trilinear sample of the TAA output (that sample *is* the game's upscaler) and `t86`
is the display-res UI overlay. Register both hashes; the redirect is format-agnostic.

### Known-unfixable, document rather than chase

- **Transparent particles ghost** (fire, smoke) — no motion vectors exist for them. B10.
- **Screen-edge smear on pan** — history starvation. Measured identical at 50% and 100% render
  scale; the only real fix is a guard band and the game owns the viewport. The reactive-mask
  mitigation works *only on CNN presets* (K ignores the mask entirely) and was weighed and
  **declined** by this user in favour of preset K's image quality. Do not re-open it.
- **CPU cost in cities** — see §2. Structural to NGX D3D11.

---

## 6. Output delivery

Write DLSS's output into the texture the game's TAA draw would have written, then **skip the
original draw**. Downstream passes then consume the DLSS result with no further changes.

For true upscaling (Phase 3) the render resolution diverges from the display resolution and you
must find the pass that consumes the low-res scene at display resolution, and redirect it to your
upscaled output. **Do not attempt this until DLAA at native resolution is flawless.**

---

## 7. Config

Plain `.ini` next to the game exe, read with `GetPrivateProfileIntA`.

**Nothing on the present thread may do file I/O at frame rate.** Read the ini on the render thread
on a slow cadence (~2 s), latch the values into atomics, and have every other consumer read the
latch. This is not premature caution — file I/O on the wrong thread has deadlocked a game in this
exact family of mod, via the loader lock.

---

## 8. Distribution shape

```
<game folder>/
  ACOrigins-DLSS.addon64     <- this mod (the whole thing; shaders compiled in)
  ACOrigins-DLSS.ini         <- config, deployed with every build
  nvngx_dlss.dll             <- NVIDIA's DLSS runtime (see docs/LEGAL.md before bundling)

  dxgi.dll                   <- USER-SUPPLIED: stock ReShade 6.8.0+ with full add-on support
  ReShade.ini                <- ReShade's own, user's
  <anyone else>.addon64      <- RenoDX etc., untouched
```

**Compile the MV-decode CS into the binary** (`fxc` at build time → a generated header) rather
than shipping loose `.hlsl`/`.cso`. The previous project's single most dangerous file-level trap
was that deleting a registered shader file while the binary was deployed **stopped the game
launching** — a matched-set hazard that simply cannot exist if there is no set. It also halves the
install instructions.

Keep the footprint small and the install "drop these files in". Anything requiring a user to edit
another mod's config is a support burden you will personally pay for on the Nexus comments page.

---

## 9. Test-stack switching (operational, and load-bearing)

This user's game folder currently holds the **finished** Luma + DXVK + FSR-FG stack: `dxgi.dll`
(Luma's ReShade fork), `-Assassins Creed Origins.addon`, `d3d11.dll`/`dxgi_dxvk.dll` (DXVK),
`vulkan-1.dll` (the shim), `amd_fidelityfx_vk.dll`. **Our mod needs stock ReShade as `dxgi.dll`
and no DXVK — the two stacks cannot be installed at once.**

So testing this project *destroys the working install* unless switching is scripted. Before the
first deploy: back up the complete loose-file set, and ship two one-command profiles (`luma` /
`dlss`) with a byte-size table. The previous project's restore package rescued its install
twice. Never hand-swap files under time pressure.

---

## 9a. Sharpening: our own RCAS pass. **DLSS's built-in sharpening no longer exists.**

**Established 2026-08-06 from the DLSS SDK headers themselves**, which is primary evidence and beats
every forum post on the subject. In `nvsdk_ngx_defs.h`:

```c
#define SR_DEPRECATED_SHARPENING [[deprecated("Sharpness is not supported")]]
...
NVSDK_NGX_DLSS_Feature_Flags_DoSharpening SR_DEPRECATED_SHARPENING = 1 << 5, // Sharpness is not supported
```

NVIDIA removed sharpening from DLSS Super Resolution in 2.5.1. `InSharpness` is still *accepted* by
`NGX_D3D11_EVALUATE_DLSS_EXT` — the helper still writes `NVSDK_NGX_Parameter_Sharpness` — and is
then **silently ignored** by any modern `nvngx_dlss.dll`. It fails exactly the way §5's cardinal
rule warns about: no error, no log line, no visible effect.

> Worth knowing: the AC3 Remastered RenoDX mod sets `eval.Feature.InSharpness = dlaa_sharpness;`
> and exposes it as a user slider. On any current DLSS runtime that slider does nothing at all.
> **Do not validate our sharpening against theirs.**

**Decision: sharpening is our own compute pass over the DLSS output, using RCAS.**

Why RCAS (AMD's Robust Contrast-Adaptive Sharpening, from FSR 1.0) rather than the alternatives:

| technique | verdict |
|---|---|
| **RCAS** | **Chosen.** Purpose-built to sharpen the output of a temporal upscaler. Contrast-adaptive, so it backs off where local contrast is already high — which is exactly where DLSS has already resolved detail and where a naive sharpener produces halos. 5-tap cross, one pass, negligible GPU cost. It is what the previous project shipped, and it is what FSR itself uses for the same job. |
| CAS (the original) | Same idea without the ringing-suppression clamp. Strictly worse here for no saving. |
| Unsharp mask / LumaSharpen | Not adaptive. Produces halos on the high-contrast edges DLSS just cleaned up, and amplifies the residual temporal noise. |
| NIS sharpening | Fine, but tuned for spatial upscaling of a non-temporally-resolved image. Solving a different problem. |

**Where it runs:** on the DLSS output, at display resolution, **before the UI-composite pass**
(§5a). That position is free — the UI is composited afterwards, so the HUD never gets sharpened,
which is the usual complaint about sharpening injected at the swapchain.

**HDR:** RCAS's contrast measure assumes roughly [0,1] input. On the FP16 path the values run well
past 1.0, so the input must be divided by the paper-white scale before the filter and multiplied
back after, or the adaptive term saturates and the filter degenerates into a flat sharpen.

**Licensing:** RCAS is a published algorithm, and algorithms are not copyrightable. We implement it
from the published description rather than copying AMD's `ffx_fsr1.h`, so nothing of AMD's ships in
our binary. Credited in `THIRD-PARTY-LICENCES.txt` regardless, because attribution is cheap and
being wrong about this on a Nexus page is not. See `docs/LEGAL.md`.

---

## 9b. Two corrections from reading the previous ACO module (2026-08-06)

The AC Origins module in `Luma-Framework` is the user's own work (`docs/LEGAL.md` §1a), so it can be
read as a reference implementation. Doing so before writing Phase 3 caught two design errors that
would each have cost test runs. **Its DLSS core is identical in the DX11 build and the newer DXVK
build** — same structures, same bounds — so this is a settled design, not a work in progress.

### Correction 1 — the jitter shadow must learn buffers at MAP time, not at the TAA draw

Our `P2-005`/`P2-007` design learns a CB5 buffer object the first time it is seen bound at `b5` on a
TAA draw. **That structurally misses the first frame of every newly-introduced buffer**, because by
the time the draw is reached the `Map`/`Unmap` for that very frame has already happened. The
previous project measured the engine introducing new CB5 objects *several times per second in
steady gameplay*. That is the real cause of our measured 1–2% unresolved rate, and enlarging the
table (which is what we did) does not address it at all.

**The correct design, and what we now build:**

1. Learn the TAA cbuffer's `ByteWidth` (128) at the first TAA capture.
2. At **Map**: adopt *any* write-mapped buffer whose size matches. Keep a direct-mapped **negative
   cache** of already-rejected buffer objects — this engine maps constant buffers at an enormous
   rate and the size query must run once per object, not once per map.
3. At **Unmap**: validate the *contents* before accepting them, then store per buffer object.
4. At the **TAA draw**: read the shadow of the buffer actually bound at `b5`; fall back to the
   newest validated value from any object if that one is unknown.

### Correction 2 — identity is not enough; the contents must be fingerprinted

The engine reuses the same buffer objects for unrelated data across threads, so a write to a
tracked object is **not** necessarily a TAA write. Accepting on pointer identity alone consumes
garbage as jitter. The validator checks the whole layout, not just one field:

- `f[4]`, `f[5]`, `f[8]`, `f[9]` are plausible integral resolutions (16 … 16384)
- `f[4]·f[6] ≈ 1`, `f[5]·f[7] ≈ 1`, `f[8]·f[10] ≈ 1`, `f[9]·f[11] ≈ 1` (size × its reciprocal)
- `|f[12]| ≤ 8`, `|f[13]| ≤ 8` (the jitter itself is bounded)

Eviction prefers slots that never produced a validated value, so same-size impostors adopted at Map
time get recycled and proven TAA objects stay tracked.

### Settled constants, adopted rather than re-derived

| thing | value | why |
|---|---|---|
| snapshot ring depth | **3** | up to 3 frames' evaluates in flight; the next frame's TAA list is proven to execute *before* the current frame's evaluate runs, so single-buffering is overwritten in place |
| pending-evaluate queue bound | **3** | same reason; a single pending slot gets clobbered and presents as image + HUD flicker |
| stale-entry drop | after **2** presents | entries that never became flushable must not leak |
| exposure | **1×1 R32_FLOAT, constant 1.0** | TAA runs *after* the game's own tonemapping and exposure, so there is nothing left to measure. Not auto-exposure. |
| MV decode output | **R16G16_FLOAT**, UV-space | paired with `mvs_x/y_scale = -width/-height` |
| MV fallback | a **zero-filled** MV texture | when the decode CS is unavailable, ghosting beats garbage |

---

## 10. The CPU budget — the design rules that follow from AC Origins being CPU-bound

> **⚠ Correction pending a run on this stack (2026-10-08).** The "internal evaluate sync" below
> (B11) was measured with NVIDIA's DLSS on-screen indicator likely on. The Luma port of this mod
> (a Luma Framework build of the same integration, run F8, same game and city spot) measured the evaluate at
> **4.9-5.7 ms with the indicator on and 0.09 ms with it off** (73-80 → 91-95 fps). P4-029 logs the
> indicator state and the evaluate's GPU time; if its run shows ~0.1 ms with the indicator off, the
> "floor" here is the indicator, not NGX, and the README's DLSS-cost paragraph changes with it.
> The hard rule below stands either way.

**Added 2026-08-06.** AC Origins is CPU-bound in cities before we touch it, and §2 already commits
us to NGX D3D11's internal evaluate sync. That sync is the floor. **This section exists so that
nothing we write ourselves adds a second one.**

### The one hard rule

> **Never issue a GPU→CPU synchronisation on the render thread. Not once per frame, not ever.**
> `Map(..., D3D11_MAP_READ, 0, ...)`, a `CopyResource` into a staging resource followed by a read,
> and `GetData` without `D3D11_ASYNC_GETDATA_DONOTFLUSH` are all the same thing: the CPU blocks
> until the GPU drains. On a CPU-bound title that is the most expensive single call you can make.

### What the AC3 Remastered RenoDX mod actually does (read in full 2026-08-06)

`hartapfel/renodx` `src/games/asscreed3remastered/dlss.hpp`, 1229 lines. It is the closest public
analogue to this project — same NGX D3D11 backend, same "replace the TAA draw" idea, same ReShade
add-on host — so it is worth being precise about where it helps and where it does not.

| what it does | verdict for us |
|---|---|
| `ReadTemporalAAJitter()`: per-frame `CopyResource` into a staging buffer, then `Map(D3D11_MAP_READ)` on the immediate context, to fetch **8 bytes** of jitter | **Do not copy. This is a full pipeline stall every frame**, in addition to NGX's own sync. It is survivable on a 2012 engine that is GPU-bound; it is not survivable here. We already chose the `map`/`unmap` shadow (§7, roadmap Phase 5) — this is the concrete reason. |
| passes the game's **live** SRV resources straight into `NGX_D3D11_EVALUATE_DLSS_EXT`, with no snapshot copies | **Adopt, for Phase 3 only.** Legal because the evaluate is issued synchronously at the draw position on the same context, so nothing can rebind the resources in between. Saves four `CopyResource`s per frame. **This amends §5** — see below. |
| `RunMotionVectorPrepass()`: a 3×3 min/max-depth neighbourhood dilation CS over the MVs | Skip. DLSS dilates motion vectors internally using the depth we hand it. AC3R's prepass replicates its game's native TAA neighbourhood selection; ours has a different job (unpacking 12-bit-in-RGBA8, §5a) and must not also dilate. |
| `NVSDK_NGX_DLSS_Feature_Flags_AutoExposure` instead of an exposure texture | Skip. Auto-exposure is an extra GPU pass to estimate something we already know: our colour input is post-tonemap, so exposure is exactly 1.0. Keep the 1×1 constant (§5). |
| caches the feature handle, output texture and MV textures; recreates only when width/height/preset/flags change | Standard, and we do the same. Not a differentiator. |
| saves/restores CS shader+SRV+UAV+CB around its dispatch, and OM render targets around the final copy | **Necessary, and incomplete.** It restores only the stages it touches. NGX's D3D11 evaluate is a whole network's worth of dispatches and clobbers more context state than that. Ours must save/restore everything we or NGX disturb — but with a *fixed* struct of `Get`/`Set` pairs, not a per-frame allocation. |
| tracks every pixel-stage descriptor update through `push_descriptors` → `ResolveRegister()` → a pipeline-layout hash-map lookup, for **every draw in the frame** | **Reject — this is the second-biggest CPU item in the file.** See below. |

**Net:** the AC3R mod is a useful confirmation that the ReShade-add-on + NGX-D3D11 shape works and
ships. It contains no mitigation we lack, and two costs we must not inherit.

### What we do instead — four rules

1. **Jitter comes from a `map`/`unmap` shadow, never a readback.** Bootstrap it: the first time the
   TAA hash matches, note the `ID3D11Buffer*` sitting at `b5` and add it to a ≤4-entry watch set.
   Thereafter `map_buffer_region` is a pointer compare against that set, and `unmap_buffer_region`
   reads the ~64 bytes covering CB5 `f[4..15]` out of the mapped pointer *before* the driver takes
   it back. Cost: one pointer compare per buffer map, one short uncached read per frame. The engine
   round-robins cbuffers (§7 of the methodology — "the game is allowed to do anything legal"), so
   the set must hold several entries and converge over the first few frames.
   **Failure mode is benign:** no shadow data yet ⇒ jitter 0 ⇒ a marginally soft frame, not a
   broken one. Log it, don't stall for it.

> ### ⚠ Rule 2 was broken by `P4-004`, and this is the correction — 2026-08-12
>
> **`samplers.cpp` subscribes to `push_descriptors`.** It has since P4-004 added the texture mip
> LOD bias, which substitutes a biased sampler clone at bind time. The rule below still reads as
> though we do not, and every performance statement in this document that rests on it predates
> that change.
>
> **The subscription is not local to samplers.** ReShade gates every descriptor-bind translation
> on a single global `has_addon_event<push_descriptors>()` check
> (`source/d3d11/d3d11_device_context.cpp`, `invoke_bind_samplers_event` and its three siblings).
> Subscribing anywhere in the process therefore makes ReShade build a `descriptor_table_update`
> and dispatch an add-on event for **every sampler, SRV, constant-buffer and UAV bind on every
> shader stage** — and our handler discards all but the pixel-stage sampler ones.
>
> That is precisely the cost the rule below rejects RenoDX for paying. **It has never been
> measured on this stack:** run 17's ladder (`P3-021`) is the only performance measurement this
> project has, and it predates P4-004 by five builds, so its conclusion — "everything this mod
> does outside the NGX call is free" — does not cover the shipping build.
>
> **Not a known regression; an unpriced one.** The `events/frame` line under `LogLevel=2` is the
> instrument. Re-running the R1/R2 rungs with the bias forced to 0 (which makes the handler
> early-out but leaves the subscription in place) separates ReShade's dispatch cost from our own.
>
> The bias itself is user-confirmed to improve the picture below 100% and is not in question.

2. **Pull state at the one draw that matters; do not track state on every draw.** We are a
   single-game, D3D11-only add-on — we do not need RenoDX's general descriptor-tracking layer.
   So we do **not** subscribe to `push_descriptors` or
   `bind_render_targets_and_depth_stencil` at all. Instead, when the TAA hash matches at `draw`
   time, we call `PSGetShaderResources(86, 6, ...)` and `OMGetRenderTargets(1, ...)` once on the
   native context. Those two events are among the highest-frequency ReShade emits; declining them
   removes a per-draw hash-map lookup from every draw in the frame and replaces it with two COM
   calls on the ~1 draw per frame we care about.
   *(These `Get` calls are legal on a deferred context and return the state recorded on that
   context, which is exactly the state the pending draw will use. Remember every returned pointer
   is AddRef'd and must be Released.)*

3. **Gate on pipeline-handle identity, not on a per-draw hash lookup.** At `init_pipeline` we
   CRC-32 the blob (§4) and, if it matches a known hash, store the `pipeline` **handle value** in a
   small fixed array. `bind_pipeline` then sets a per-context `bool` with two integer compares —
   no map, no allocation. `draw`/`draw_indexed` open with `if (!current_is_target) return false;`.
   This is the leanest handler shape the API permits, and it is what makes B12's measured 0.01
   ms/frame achievable rather than aspirational.

4. **Snapshot only where the evaluate is displaced in time.** *This amends §5's blanket "snapshot
   every input at the draw".* The rule is really about *time*, not about inputs:
   - **Phase 3 (DLAA), TAA draw recorded on the immediate context:** evaluate inline, pass the live
     resources. No copies. Nothing can rebind them between the `draw` callback and the evaluate.
   - **Phase 4 (upscaling), or any TAA draw recorded on a deferred context:** the evaluate happens
     later than the draw, so every input **must** be a private snapshot with a ring ≥3. This is
     B1/B19 and it is not negotiable — it cost the previous project seven failed builds.

   **Which case we are in is a fact about the game, not a choice**, and Phase 1 has to establish it:
   *does ACO record the TAA draw on the immediate context or a deferred one?* Note that AC3
   Remastered must be immediate-only — AC3R's code casts `cmd_list->get_native()` straight to
   `ID3D11DeviceContext*` and calls `Map` on it, which is illegal on a deferred context. **Do not
   inherit that assumption.** Log the answer in Phase 1 before designing Phase 3's data flow.

### What is still structural, and what we will actually be able to say

The NGX D3D11 evaluate sync (§2, B11) stays. Roadmap Phase 5 measures it. What this section buys is
that when we quote that number, it is *NGX's* number and not ours — and that is only true if rules
1–4 hold. **If a future change adds a readback "just for a diagnostic", it must be behind an ini
flag that is off by default, and the log line must say so.**

---

## 11. Phase 3 as built — the decisions the runs actually settled

Everything above §11 was written before a frame was rendered. This section records what the eleven
Phase 3 builds and runs 12-14 turned from design into measurement. **Where the two disagree, this
section wins.**

### 11a. AC Origins records the TAA draw on a DEFERRED context

The question §5 and §10 rule 4 both flagged as "Phase 1 must establish this" is answered: **the TAA
draw is always recorded on a deferred context**, and its command list is a separate
`ExecuteCommandList` from the composite's, TAA first. NGX's D3D11 evaluate refuses a deferred
context, so **the evaluate is necessarily displaced in time from the capture** — which puts us
squarely in the case where snapshots are mandatory. §5's "the live SRVs are safe to pass directly"
amendment therefore never applied here.

The resulting shape, unchanged since `P3-011` and confirmed on every run since:

1. **At the TAA draw**, on the game's deferred context: snapshot colour and depth into a ring slot,
   dispatch the motion-vector decode, queue a pending evaluate, and **skip the game's own draw**.
2. **`FinishCommandList`** — the recorded content becomes an `ID3D11CommandList`; follow the
   identity across.
3. **`ExecuteCommandList` on the immediate context** carrying that list — mark the entry *ready*.
   It cannot evaluate here: ReShade fires before the native call, so the list is not yet submitted.
4. **The next immediate-context `ExecuteCommandList`** — evaluate, then `CopyResource` the result
   into the game's TAA output, which the composite then samples.

Ring depth is 3, matching the maximum evaluates in flight. `on_present` ages out anything that never
became flushable, so a stall cannot leak entries.

### 11b. Dispatch the MV decode AT THE DRAW — it is the only place its inputs exist

The decode originally dispatched on the immediate context at flush time, from a copy of the packed
motion texture, on the stated reasoning that a dispatch recorded on the deferred context would
clobber compute state the game owns. **The reasoning was sound and the conclusion was wrong.**

The far-depth branch needs `CB5` (threshold + inverse render size), `CB1` (camera matrices) and
`CB3` (`worldViewProjPrevFrame`). Those are bound on the **pixel stage at that draw** and are gone
by the time the evaluate runs. Three lines get them:

```cpp
deferred->PSGetConstantBuffers(1, 1, &cb1);   // -> b1
deferred->PSGetConstantBuffers(3, 1, &cb3);   // -> b2
deferred->PSGetConstantBuffers(5, 1, &cb5);   // -> b0
```

**No copying is required and none should be added.** The game writes these with
`Map(WRITE_DISCARD)`, which on a *deferred* context is versioned into the command list: a binding
recorded after the write resolves to that version at `ExecuteCommandList`. This is the same property
the colour/depth `CopyResource` snapshots already depend on. An earlier plan in `ROADMAP.md` was to
`CopyResource` all three cbuffers into per-ring-slot private buffers — an entire subsystem, and
entirely unnecessary.

Save and restore every compute binding touched — shader, SRVs 0-1, CBs 0-2, UAV 0 — and unbind the
UAV *before* restoring. `CSGet*` on a deferred context returns the state recorded so far in that
list, which is exactly what has to go back.

Because the dispatch reads `t87` and `t88` live at the draw position, **the dispatch is the
snapshot**: there is no packed-motion copy.

### 11c. The far-depth branch, and the three warnings we walked past

`t87` holds no valid motion for sky and very distant pixels; the game's TAA ignores it past a
`MaxViewDepthParams`-derived threshold and camera-reprojects instead. Decoding it anyway produces
motion of up to **20% of the screen** — the quartic's maximum — and the sky smears into streaks.

**This was written down in three places before the mistake was made:** §5 of this file (the "Motion
vectors" block, committed hours before the decode shader was written), `LEGAL.md` §1a (*"the
fiddliest shader in the project… reusing it removes a real re-derivation risk"*), and the
`dlss-modding` skill's bug catalog entry **B4**. The decode was re-derived from the disassembly
instead — correctly, constant for constant — and the branch was missed, costing a run and an entire
build spent chasing a motion-vector sign that was never wrong.

> **The transferable rule.** A derivation only covers the questions you thought to ask, and "does
> this input have a validity domain?" is not one of them. When a reference for the same thing exists
> and is cleared for reading, **read it as well** — for the cases, not the arithmetic.

### 11d. The motion-vector sign is settled. Do not make it adjustable again

`InMVScaleX/Y = -render_width/-render_height`, and the decode emits the game's vector unchanged.
Four independent confirmations: the game's TAA disassembly (`uv - mv`), the DLSS Programming Guide
§3.6 (`previous - current`), a shipping implementation on this exact game, and catalog entry B3.

### 11e. Presets are different networks, not quality levels

Measured at DLAA, DLSS 310.6.0, every switch confirmed in the log to have recreated the
NGX feature:

| preset | edge smear on pan | cost | consumes bias mask |
|---|---|---|---|
| **K** (default) | yes | baseline | **no** |
| **J** | yes | ~baseline | untested |
| **L** | **none** | ~50% frame-rate loss at DLAA | untested |
| **F** (CNN) | **none** | cheaper than K | yes, measured elsewhere |

Two consequences. **`pInBiasCurrentColorMask` is inert on K** — measured here with the input proven
to have arrived (§11f), matching the same measurement on a Vulkan/DXVK integration, so it is a
property of the *preset*, not the backend. And **the SDK's per-preset text describes which quality
level NVIDIA pairs a preset with, not how it behaves or costs at DLAA** — "default for Ultra
Performance mode" explains where L's cost is meant to be absorbed, not that L is unusable at DLAA.

**K stays the default** (the user's call): L is clean but unaffordable, F is clean and cheaper but
older CNN image quality. The edge smear itself is history starvation and is not fixable without a
guard band, which only the game can render.

### 11f. A diagnostic must be able to tell "ignored" from "never arrived"

Optional NGX inputs that fail to resolve are passed as `nullptr` **with no error logged anywhere**,
so a null result is ambiguous by construction. Every optional input therefore logs its fate by name
on change (`RESOLVED, passed to NGX` vs `resolve FAILED, passed as NULL`), carries a supplied-count
on the interval line, and the declared render subrect is logged against the four inputs' real
dimensions and formats once per resolution change. That is what made run 14's mask null a
*measurement* rather than a shrug.

The same rule split `motion decoded` into `dispatched` (at the draw) and `decoded` (handed to NGX)
the moment those became two sites: one counter spanning both would report a value it never measured.

### 11g. Small NGX rules that are not style

- **Create every NGX-facing texture before releasing the one it replaces.** NGX's out-of-band D3D11
  path tracks resources by object identity; release-then-create invites the runtime to hand back the
  pointer it just freed, and a stale identity on a fresh resource delivers garbage after resolution
  or colour-mode changes.
- **Restore context state around the evaluate.** We run on the game's immediate context before its
  `ExecuteCommandList`; if that call passes `RestoreContextState=TRUE`, D3D11 preserves whatever is
  current at that moment — NGX's leavings, not the game's. Compute stage and OM bindings are saved
  and restored. NGX D3D11 runs compute and does not draw, so that scope is deliberate; widen it
  before theorising if a symptom appears that it does not explain.
- **Drive `InReset` when a feature is created.** A new feature has no history and inherits nothing
  that says so, so the first frame after a resolution, preset or colour-mode change would otherwise
  reproject against whatever the network was left holding.
- The `hdr` flag is derived from the **actual colour texture format** at capture, not from the
  swapchain. That is what the flag means, and it is a better source than the reference's.

### 11h. What the CB5 watch table taught, twice

The jitter shadow is an open-addressed table keyed by `ID3D11Buffer*`, adopting buffers at **Map**
time (§9b correction 1) and validating contents by fingerprint at Unmap (correction 2). Run 12 found
it was **insert-only**: `destroy_resource` left keys in place to avoid truncating probe chains, so
occupancy climbed monotonically toward the ceiling. Nothing crashed — jitter would simply have
degraded to `(0,0)` and the image would have quietly got worse.

Fixed with a distinct tombstone key that lookups probe *through* and insertions may reclaim, plus a
grow to 2048. Runs 13-14 confirm it: **392-394 live, 126-137 reclaimed, stable.** Growing the table
alone would only have delayed saturation.

The reason it was caught at all is that the counter was reported as `live/capacity reclaimed=N`
rather than as a bare number. `447` and `447/512 reclaimed=0` read very differently.

### 11i. Texture mip LOD bias — none, deliberately, until Phase 4

**We apply no bias and touch no samplers.** NVIDIA's Programming Guide §3.5 is the authority:

```
DlssMipLevelBias = NativeBias + log2(RenderX / DisplayX) - 1.0 + epsilon
```

with an explicit ceiling for when that causes trouble — *"without going above
`log2(RenderX / DisplayX)`. Anything less than the recommended value will tend to be
softer/blurrier, so this is going to be a tradeoff between preservation of detail and aliasing."*

| render scale | NVIDIA recommended | NVIDIA ceiling | reference impl (`-3·(1-scale)`) | ours |
|---|---|---|---|---|
| 100% (DLAA) | **-1.0** | 0.0 | **0.0** | **0.0** |
| 50% | **-2.0** | -1.0 | **-1.5** | 0.0 |

At 100% we match the reference exactly — both apply nothing — and NVIDIA's own value would be
*sharper* than the current image. The reference is deliberately gentler than NVIDIA at every scale,
which §3.5 itself supports: the recommended bias *"can sometimes lead to increased temporal
instability, in the form of flickering and/or moiré."*

**Why it is not implemented.** At 100% the correct value is `0.0` by both formulas, so the machinery
cannot be validated at all today; below 100% we do not upscale yet (run 15's log reads
`DLAA <render size>` — **bug B8**, DLSS runs at render resolution and the game stretches the result), so
a bias would be correcting for an upscale that is not happening. **Do not add it before Phase 4.**

**When it is built:** intercept ReShade's `create_sampler` and bias `MipLODBias`. D3D11 sampler
states are immutable and created once at load, so a *runtime* scale change needs an
original→biased clone map substituted at bind time — that is what the reference's "sampler upgrade"
system is, and it is the reason this is not a two-line change.

### 11j. The sharpen pass, and why it exists at all

DLSS has no built-in sharpening any more: `InSharpness` is deprecated, the SDK states "Sharpness is
not supported", and `DoSharpening` does nothing on the transformer presets. So ours is a genuinely
separate **RCAS** compute pass over the DLSS output, dispatched after the evaluate and before the
delivery copy — which puts it *before* the game composites its UI, so the HUD is never sharpened.

Implemented from **AMD's FidelityFX FSR1/FSR3 RCAS, MIT licensed**, read from
the FidelityFX SDK 2.3.0 source — AMD's own SDK, independent of Luma's tree. Luma's `RCAS.hlsl` is not
cleared by `LEGAL.md` §1a and was not opened. `THIRD-PARTY-LICENCES.txt` must carry AMD's notice.

Two constraints that are not tidiness:

- **The 5-tap ring is clamped to the frame edges.** `Load()` returns black outside a texture, and a
  phantom black neighbour at the border reads as enormous local contrast — it would sharpen the
  outermost row into a bright line.
- **The pass is skipped on non-UNORM outputs.** RCAS's peak term assumes values in `[0,1]`, which is
  simply false for an FP16 HDR buffer. HDR sharpening is Phase 6, and guessing here would produce
  something that *looks* like a working feature.

> **How this defect was found, which is the transferable part.** Nobody reported it. The user moved
> the Sharpness slider to 100%, then 33%, then back to 0 — and the log recorded all three moves,
> while `config::sharpness` was read by nothing anywhere in the codebase. **The `overlay:` lines are
> a record of what the user was looking at**, and reading them alongside the counters is how a
> control that silently does nothing becomes visible. Our own `dist/ACOrigins-DLSS.ini` had been
> criticising other mods for exactly this while we did it.

### 11k. What the mod costs, measured — and why that number cannot be improved

**Run 17, `P3-021`, measured on an Ampere-class GPU at a 50% render scale, preset K:**

| rung | fps |
|---|---|
| vanilla, `dxgi.dll` renamed away | 100-110 |
| the whole mod, with **only** the NGX call skipped | 100-110 |
| the whole mod | 65-70 |

**Everything this project does is free. The entire cost is one function call into NVIDIA's DLL.**

That is worth stating precisely, because it retires a whole category of future work. Per frame the
add-on intercepts roughly **425 draws, 2 900 buffer maps and 2 900 unmaps** — about 6 250 event
callbacks — snapshots colour and depth, dispatches a compute decode, runs an RCAS pass and copies
the result into the game's target. All of it together is inside the noise of a vanilla frame.
Catalogue **B12** (framework per-draw handlers costing 15-20%) describes a real failure mode that
this build does not have; the lean handler design avoided it. **There is nothing to optimise on our
side, and the ~1 940 negative-cache misses per frame in the Map path are not worth touching.**

#### The tax itself

`ngx eval` is wall-clock CPU time inside `NGX_D3D11_EVALUATE_DLSS_EXT` and nothing else:

| scene | draws/frame | mean | frame time | share |
|---|---|---|---|---|
| light | 67-79 | **1.08 ms** | 6.2 ms | 17% |
| heavy | 420-433 | **6.4 ms** | 14.6 ms | 43% |

**The cost scales with scene weight.** That is the whole diagnosis: a fixed cost of submitting work
would not do that, and a call that gets more expensive as the GPU gets busier is waiting for the
GPU. This is catalogue **B11** — NGX's D3D11 layer rendezvouses with the GPU inside the call, which
collapses CPU/GPU pipelining, so the frame costs `CPU + GPU` instead of `max(CPU, GPU)`.

The reference project measured **1.2 ms light → 6 ms heavy** on this same game through a completely
different host. We measure 1.1 → 6.4 through ours. Two independent integrations, one number.

#### Why it stays

The recorded fix is the NGX **Vulkan** backend on DXVK, where the evaluate becomes pure command
recording: 5.8 ms → ~0.25 ms flat. **Constraint 2 forbids exactly that** — native D3D11 only, no
DXVK, no Vulkan interop. NGX's D3D12 backend is also record-only and would avoid it; the game is
D3D11. There is no third route, so this is a **documented limitation, not a work item.** The
native-D3D11 Luma build paid the identical tax; only the DXVK build escaped it.

Two levers remain that change the size of the number without changing its nature, and both are
already user-reachable: a cheaper **preset** (a shorter wait if the wait includes the network's own
GPU time — and F is already known to have no edge smear, with RCAS now available to answer its
softness), and a **higher render resolution**, where the same fixed tax is a smaller share of a
longer frame.

> ⚠ **This reframes Phase 4.** Upscaling buys GPU time. This game is CPU-bound where it matters, and
> the DLSS tax is CPU-side and roughly constant. So true upscaling will deliver far less here than
> the usual "half the pixels, double the frames" intuition — in a CPU-bound scene, close to nothing.
> Phase 4 is still worth building for image quality at reduced resolution, which is its real
> product. It should not be sold, to the user or on the Nexus page, as a performance feature.

#### The instrument, and why it was built this way

The ladder is four rungs — vanilla, mod-with-DLSS-off, mod-with-the-NGX-call-skipped, normal — and
each is a **live overlay control** rather than a build flag. That is not convenience. The game's
between-run variance in a busy street is larger than most effects worth measuring, so rungs are only
comparable when walked in one spot, in one run, with the same scene on screen. The skip rung
substitutes a `CopyResource` for the NGX call and **refuses outright if the formats mismatch**,
because a rung that silently falls back to measuring the rung below it is worse than no measurement
at all.

---

## Scene-cut history discard, and the motion-vector reprojection guard (2026-09-03)

Two changes landed together, both found on the **AC Origins FSR-FG sibling** and both present in
this project as well. Recorded here so a future session finds the code referenced rather than
stumbling on it. Full write-ups: `dlss-modding` **B34** and methodology **§25**.

### 1. `InReset` was never set — DLSS carried history across every scene cut

`dlss::EvaluateParams::reset` had been declared since this project was written, documented
*"history discard (resolution change, cut)"*, and wired through to NGX's `InReset` — **and nothing
ever assigned it.** Four sibling projects had the same bug simultaneously. The symptom is a
one-frame ghost after a loading screen or an area change, which reads as the upscaler being flaky.

**What was added**

| where | what |
|---|---|
| `interception.cpp` | `detect_scene_cut()` beside `resolve_jitter`, reading the TAA cbuffer shadow that is already kept for the jitter |
| `interception.cpp` | `resolve_jitter` gained an `out_scene_cut` parameter; the flag is threaded to `capture_taa_draw` |
| `capture.cpp/.h` | `Pending::scene_cut`, and `params.reset` is finally assigned at the evaluate |
| `config.cpp/.h` | `[Debug] DlssResetOnCut`, default 1 |
| the periodic report | `SCENE CUTS n \| cb churn: fN=...` |

**Why the detector reads the cbuffer shadow.** It is free and it lands on the **right frame** — no
readback, no latency, no new GPU work. A cut detector even one frame late has missed the only frame
it was for.

**Why it rides the `Pending` entry** rather than a global: the evaluate runs frames after the
capture, so the discard has to land on the evaluate for *that* frame.

⚠ **This is a per-evaluate flag on an existing feature. It creates and destroys nothing** — a
distinction that matters wherever the enable/disable path (which *is* feature create/destroy) is the
unstable one.

🔴 **Compare the RAW cbuffer constants, never a value derived from them.** On the sibling project the
far-depth threshold `(f28-f29)/(f30-f31)` read *identically* on both sides of a loading screen while
`f29` and `f31` both moved — the ratio landed back on the same number. Comparing the derived value
would have made that transition invisible. (methodology §25.2)

**The `cb churn` line is not decoration.** It tallies every cbuffer float that changed materially,
so one session names the right floats **on the next game**, where the indices will be different.
Measured on the sibling: two floats of thirty-two were the clean signal, two changed every single
frame, four were motion-correlated, two never moved.

### 2. The motion-vector reprojection divide was unguarded

The camera-reprojection path divided by a clip-space `w` with no guard. Measured on the sibling at
up to **122,139,932 px** of motion along a line where the vector flips sign — a pole — during a fast
camera pan. **DLSS consumes that buffer**, so it went straight into the network.

Two guards were added to the compute shader:

- **the `w` test**, using the predicate with physical meaning rather than an epsilon;
- **a magnitude backstop** — beyond 1.0 UV it is not a motion vector whatever produced it, and a
  history sample a full screen away is unusable to DLSS regardless.

🔴 **Do not "improve" the `w` test into an absolute epsilon.** That was tried on the sibling
(`abs(prev_w) < 1e-5`) and rejected **exactly 0.0000% of every window across three sessions** while
the defect was still producing 1.2e8-px vectors: `w` carries world units, and a scale-free constant
cannot bound a quantity that has a scale. (methodology §25.1)

On the sibling the backstop is the guard that actually fires, and it fires **at scene cuts** — where
the previous camera has no relationship to this one and no per-pixel test can know that.

**On this game the detector is LIVE.** It keys on `f[28..31]` = `taa_consts[7]` =
`MaxViewDepthParams`, confirmed from this project's own shader disassembly (the decode shader's
header records the offset), not inherited from a sibling. Measured on the Origins FSR-FG project
across four sessions: exactly 2 detections per transition, 0 otherwise, zero false positives.

---

## The blocky transparents are a HALF-RESOLUTION GAME BUFFER (2026-09-03) — B10 was the wrong entry

Measured from the vanilla RenderDoc capture (`Origins capture.rdc`, frame 3217, `PixelDensity=0.5`,
render at half the display size). **This corrects a diagnosis that had been filed under B10 (ghosting from missing
motion vectors) for several sessions. The symptom is spatial, not temporal, and B10 does not apply.**

> 🔴 **SUPERSEDED 2026-09-03 — READ THIS BEFORE THE SECTION BELOW.**
>
> A D3D11 capture of the vanilla game (`capture_particle0.rdc`, night scene with fire, same
> `PixelDensity=0.5`) overturned the conclusion recorded here. **The section below is kept because
> its measurements are correct; its inference is not.**
>
> **`860x360` is not half resolution.** The target carries **4x MSAA**, and the resolve — the game
> calls it `MSAATransparentConvertFromMSAA` — is a **de-interleave, not an upscale**: output pixel
> `(x,y)` takes sample `(y&1)*2+(x&1)` of texel `(x>>1,y>>1)`, one sample per pixel.
> `(w/2) x (h/2) x 4 samples = w x h` **exactly**, for a render size of w x h. No information is lost, and "we upscale 2x
> on top of the game's 2x" never happened.
>
> Shading is full-rate too, for most draws: the particle pixel shaders declare
> `dcl_input_ps linear sample`, the **`sample` modifier forces sample-frequency execution** — 1.24M
> invocations, i.e. full render resolution.
>
> **The real defect is per-draw shading rate.** Draws that *omit* `sample` shade once per texel, and
> the de-interleave scatters that one colour across a 2x2 block. Measured on the de-interleaved
> output, gated above ~12% intensity: **intra-block neighbours are byte-identical 14.6% (h) / 14.9%
> (v) of the time, against an inter-block control of 0.23% / 0.22%** — a ~60x separation that no
> quantisation artefact can produce. Roughly one lit pixel in seven is inside a real 2x2 block.
>
> **`Particle` is not the lever and does not need testing.** The resolve declares **no constant
> buffer at all** (`constant_blocks: []`; resources are `t86` and `u0`), and the halving is a
> hardcoded `ushr r1.xy, vThreadID.xyxx, l(1,1,0,0)`. There is no scale factor for any setting to
> reach. ACO also exposes no in-game particle control.
>
> **What this opens instead:** the resolve is seven instructions with one SRV, one UAV and no
> constants — a much smaller interception target than the TAA pass this mod already replaces. A
> resolve that detected the equal-sample case and interpolated from neighbouring texels, rather than
> replicating, would smooth exactly the blocky population and leave sample-frequency content alone.
> Untried.
>
> Full write-up and the reusable rule: `dlss-modding` skill, **B35** (rewritten, same number).

### The chain, all four steps evidenced

| step | evidence in the capture |
|---|---|
| particles + volumetrics render at **half render resolution** | `2D Color Attachment 39933` — **860x360**, `R16G16B16A16_FLOAT`, **4x MSAA**, ~40 indirect draws (events 100825-101037) |
| it is unmistakably that pass | its pixel shader reads four `64x64x330` froxel volumes, a `108x45x252` volume, cube-array probes and a 4096² shadow map |
| two more half-res buffers feed the composite | `361504` (half-render-size FP16) and `361473` (half-render-size `R16_FLOAT`), read at event 100622 |
| a compute pass resolves and upscales **2x** into the scene | event 101042, `vkCmdDispatch(w/8, h/8, 1)` = the render size, reading the half-size MSAA source into `39902` |

Then **we** upscale the render size 2x to the display.

> **Net magnification of every particle and volumetric at a 0.5 modifier: half the render size → the display, 4x
> linear and 16x area.** At 100% it is 2x. That ratio *is* the symptom, and it is exactly why it
> looks acceptable at native and awful below it.

### Why no DLSS input can fix it

By the time we capture the colour, the transparents are already composited and already blurry.
**There is no sub-pixel information left to reconstruct.** A reactive mask, a particle mask or a
different preset cannot reach it — those are all temporal levers on a spatial problem. Do not spend
runs on NGX inputs for this.

### ⭐ The cheapest thing to try, and it has never been tried

`Documents\Assassin's Creed Origins\ACO.ini` on the test machine reads:

```
PixelDensity=0.50000
Particle=0          <-- the lowest tier
Fog=2   Cloud=1   Lighting=0
```

**`Particle=0`.** If a higher particle tier raises that buffer's resolution, the entire problem is a
menu option and costs nothing. It has not been tested because the symptom was already (wrongly)
filed as unfixable.

⚠ **Do not trust the menu label — re-capture and check whether `39933` is still 860x360.** That is
the falsifier. And note the capture tool *works* for this question even though it disables DLSS,
because the question is about what the **game** renders, not about what the mod does.

If the setting does nothing, the remaining levers are: raise the render scale (works, at the usual
cost, and now you can say *why*), or force the buffer larger from the mod — which means intercepting
its creation **and** the viewport **and** the resolve's thread mapping, against an MSAA resolve that
is texel-indexed rather than UV-sampled. Price that as a project, not a fix.

Full write-up, generalised: `dlss-modding` **B35**.

## 12. Failure handling, the sampler table, and release identity (P4-028, 2026-09-28)

Decisions from the 2026-09-28 review; the finding-by-finding record is `docs/REVIEW-2026-09-28.md`.

**An NGX failure is a latched state, not a flag on the evaluate.** `dlss::faulted()` gates the
same three places `config::enabled` does — the capture (so the game's TAA draw is not skipped),
the composite redirect, and the flush — because Enabled=0 is the one "DLSS is not running" path
P4-012 verified in game. The latch is keyed on render size, display size, HDR and preset; the
capture lifts it via `dlss::blocked()` when that key changes, and re-ticking Enabled lifts it too.
Never clear a failure latch in `release_feature()`: `ensure_feature()` releases immediately before
it reads the latch, which is how the old `create_failed` never held. `[Debug] FaultInject=1|2`
exists to exercise this path in a real session.

**The sampler table holds the game's samplers only.** D3D11 interns identical sampler descs, so a
biased clone of one game sampler can be the very object of another; a clone must never become a
key. A clone replaced by a bias change is parked for three presents before its release, because
another recording thread may hold it between lookup and bind. Only D3D11 samplers are recorded,
and the bind path checks the API before casting to `ID3D11DeviceContext`. This copy of
`samplers.cpp` is now ahead of the four sibling copies.

**What an idle add-on costs.** At the shipping LogLevel=0 nothing per-event touches shared memory:
the crash breadcrumb is `thread_local`, the event-volume counters run only at LogLevel=2 (on
separate cache lines), and nothing queries a resource only to feed a log line that is not open.

**A build is identified by its hash.** `tools/stage-release.ps1` is the only way into
`dist/release` and the game folder: it builds, checks the marker is in the binary, stages from an
allowlist, writes `MANIFEST.txt` (SHA-256 per file, commit, dirty flag), keeps the PDB with a copy
of its binary in `dist/symbols/<marker>-<hash>/`, and refuses to deploy while the game runs or when
the folder's `dxgi.dll` is not this mod's ReShade build — the sign that another stack owns it.

## 13. The vignette is baked into DLSS's input — moved after DLSS (P4-030, 2026-11-13)

**Found and fixed in `AC Origins DLSS (DXVK)` (its DECISIONS §59-§61), ported here at Thrayant's request.** Thrayant on
the DXVK build: *"Smearing is completely gone now so it was the vignette effect."*

- **Symptom:** preset K (and J) smear and draw nested "rectangles" on sand and ground while the camera turns; F and
  L do not.
- **Cause:** the pass that writes the TAA input, `HdrLightingPass` (pixel shader hash 01c444cf-08238788-0defb05d-
  84decc38 in the disassembly header; RenderDoc `Luma AC Origins DLSS & FSR/captures/capture1.rdc`, event 122714),
  applies a vignette to the scene BEFORE its LUT:
  `V = pow(max(1 - dot(uv-0.5, uv-0.5), 0), cameraParams.x)` (cb5 `HdrLightingPass_cbuffer`, `cameraParams` at
  byte 16, `.x` = 2.0), then `log2(c*V)*0.058824+0.527878` → `*0.96875+0.015625` → `acesLUT` (t89, 32³) + dither.
  The darkening is screen-fixed, so content changes brightness as it crosses the screen and no motion vector says
  so; K trusts its history and lags it. Edge-only fixes (a preset F beside K where content is young) helped the
  sky and not the sand; the DXVK project removed theirs once this landed.
- **Fix:** `src/vignette.*` + `src/shaders/vignette_*.hlsl`. init_pipeline marks the pass by its reflection names
  (`HdrLightingPass_acesLUT`, `HdrLightingPass_cbuffer`, `cameraParams`) as Kind `hdr_lighting`. At its draw, with
  DLSS enabled, available and not faulted, and the pass writing an 8/10-bit UNORM target: cb5 is copied twice on the
  game's context (its D3D11.1 window honoured), bytes 16-19 of one copy zeroed, the LUT snapshotted, the draw issued
  by us with the patched copy and the game's binding restored (the original is skipped). In `apply_post`, before
  RCAS: `CSInverse` builds a 1024-entry per-channel inverse of the LUT's grey axis, `CSApply` adds
  `LUT(x + e*log2(1-r²)*0.058824*0.96875) - LUT(x)` with `e` from the unmodified copy, while the pass was patched
  within the last 3 evaluates. The SRV over DLSS's output is created there (the DXVK sibling's S6-062 borrowed
  RCAS's and so never ran at Sharpness 0).
- **Verified offline:** an offline harness (`vigtest_aconative`, not in this repo) runs THIS repo's compiled shaders
  against an oracle of the game's exact maths: PQ LUT (RenoDX) edges 0.41/255 mean (max 2) vs 17.5 without the
  vignette; SDR LUT 0.73 vs 38.1; identical to the DXVK build's.
- **Not covered until P4-032:** the game's own HDR output, an FP16 target. It holds PQ code values, not linear light
  (§15), and P4-032 accepts it while the HDR composite runs; the RT-format gate still refuses anything else.
- **First run in game with P4-032 (2026-11-20).**

## 14. Smoke, fire and dust made reconstructable by DLSS (P4-031, 2026-11-13)

Ported at Thrayant's word from `AC Origins DLSS (DXVK)` S6-066..S6-070 (its DECISIONS §64-§68), where Thrayant's runs settled
it: "The fire and smoke effects look much better now, practically native", and the jitter health check matched
100% of frames after S6-068. Same game, same shaders, same ReShade 6.8.0 (`18deaa52`) events, so the code is that
project's `src/transparency.*` and `src/dxbc_patch.h` with the namespace and the master switch (`config::enabled`)
mapped. Always on - no ini key, no overlay control (Thrayant asked for them to be the defaults and leave the overlay).

ACO draws its transparents into a half-resolution 4x MSAA target (`MSAATransparentConvertToMSAA`) and de-interleaves
it into the scene before the TAA, i.e. into DLSS's input (the "half-resolution game buffer" section above). Two
faults in that pass kept DLSS from reconstructing it:

1. **Per-texel shading (skill B35):** some particle materials use a per-texel permutation: one colour per MSAA pixel
   = 2x2 render pixels, one mip softer. At pipeline creation each such pixel shader (it reads `Splash_cbuffer` and
   `PassParams_cbuffer`) is rewritten to the game's own per-sample form - interpolation modes to sample rate, and
   `sample` -> `sample_b` by `PassParams.gradientAdjustMipBias` (cb1[55].x, -1 in this pass), exactly what the
   game's per-sample permutations of the same materials do - the DXBC checksum recomputed, and bound in its place
   (`replacement_for`, after the game's PSSetShader). ~262 materials in the DXVK project's run.
2. **No jitter (skill B43):** the pass's PassParams carries the camera without the TAA jitter every other pass has.
   PassParams maps (2048 B) get a cached shadow read at Unmap - the game's buffers are never modified. A list
   notes the jitter it wrote; the particle pass gets our own constant buffer at slot 1 (all six stages) at its
   first draw; at `execute_secondary_command_list` on the immediate context - which ReShade raises BEFORE the real
   ExecuteCommandList - that buffer is filled with the pass's contents plus the jitter of the same frame's opaque
   lists (seven matrices; bit-exact against the game's own jittered PassParams, `tools/transparency-test`). Only
   while DLSS runs (`config::enabled` and `dlss::available()`): the game's own TAA wants the pass unjittered.

- **Offline:** `tools/transparency-test` (this repo's copy, run on the DXVK project's captured buffers,
  which are not published): PASS - game buffers untouched, contents captured, all seven matrices equal the
  opaque pass's (worst 6.7e-10), nothing else changed, poison arms (DLSS off, DLSS unavailable) capture nothing.
- **Cost:** per-sample shading only where particles cover the screen; Thrayant saw no fps change on the DXVK stack.
- **Instruments:** `LogLevel=2`'s periodic report gains a `transparency |` line (per-sample shaders, binds swapped,
  PassParams redirected / jittered / without a camera); the first per-sample permutation and any refusal log once.

## 15. The HDR scene is PQ, not linear: DLSS gets it decoded, RCAS and the vignette follow (P4-032, 2026-11-17)

Thrayant, 2026-11-17: port the DLSS SR fixes made since P4-031 to this mod where they apply. Ported from
`AC Origins DLSS (DXVK)` S6-071 (its DECISIONS §69: preset K's ghost trails on camera pans), with one premise
corrected for this stack.

- **The premise this mod had wrong since run 19.** §5a's table said the HDR TAA input is "FP16 linear", and the
  code set `IsHDR` from the format. The format is right (run 19: colour format `10` = R16G16B16A16_FLOAT), the encoding is not: the
  HDR UI composite `0x5410D34A` - the pass that reads the TAA output - decodes its scene from **PQ / BT.2020**
  (its disassembly, transcribed in the DXVK project's `src/shaders/hudless_composite_hdr.hlsl`; the Luma commit log
  records the same reading). Run 19's HDR looked right, so the scene the composite decodes really is PQ: the
  vanilla game writes PQ code values into an FP16 target. DLSS was handed those code values as linear light.
  (The DXVK stack sees the same encoding in an RGBA8 target - the game's AMD path with RenoDX - and fed it as LDR.)
- **Measured offline** (an offline NGX harness, orbit scene, 50% render scale, DLSS 310.9.1, 4 deg/frame;
  new mode `--pq 4` = PQ code values in FP16 with IsHDR and exposure 1.0, i.e. this mod until P4-032). GHOST line,
  thousandths of full scale, background pixels 0-8 px from the character's trailing silhouette:

  | input as DLSS sees it | K trail | L trail | L whole frame |
  |---|---|---|---|
  | this mod in HDR until P4-032 (`--pq 4`) | **41.1** | 19.6 | **7.92** |
  | the DXVK stack before S6-071 (8-bit PQ as LDR, `--pq 1`) | 41.3 | 10.8 | 4.27 |
  | decoded to linear, IsHDR + AutoExposure (`--pq 3 --autoexp 1`, P4-032) | **28.3** | 8.3 | **4.25** |
  | SDR (gamma 8-bit as LDR, `--pq 0`), for scale | 34.0 | 7.7 | 3.10 |

  The crop (`runs-sdrq/z_native_hdr.png`) shows the character's light cloth bands smeared into the revealed sand
  with `--pq 4`, nothing after the decode. In SDR the 0-8 px number is a one-pixel edge line, not a trail
  (`runs-sdrq/z_sdr_vs_hdr.png`); the trail is HDR-only. L's AutoExposure (L always uses it) misreads PQ values as
  light: whole-frame error x1.9.
- **P4-032, behind `[Debug] PqLinear` (default 1; 0 = exactly P4-031):**
  - `status::scene_pq` = the last composite drawn was the HDR one (`interception.cpp`, at every composite draw).
  - `dlss.cpp`: in PQ mode `ensure_feature` adds IsHDR + AutoExposure (the flag change recreates the feature at an
    SDR/HDR switch) and an FP16 `pq_out`; `evaluate` decodes the colour snapshot into a 4-slot FP16 ring (nits/80,
    `src/shaders/pq_linear.hlsli` CSDecode) before NGX, NGX writes `pq_out`, CSEncode writes PQ back into `output`,
    which the vignette, RCAS and the delivery copy read exactly as before. Works from an FP16 or an 8-bit scene.
    Any PQ pass that cannot be built sets `pq_failed`: the next frame recreates the feature in the P4-031 mode,
    never vanilla-for-ever. Overlay status: "HDR (PQ->linear)".
  - RCAS: on a PQ output it runs its [0,1] path (paper white 0). The 2.5 scRGB round trip (P4-006) assumed linear
    light; on PQ values it was the wrong curve.
  - Vignette (§13): the FP16 lighting-pass target is accepted while `scene_pq` holds, so in HDR the vignette also
    moves after DLSS. §13's "not covered" case was this one, and its encoding is now known.
  - Not ported: the DXVK project's 10-bit output (S6-072) - this mod's HDR output is already FP16; its FG motion
    assist (S6-073) - no frame generation here.
- **Offline checks of this repo's bytecode:**
  - `tools/pq-linear-test` (output `bin\pq-linear-test`): 8-bit round trip 0 of 262,144
    channels differ; ST 2084 reference worst 7.6e-4 relative; 8-bit poison 194,304 differ; **FP16 round trip** (a
    65,536-step PQ ramp in FP16 -> CSDecode -> CSEncode into FP16) worst 4.9e-4 = one FP16 step at 1.0, half a
    10-bit code; FP16 poison 196,077 of 196,608 off - PASS.
  - `vigtest_aconative fp16` (the offline harness) (new arm: PQ LUT into R16G16B16A16_FLOAT targets,
    this repo's unchanged vignette shaders): edges 0.30/255 mean re-applied vs 17.50 without; poison and no-vignette
    arms as before. SDR 0.73 and PQ-RGBA8 0.41 unchanged.
- **Not verified, and what would show it:** that the HDR lighting pass uses the same shaper constants as the SDR
  one (the vignette arm assumes `log2(c)*0.058824+0.527878`; the DXVK stack's HDR run on its PQ LUT confirmed it
  there); the first LogLevel=2 HDR session's `vignette: the lighting pass writes FP16 ...` and `dlss: the scene is
  PQ ...` lines, and the edges' brightness against DLSS off.
