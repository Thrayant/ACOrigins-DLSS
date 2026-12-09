DLSS for Assassin's Creed Origins, **1.1.0**. The same archive as on
[Nexus Mods](https://www.nexusmods.com/assassinscreedorigins/mods/339).

**Install:** extract everything next to `ACOrigins.exe`, start the game, press **Home**. Requires an
NVIDIA RTX graphics card. Updating from 1.0.x: copy the whole archive over your install. The new
`ACOrigins-DLSS.ini` resets the panel's settings to the defaults, so set them again with Home.

## Image quality

- **Fixed: the smear and faint "rectangles" at the screen edges while you pan**, most visible on
  sand with presets K and J. It was never the DLSS model: the game darkens the corners of the
  picture (its vignette) before anti-aliasing, so DLSS was reconstructing a picture whose edges stay
  dark while everything else moves through them. The mod now takes the vignette out before DLSS and
  puts it back exactly afterwards.
- **Fixed: fire, smoke and dust were blocky and soft below 100% Resolution Modifier.** The game
  shades them once per 2x2 block of pixels; they are now shaded per pixel and with the same tiny
  per-frame offsets as the rest of the picture, so DLSS can reconstruct them like everything else.
- **Fixed, HDR only: ghost trails behind characters on camera pans with preset K.** In HDR the game
  stores its picture in an encoded form (PQ), and DLSS was given those encoded values as if they
  were plain brightness. The mod now decodes the picture for DLSS and encodes the result back;
  sharpening and the vignette fix follow it. If HDR colours or brightness ever look different from
  DLSS off, add `PqLinear=0` under `[Debug]` in `ACOrigins-DLSS.ini` to compare, and report it.

## Reliability

- If DLSS hits an error, the mod hands the picture back to the game's own anti-aliasing instead of
  freezing the image, and a status line under Enabled says what DLSS is doing (running, waiting,
  off, or stopped and why). Changing the preset or the resolution, or re-ticking Enabled, tries
  again.
- The texture LOD bias code behind the startup crash fixed in 1.0.3 was hardened further, and the
  crash log now records registers and a stack trace.
- New warning: if NVIDIA's on-screen DLSS indicator is switched on, the panel says so in amber. On
  DirectX 11 it costs a lot of frame rate and looks exactly like a slow mod.
- Scene changes no longer smear for a frame or two after a loading screen or a cut, and absurd
  motion values during very fast camera turns are rejected instead of being handed to DLSS.
- DLSS runtime updated to 310.9.1.

## Files

`ACOrigins-DLSS-1.1.0.zip` — `dxgi.dll` (ReShade 6.8.0 with its interface reduced to this mod's
panel; add-on support intact, unchanged since 1.0), `ACOrigins-DLSS.addon64`, `ACOrigins-DLSS.ini`,
`ReShade.ini`, `ReShadePreset.ini`, `nvngx_dlss.dll` (NVIDIA DLSS 310.9.1), `README.txt`,
`THIRD-PARTY-LICENCES.txt`.

SHA-256 of the archive: `02f1bbab1baf348776c925605210dba7c3a43bfaf24bf33da017e4dd3886267b`
