# DLSS on DXVK — load chain, vulkan-1 shim, NGX Vulkan backend, presentation

Worked example: Assassin's Creed Origins on DXVK (2.5.3 until 2026-11, then a 3.1.x-based fork), dxvk-nvapi
0.9.2, NVIDIA drivers 595-616, an Ampere GPU, nvngx_dlss 310.6-310.9.1; Ghost Recon Wildlands on the same
fork. Re-verify anything version-sensitive when one of those moves.

**Why DXVK at all, now:** not for DLSS's CPU cost — with NVIDIA's on-screen indicator off, native
D3D11 NGX costs 0.06-0.10 ms (B11). DXVK is the host for DLSS frame generation on this game family
and for games that simply run better on it. If neither applies, stay native.

## Contents
§1 load chain · §2 the vulkan-1 shim and async submit · §3 NGX Vulkan backend · §4 the startup-crash
family · §5 DXVK versions · §6 FSE, VRR, HDR · §6b silencing logs · §7 healthy-log checklist ·
§8-§11 VRR routes · §12 DXVK forks with a native DXGI presenter

## §1 The load chain — the basename rule
The first module loaded under a base name wins every later relative `LoadLibrary`. Working layout:

```
dxgi.dll         ReShade (game-facing DXGI), ReShade.ini [PROXY] ProxyLibrary=dxgi_dxvk.dll
dxgi_dxvk.dll    DXVK's dxgi, renamed
d3d11.dll        DXVK
nvapi64.dll      dxvk-nvapi
dinput8.dll      tiny proxy that STATICALLY imports nvapi64.dll (wins the basename race at init)
vulkan-1.dll     our shim (extension injection, async-submit bridge)
vulkan_real.dll  copy of the system loader
nvngx_dlss.dll   DLSS
dxvk.conf        dxgi.hideNvidiaGpu = False, dxvk.allowFse, dxgi.enableHDR, ...
```

- ReShade as `dinput8.dll` hooks only System32 D3D11 and never sees DXVK; as `dxgi.dll` with a
  ProxyLibrary it forwards to DXVK's dxgi and hooks `d3d11.dll` by bare name.
- An app-local `nvapi64.dll` alone loses to the game's early system NVAPI load; NGX then cannot query
  the GPU (B15). The static-import preload fixes it.
- `.def` export forwarders silently fail in MSVC: use `#pragma comment(linker,
  "/export:vkX=vulkan_real.vkX")`; ship the full ~265-export variant so overlays see a normal loader.
- **`dxgi.dll` is ReShade's.** A DXVK release folder ships its own `dxgi.dll`; copied over ReShade's it
  silently removes ReShade and every add-on (and RenoDX) — the game still starts, on bare DXVK
  (2026-11-08). DXVK's goes in as `dxgi_dxvk.dll`; have the deploy compare every file byte-for-byte
  with its source after copying.

## §2 The vulkan-1 shim
- **Extension injection** (only if supported and absent, each logged): `VK_KHR_push_descriptor`
  (without it NGX calls a null `vkCmdPushDescriptorSetKHR` at feature creation), `VK_NVX_binary_import`
  + `VK_NVX_image_view_handle` (DXVK 3.0 stopped enabling them). If push_descriptor is unresolved at
  backend init, warn and fall back to NGX D3D11. `vulkan1_shim.log` existing is the liveness check.
- **RTSS kill switch:** DllMain sets `DISABLE_RTSS_LAYER=1` (B18).
- **Async-submit bridge (VERIFIED):** the safe protocol (`FlushRenderingCommands` → lock → submit)
  costs ~5.4 ms on the render thread because `FlushRenderingCommands` drains DXVK's CS thread
  (sub-timers: record 240 µs, **flush 5380 µs**, lock 24, submit 18). The bridge: the add-on Signals an
  `ID3D11Fence` with a marker value (`0x4C554D41'00000000`+, far above DXVK's timeline) after the
  producer copies and `Flush()`es; DXVK turns it into a timeline-semaphore signal on its real
  `vkQueueSubmit2`; the shim's hook spots the marker and injects the pre-recorded NGX command buffer
  right after that batch, on DXVK's own thread. Keep a FIFO of 8 pendings, drain all markers ≤ the
  highest seen, sync-fall-back only markers ≥ 4 evaluates old; export per-marker stats. Result:
  evaluate 5.8 → 0.22-0.88 ms.

## §3 The NGX Vulkan backend (`DLSS.cpp` `DLSSVkBackend`)
- Detect DXVK by QI'ing `IDXGIVkInteropDevice` off the D3D11 device; gate on vendor 0x10DE.
- `NVSDK_NGX_VULKAN_Init_with_ProjectID` on DXVK's own instance/physical device/device.
- **Defer NGX init to the first real use** (probe devices otherwise run ~8 Init/Shutdown cycles and
  churn CUDA state: intermittent `nvcuda64.dll` AV, B14 #3). State −1 on failure ⇒ D3D11 fallback.
- Per evaluate: `IDXGIVkInteropSurface::GetVulkanImageInfo` for each input; cached views cleared at
  feature recreation; a ring of command buffers + fences; barriers to GENERAL and back. **On DXVK ≥ 2.7
  under ReShade that call crashes unless guarded (B39)** — one helper for every call site.
- **Queue discipline:** wrap feature create/release/shutdown in `LockSubmissionQueue` (they work on
  queue 0, which DXVK pumps); **never** wrap Init (0.5 s of cubin loading under the lock deadlocked a
  loading screen).
- Teardown: branch on the backend; `NVSDK_NGX_VULKAN_Shutdown1` under the lock, only if init succeeded.
- Headers: refresh NGX headers as one set (mixed generations redefine `Resource_VK_Type`).

## §4 "It crashes when I enable DLSS" — five causes
| signature | cause | fix |
|---|---|---|
| NGX log: failed to load `vkCmdPushDescriptorSetKHR` | push_descriptor not enabled | shim injection |
| NGX log: `vkCreateCuModuleNVX ... not available` | DXVK 3.0 dropped NVX | shim injection |
| ~2/5 runs, `nvcuda64.dll+off` ~1 ms after "CreateFeature ... waited"; ~8× init lines earlier | probe-device NGX churn | deferred init |
| hang on a loading screen with DLSS on at boot | queue lock held across Init | never lock Init |
| DXVK ≥ 2.7: silent exit at the first VkImage lookup (3.0.x: "heap corruption moving between runs") | `GetVulkanImageInfo` locks via `GetDevice`, which ReShade hooks (B39) | the guard |
Intermittent crash + recent change = false conviction; demand several runs per configuration.

## §5 DXVK versions (2026-11)
- **2.5.3:** ran the full modded stack from July to November 2026; the rollback.
- **2.6.2:** vanilla clean on ACO; the modded stack crashed with the shim in (July). OPEN — B39's
  lock is not in 2.6.
- **2.7.x / 3.0.x:** the modded crashes and "moving heap corruption" of July/August fit B39 (2.7 added
  the lock). HYPOTHESIS for those versions; mechanism CONFIRMED on 3.1.1. 3.0.x also had vertex spikes
  below 100% on vanilla (new compiler + descriptor heap on NVIDIA ≥595.84). dxvk#5356 was AMD-only.
- **DXVK 3.1.x (and forks on it), 2026-11:** NGX Vulkan SR runs on it (Wildlands records its evaluate through
  a fork's ordered Vulkan-interop call; ACO launched with the B39 guard, then faulted at DLSS's first frame = B41,
  fixed as B41 says). What 3.1 changed under a mod:
  - `dxgi.numBackBuffers` is gone: the Vulkan swapchain is the surface minimum + 1 (3 on NVIDIA). A
    present-doubling path must raise `minImageCount` itself (the shim, at `vkCreateSwapchainKHR`).
  - Present extensions come in KHR/second versions (`VK_KHR_swapchain_maintenance1`, `present_id2`,
    `present_wait2`): a strip list written for 2.5.3 misses them.
  - NVX + push_descriptor are enabled only by forks that expose a Vulkan-interop option for mods - the
    shim's injection stays the backstop.
  - **The descriptor heap (`VK_EXT_descriptor_heap`) is DXVK's binding model on NVIDIA ≥ 595.84**
    (`Binding model: Descriptor heap` at DXVK log level info). NGX's CUDA kernels index the
    driver-managed heap, so a direct-Vulkan NGX caller must bind one real empty legacy descriptor set
    before every NGX call / CUDA launch it records, or DLSS reads DXVK's heap: black offline, a GPU
    fault in game (B41). DXVK does this itself only for CUDA work IT records.
  - The logger opens its file at the first message at or above the level, relative to the CURRENT
    DIRECTORY: under the ReShade fork (DXVK_LOG_LEVEL=error) a clean session writes no DXVK log at all.
- `dxvk.conf` accepts unknown keys silently and keys change between versions: grep the binary
  (`grep -aoE "dxvk\.[a-zA-Z]+" d3d11.dll | sort -u`). ("dxgi.tearFree" cost a day; it is `dxvk.tearFree`.)

## §6 Exclusive fullscreen, VRR, HDR (native Vulkan present)
```
Luma prevent_fullscreen_state=false → real FSE requests reach DXVK
+ dxvk.allowFse=True               → swapchain may go exclusive
+ DLSS actively evaluating at boot → NVIDIA auto-engages exclusive scanout (nothing app-side forces it;
                                     vkAcquireFullScreenExclusiveModeEXT is refused)
⇒ VRR works, and ONLY under exclusive scanout:
+ dxgi.enableHDR=True + SetColorSpace1(scRGB G10) from the mod (DXVK only switches on an explicit call)
⇒ HDR scanout; verify with DXVK's "Presenter:" block (R16G16B16A16_SFLOAT / EXTENDED_SRGB_LINEAR)
```
`allowFse=True` breaks alt-tab (DXVK documents it). The layered present method costs ~20% and keeps
alt-tab (§8-§10).

**`dxgi.enableHDR = True` on the Vulkan path reports the desktop as HDR10 whatever Windows says** —
DXVK cannot ask Windows there (B40). Read Windows' own state (DisplayConfig advanced-colour info,
read-only) before diagnosing any HDR picture; the native presenter (§12) reports the truth. On ACO this
was NOT the cause of the broken HDR (B40 status, 2026-11-09): Windows turns HDR on with the game.

**The ACO cause (2026-11-09, VERIFIED in game): the driver profile flag "Allow promoting DXVK to DXGI".** Set,
HDR on the Vulkan path (layered present method) looks right again. The profile then holds `0x20324987 =
0x00080004` (UserSpecified), the Vulkan/OpenGL present-method flags word - unnamed by NVAPI, used by NVIDIA's own
profiles. A broken DXVK HDR picture with right game output: read the game's driver profile (read-only, e.g. with
NVIDIA Profile Inspector) and diff it against a known-good state before chasing presentation formats. The
setting is the user's to change.

## §6b Silencing a shipping stack's logs
Your add-on and shims: your `#define`. ReShade: `[INSTALL] Logging=0`. DXVK: only the
`DXVK_LOG_LEVEL` env var, set from a DLL the game imports — and **verify the value against the
binary**: `none` is not in 2.5.3 (its tokens are trace/debug/error), so a "silenced" build kept writing.

## §7 Healthy-log checklist
ReShade.log: one "running through Vulkan on DXVK" for the real device, "deferred to first use" for
probes. Shim log exists with one line per injection. nvngx log progresses through "Loading NGXCubin
kernels" → `SetGPUArch` → cubins. DXVK log: injected extensions present; the Presenter block. Evaluate
cost flat 0.1-0.9 ms. **Indicator state logged.**

## §8 VRR without layering — every configured route is closed
Read the presentation mode first with PresentMon; if it already says independent flip, the third-party
tools have nothing to offer. Routes: NVCP present method (0 native/FSE, 1 layered, 2 auto; per-app via
Inspector `0x000802A5`); Special K (no Vulkan); DWM MPO registry keys (the wrong direction); window
stylers; dgVoodoo2; app-controlled FSE (refused). DXVK's own changelog flip-flopped on FSE (2.5.2
disabled, 2.5.3 opt-in): it is a genuine trade. The layered path's cost: its present blocks DXVK's
submit thread (2.5.3 has no presenter thread), ~82% GPU at a CPU-bound ceiling.

**Moving that present to a thread of your own does not help (VERIFIED 2026-11-21, ACO,
layered + "Allow promoting DXVK to DXGI").** The layered `vkQueuePresentKHR` holds every other submission on
the DEVICE while it runs (~5.5 ms at a 13.4 ms frame; it waits for the frame's GPU work). Presented from the
add-on's own thread on a dedicated queue, DXVK's `vkQueueSubmit2` calls went 0.78 -> 6.23 ms a frame, DXVK's
next acquire (moved to the render thread) blocked 3.65 ms, fps unchanged (74.8 vs 74.6). What it does cost
the GPU: ~6% of the frame with none of DXVK's work queued (0.8 ms, right after the present lets go) - measured
with an observer on the shim's `vkQueueSubmit2` / `vkWaitSemaphores` that rebuilds DXVK's gpuload
(`dxvk_queue.cpp` finishCmdLists: finish queue empty). The only routes off it keep a DXGI flip-model swapchain
(§11, or a DXVK with a DXGI presenter); native Vulkan WSI loses VRR and HDR (§9).

## §9 The trade is four-way (fps × alt-tab × HDR × VRR), measured
| present method | allowFse | fps | alt-tab | HDR | VRR |
|---|---|---|---|---|---|
| 1 layered | False | −20% | yes | yes | yes |
| 0 native | True | full | no | yes (exclusive) | yes |
| 0 native | False | full | yes | **GPU fault** | **no — composed flip** |
List every feature a configuration delivers before trading it.

## §10 VRR is gated on independent flip
Windows grants independent flip to DXGI flip-model swapchains; NVIDIA's native Vulkan WSI lands in
composed flip whatever the G-Sync profile says, so layering is the only configured route. On some
titles layering deadlocks (B33): test it on the bare game before promising VRR.

## §11 The route left: replace the presenter (theory, 2026-09-04)
Hook `vkQueuePresentKHR`, export the finished image through a shared NT handle, present it through
your own flip-model DXGI swapchain on the game's HWND from your own thread: independent flip with the
present method left native, no blocking layered present. Measured parts: a D3D12 swap chain on a D3D11
app's HWND ran at 2.000× (an earlier prototype); a 1440p-class FP16 copy costs 0.06 ms. Risk: two presenters on
one HWND (B33's signature) — prototype that first. **Built since, inside DXVK: §12.**

## §11a A game's vendor path: the NVIDIA identity can cost CPU, and AGS can be stood in for (2026-11-09, ACO)
`dxgi.hideNvidiaGpu` changes only the IDs DXVK reports, but the GAME branches on them. Assassin's Creed Origins on
DXVK 2.5.3 ran ~5-20% slower where the CPU limits with the NVIDIA identity than with DXVK's default AMD one -
not NvAPI (an NvAPI gate counted 0.06 calls/frame) and not deferred contexts (both paths ~54 lists/frame).
Its HDR on the AMD path goes through AGS (`agsInit`, `agsSetDisplayMode`, `agsDeInit` only, AGS 5.1.1), which fails
without an AMD driver. A stand-in `amd_ags_x64.dll` that reports an HDR10 display and maps `agsSetDisplayMode` to
DXVK's `IDXGIVkInteropFactory1::SetGlobalHDRState` (what dxvk-nvapi does for `Disp_HdrColorControl`) gave HDR on
the AMD path; NGX keeps the GPU through dxvk-nvapi with `DXVK_ENABLE_NVAPI=1` set before NvAPI_Initialize
(dxvk-nvapi 0.9.2 otherwise skips an NVIDIA adapter DXVK hides). Two traps: (1) get DXVK's interop by
QueryInterface from an `IDXGIFactory1` - asking a ReShade-hooked `CreateDXGIFactory1` for the interop IID made
ReShade hook a six-slot vtable at slots 10-24 and the game died silently; (2) find which AGS/NvAPI functions a
game names by scanning its exe (strings for AGS, the 32-bit ids of `nvapi_interface.h` for NvAPI) before
emulating anything.

## §12 DXVK forks with a native DXGI presenter (2026-11)
Some DXVK forks can present through their own DXGI flip-model swapchain, fed from DXVK's images through a D3D12
copy, instead of Vulkan WSI: independent flip and VRR without layering or exclusive fullscreen, Windows-owned
HDR, and the game is told Windows' REAL HDR state. It is §11's route, realised. What it changes for a mod:
- **No VkSwapchainKHR exists**, so anything that hooks `vkQueuePresentKHR`/acquire (frame-generation present
  paths) never runs; the fork has to offer its own hook point for that.
- Detect it per swapchain, from what the game-facing swapchain (ReShade's `get_native()`) answers to the fork's
  own interfaces - stock DXVK has none of them.
- The driver's Vulkan/OpenGL present method (§8-§10) does not apply to it. It is the player's setting in any
  case: report it, never write it as a fix.
- SR needs nothing special beyond B39; NGX runs on DXVK's device as before.
