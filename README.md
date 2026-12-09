# ACOrigins-DLSS

**NVIDIA DLSS Super Resolution for Assassin's Creed Origins**, as a ReShade add-on for native
Direct3D 11. It replaces the game's TAA resolve with DLSS — DLAA at full resolution, or true
upscaling when the game's Resolution Modifier is below 100% — and adds RCAS sharpening, an
automatic texture LOD bias and NVIDIA Reflex.

It depends on no other framework. A single `.addon64` that loads into any ReShade 6.8.0+ install
and coexists with other add-ons, RenoDX included.

## Download

**→ [Get the complete build on Nexus Mods](https://www.nexusmods.com/assassinscreedorigins/mods/339)**,
or the same archive from this repository's [Releases](https://github.com/Thrayant/ACOrigins-DLSS/releases).

That archive has everything you need and an install guide (`README.txt`). **This repository is the
source code** — you only need it if you want to read, modify or build the add-on yourself.

Requires an NVIDIA RTX graphics card.

## Written by AI

**Every line of code here was written by AI** — Claude, by Anthropic, over a series of sessions.

I set the priorities, ran every in-game test and decided what was good enough. The AI made the
technical decisions and wrote all of the C++ and HLSL. It is stated up front because it is material
if you are going to read, fork or trust this code.

It was not written blind. The AI could not run the game, so nothing was accepted on the strength of
"it compiles" — every behavioural claim behind this code came from a log line, a shader
disassembly, an offline harness, or a measured run in game.

---

## How it works

DLSS replaces a game's temporal anti-aliasing pass, so it needs everything that pass consumes. The
whole design follows from two measured facts about this engine:

1. **The TAA draw is recorded on a deferred context**, not the immediate one.
2. **Its command list and the pass that consumes its output are separate `ExecuteCommandList`
   calls**, TAA first.

NGX's D3D11 evaluate cannot be recorded into a deferred command list. So the evaluate is *displaced
in time* from the capture, and every input has to be a private snapshot — reading the game's own
render targets later gets whatever the next frame put there.

```
  TAA draw (deferred context)                     immediate context
  ───────────────────────────                     ─────────────────
  identify by shader hash                          ...
  snapshot depth  ─────────────┐
  decode motion vectors  ──────┤ recorded into
  passthrough colour  ─────────┤ the same list
  skip the game's own draw ────┘
                                                  ExecuteCommandList
                                                    → NGX evaluate
                                                    → RCAS sharpen
                                                    → deliver
  composite draw (deferred)
  rebind its scene input ──────────────────────►  reads our result
```

Details worth knowing if you are adapting this to another game:

- **Jitter never comes from a GPU readback.** The engine's TAA constant buffer is shadowed at
  `Map`/`Unmap` time through an open-addressed watch table, so there is no `Map(READ)` and no
  pipeline stall anywhere in the frame.
- **Motion vectors are decoded at the draw**, on the game's own deferred context, because that is
  the only place the constant buffers the far-depth branch needs are still bound.
- **The game's packed motion vectors are invalid for sky and far pixels.** Its own TAA reprojects
  those through the camera matrices instead; so does `mv_decode.hlsl`. Skipping that branch smears
  the sky.
- **Anything screen-fixed in DLSS's input smears.** The game bakes its vignette into the lighting
  pass, before TAA. The mod patches that pass to leave the vignette out, and re-applies it exactly
  after DLSS (`vignette.cpp`).
- **Particles are shaded once per 2x2 block** in a half-resolution MSAA buffer. The mod swaps in
  per-sample variants of those pixel shaders and gives the pass the TAA jitter, so DLSS sees real
  sub-pixel detail (`transparency.cpp`, `dxbc_patch.h`).
- **In HDR the scene is PQ code values in an FP16 target**, not linear light. DLSS gets it decoded
  (`pq_decode.hlsl`) and the result is re-encoded (`pq_encode.hlsl`).
- **Every gate is a positive identification.** When a shader hash stops matching — a game patch,
  say — the mod quietly does nothing and the game renders its own frame. If NGX fails, the game's
  own TAA takes over and the panel says why. It never fails toward broken.

The full design record, with the recon of the game (hashes, slots, constant-buffer layout, motion
vector encoding), is [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md). It refers in places to
internal run notes that are not published.

## What 1.1.0 fixed

- **Edge smear while panning** on presets K and J, most visible on sand: the vignette in DLSS's
  input, moved after DLSS.
- **Blocky, soft fire, smoke and dust** below 100%: per-sample particle shading plus jitter.
- **HDR ghost trails** behind characters on pans with preset K: DLSS was given PQ code values as
  if they were linear light.
- **Failure handling:** an NGX failure falls back to the game's own TAA instead of freezing the
  image; a status line in the panel says what DLSS is doing. The sampler (LOD bias) table and the
  crash reporter were hardened, and the panel warns when NVIDIA's DLSS on-screen indicator is on.

The changelog for players is in the GitHub release.

## A guide for building DLSS mods with an AI agent

[`llm-guide/`](llm-guide/) holds the knowledge behind this mod as a skill for an AI coding agent
(Claude Code or any other): the input contract DLSS needs, the phases of an integration, a triage
table, and 55 bugs root-caused on four games — for anyone who wants to put DLSS into another game.
See [`llm-guide/README.md`](llm-guide/README.md).

## Requirements

| | |
|---|---|
| Visual Studio 2026 | v145 toolset, C++20 |
| Windows SDK | 10.0 (for `fxc`, which compiles the compute shaders) |
| [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) | **not included** — headers and `nvsdk_ngx_s.lib` |
| ReShade 6.8.0+ | at runtime. The add-on SDK headers are vendored in `external/` |

## Building

```powershell
msbuild build\ACOrigins-DLSS.vcxproj /p:Configuration=Release /p:Platform=x64
```

Output: `bin\Release\ACOrigins-DLSS.addon64`.

The build looks for the DLSS SDK at `/p:DlssSdkDir=...`, then the `DLSS_SDK_DIR` environment
variable, then `external\dlss-sdk`:

```powershell
msbuild build\ACOrigins-DLSS.vcxproj /p:Configuration=Release /p:Platform=x64 /p:DlssSdkDir=C:\path\to\dlss-sdk
```

The HLSL compute shaders are compiled by `fxc` as part of the build and their bytecode headers
regenerated — editing a `.hlsl` and rebuilding does what you expect.

To install, drop the `.addon64` and `ACOrigins-DLSS.ini` next to `ACOrigins.exe` alongside any
ReShade 6.8.0+ `dxgi.dll`, plus NVIDIA's `nvngx_dlss.dll`. Press **Home** in game for the panel.

The release ships its own ReShade build as `dxgi.dll`: stock ReShade 6.8.0 with its UI reduced to
this mod's panel and add-on support untouched. `reshade-fork/build.ps1` clones the pinned upstream
tag, applies `reshade-fork/patches/` and builds it; `reshade-fork/README.md` says what the patch
changes and what it must never change.

## Layout

```
src/
  addon.cpp           ReShade entry point, device/swapchain lifecycle
  interception.cpp    shader-hash matching, the draw handler, the jitter shadow
  capture.cpp         snapshot ring, the pending queue, delivery, the upscale redirect
  dlss.cpp            NGX init, feature lifecycle, failure latch, evaluate, RCAS and PQ dispatch
  samplers.cpp        texture mip LOD bias (NVIDIA's formula) via sampler substitution
  vignette.cpp        the vignette taken out of DLSS's input and re-applied after it
  transparency.cpp    per-sample particle shading and the particle pass's jitter
  dxbc_patch.h        rewrites a pixel shader's DXBC to run per sample
  reflex.cpp          NVIDIA Reflex, resolved from the driver's nvapi64.dll
  overlay.cpp         the in-game panel
  config.cpp          ini, presets
  crashguard.cpp      unhandled-exception handler: faulting module, registers, stack walk
  log.cpp             off by default; LogLevel=1 or 2 in the ini turns it on
  shaders/
    mv_decode.hlsl    unpack the game's motion vectors; camera-reproject at far depth
    rcas.hlsl         AMD's RCAS, with an HDR encode/decode round-trip
    pq_decode.hlsl    HDR: PQ code values to linear light for DLSS
    pq_encode.hlsl    and back
    vignette_*.hlsl   the vignette's inverse and its re-application
build/                the vcxproj
external/             ReShade add-on SDK and Dear ImGui headers, with their licences
reshade-fork/         the minimal-UI ReShade build: build script and patch
dist/                 the texts that ship in the archive (README.txt, the inis, licences)
docs/ARCHITECTURE.md  the design record and the game's recon
tools/pq-linear-test  offline check of the PQ shaders' round trip (D3D11, no game needed)
llm-guide/            the DLSS modding guide for AI agents
```

## Known limitations

Stated plainly, because they are structural rather than bugs:

- **DLSS costs GPU time.** At 100% Resolution Modifier that comes on top of rendering at full
  resolution. NVIDIA's on-screen DLSS indicator makes it far worse on D3D11: with it on, every
  evaluate waits for the GPU (4.9-5.7 ms of CPU per frame in a city, against 0.09 ms with it off,
  measured in this game on a Luma Framework build of the same integration). The panel warns when it is on.
- **The game is CPU-bound where it matters.** Lowering the Resolution Modifier helps much less in
  cities than in the open world, because a smaller picture does not reduce CPU work.
- **Transparents carry no motion vectors.** The game provides none for fire, smoke and dust, so
  they can still trail slightly in fast motion.
- **The game does not resolve every frame it presents.** On roughly a fifth of real-time cutscene
  frames it issues no temporal pass at all and re-presents the picture it has. That is the engine's
  own pacing, not something the mod causes or can change; since 1.0.3 the mod delivers through a
  texture it owns, so a repeated frame simply repeats.

## How far the 1.0.3 crash fix is proven

1.0.3 fixed a startup crash that **never reproduced on the machine this was developed on**, so it
is worth being exact about what is established and what is not.

*Established.* Four crash reports, all on the Steam build, all `ACCESS_VIOLATION` at a different
address — `0xB8`, `0x30`, `0xFFFFFFFFFFFFFFFF` and `EXECUTE at 0x0`. Four different addresses rule
out a null check gone missing and point at one thing: a virtual call through an object that has
already been freed. The fourth reporter sent a full log, and it lands the crash **one millisecond
after the only event that arms the only code path that touched the offending pointer** — a shared
`device *`, assigned by whichever device last created a sampler and never cleared when that device
died. Their machine creates and destroys **89 D3D11/D3D12 devices in 19 seconds** (Steam's overlay
and NVIDIA's, probing); the development machine creates a few dozen and none of them touch a
sampler. That is the difference between the two machines, and it is the difference the defect
needs.

*The fix is structural* — samplers record which device made them and clones are built on the
device doing the binding — so the mechanism is gone rather than papered over. 1.1.0 closes three
more holes in the same table (`docs/ARCHITECTURE.md` §12). The instrument that would show a
remaining problem ships in the build: `devices=N` on the `events/frame` line at `LogLevel=2`.

## Authors

- **Thrayant** — direction, every in-game test, and the decisions about what was good enough.
- **Claude** (Anthropic) — the code, the investigations and the documentation, across many sessions
  (see *Written by AI* above).

## Licence

[MIT](LICENSE), covering this repository's own work: everything under `src/`, `build/`, `tools/`,
`docs/`, `llm-guide/`, and the build script and patch in `reshade-fork/`.

Third-party components and their terms are in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
The short version: the ReShade add-on SDK and Dear ImGui headers are vendored under `external/`
with their own licences; ReShade itself, which the patch applies to, is BSD-3-Clause; the **NVIDIA
DLSS SDK is required to build and is not included here**; and `rcas.hlsl` implements AMD's RCAS
algorithm, which is theirs.
