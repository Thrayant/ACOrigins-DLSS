# The ReShade fork

We ship our own build of ReShade as `dxgi.dll`, with its UI stripped to a single DLSS panel.
The decision, its costs and its four invariants are in `docs/ARCHITECTURE.md` §1a. **Read that
before changing anything here.**

The short version of the invariants, because they are easy to violate by accident:

1. **Add-on support stays `RESHADE_ADDON=2`.** That is the setting that loads third-party
   `.addon64` files. Turn it down and RenoDX stops loading and the fork's whole justification
   evaporates.
2. **We only ever remove UI.** No changes to hooking, add-on loading, event dispatch or the API.
   Behaviour lives in `ACOrigins-DLSS.addon64`, never here.
3. **The add-on must still work under a stock ReShade 6.8.0+.** This is the escape hatch.
4. **Patches, not a vendored source tree.** Anyone can reproduce our binary from upstream + these
   diffs.

## Upstream pin

| | |
|---|---|
| repository | `https://github.com/crosire/reshade` |
| tag | **`v6.8.0`** — the same release our add-on SDK headers in `external/reshade/` came from |
| commit | `18deaa52` ("Fix parsing of floating-point literals with an exponent") |
| licence | BSD-3-Clause, `Copyright 2014 Patrick Mours` |

The pin matters: the add-on SDK is API version 20, and a host built from a different API version
would either refuse our add-on or, worse, accept it with a mismatched event table.

## What the patch changes

`patches/0001-minimal-gui.patch` — 30 added lines, 6 changed, across two files.

| file | change |
|---|---|
| `ReShade.vcxproj` | adds `RESHADE_MINIMAL_GUI=1` to every configuration that already had `RESHADE_ADDON=2`. The `Release Signed` configs (`RESHADE_ADDON=1`) are deliberately left alone — we never ship those. |
| `source/runtime_gui.cpp` | under `RESHADE_MINIMAL_GUI`: replaces ReShade's own window list (Home / Add-ons / Settings / Statistics / Log / About) with a single skipped null entry, and forces the splash/tutorial window off. Add-on overlays are untouched and still draw. |

That is the entire fork. If this file ever has to describe more than UI removal, invariant 2 has
been broken and the change belongs in the add-on instead.

## Building

Requires Visual Studio 2026 (v145) and Python — ReShade's `glad` dependency generates its OpenGL
loader at build time. `build.ps1` creates a throwaway virtualenv for that so nothing lands in the
machine's global Python.

```powershell
.\reshade-fork\build.ps1            # clone if needed, pin, patch, build
.\reshade-fork\build.ps1 -Clean     # discard local changes and re-apply the patch first
```

Output: `external\reshade-src\bin\x64\Release\ReShade64.dll`, deployed as `dxgi.dll`.

Two traps that cost a build each, recorded so they cost nobody a third:

- **Build `ReShade.sln`, not `ReShade.vcxproj`.** `Common.props` derives `OutDir`/`IntDir` from
  `$(SolutionDir)`, which is undefined when MSBuild is pointed at the project file. The symptom is
  `stb_image.h: No such file or directory` on files that plainly exist.
- **The solution platform is named `64-bit`, not `x64`.** `/p:Platform=x64` fails with MSB4126.
