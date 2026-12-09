# Third-party notices

The MIT licence in [LICENSE](LICENSE) covers this repository's own work — everything under `src/`,
`build/`, `tools/`, `docs/` and `llm-guide/`, and the build script and patch in `reshade-fork/`. It does not cover, and cannot grant rights to, the components below.

| component | where | licence |
|---|---|---|
| **ReShade add-on SDK** | `external/reshade/` (headers only) | BSD-3-Clause, © 2014 Patrick Mours — see [`external/reshade/LICENSE.md`](external/reshade/LICENSE.md) |
| **Dear ImGui** | `external/imgui/` (headers only) | MIT, © 2014-2025 Omar Cornut — see [`external/imgui/LICENSE.txt`](external/imgui/LICENSE.txt) |
| **NVIDIA DLSS SDK (NGX)** | **not included** — required to build | NVIDIA's own terms. Obtain it from [github.com/NVIDIA/DLSS](https://github.com/NVIDIA/DLSS) and accept them |
| **NVIDIA Reflex (NvAPI)** | **not included** — resolved at runtime from the driver's `nvapi64.dll` | NVIDIA's own terms |
| **ReShade** (the shipped `dxgi.dll`) | **not included** — `reshade-fork/build.ps1` clones the pinned upstream tag and applies our patch | BSD-3-Clause, © 2014 Patrick Mours |
| **AMD FidelityFX — RCAS** | `src/shaders/rcas.hlsl` | MIT, © Advanced Micro Devices |

### On the AMD dependency specifically

`src/shaders/rcas.hlsl` is my own HLSL — AMD's reference implementation is scalar and unrolled per
channel, mine is the same arithmetic vectorised, with an epsilon guard on two denominators theirs
does not have. But the **algorithm and its constants are AMD's**, so the notice above is required
and is the honest thing regardless. It tracks the version shipped in FidelityFX SDK 2.3.0
(`ffx_fsr1.h`), not the older FSR 1 one.

### Trademarks

Assassin's Creed is a trademark of Ubisoft Entertainment. This project is an unofficial,
unaffiliated modification and is neither endorsed nor supported by Ubisoft, NVIDIA, AMD or the
ReShade project.
