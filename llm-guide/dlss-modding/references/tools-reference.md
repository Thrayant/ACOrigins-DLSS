# Tools and commands

Toolchain the lessons were built with: Visual Studio's MSBuild (run it from PowerShell or cmd; Git Bash
mangles `/p:` arguments into paths), `fxc.exe` from the Windows SDK, and the NVIDIA DLSS SDK (310.9.1,
from github.com/NVIDIA/DLSS).

## §1 Shader recon

**Check whether the game hands you its shaders, before any trace.** Wildlands ships 1932 plain DXBC
blobs in `shadercontainer_engine_win64_f.dll`; each blob's CRC-32 (zlib, poly `0xEDB88320`) is exactly
the hash a ReShade add-on and the Luma trace report:

```python
# DXBC header: 'DXBC' | 16-byte digest | u32 version | u32 TOTAL SIZE (+24) | u32 chunk count (+28)
for m in re.finditer(b"DXBC", data):
    off = m.start(); total = struct.unpack_from("<I", data, off + 24)[0]
    if 32 <= total <= 4_000_000 and off + total <= len(data):
        crc = zlib.crc32(data[off:off + total]) & 0xFFFFFFFF
```
The exact size at +24 is what makes the hashes right; sanity-check the chunk count. Full script: this
repository's `tools/extract-shaders.py`. The bytecode is the publisher's: read locally,
never redistribute it or its disassembly; gitignore the output first.

**Disassemble:** `fxc /nologo /dumpbin /Fc out.asm shader.cso` — the reflection block names every slot.
**Luma trace:** Development build → overlay → Captured Commands → Dump Trace to File
(`Luma/<Game>/TraceDump.txt`); line format `PS=0xHASH | SRVn(hash,fmt,WxH) | RTVn(...)`.
**An add-on can dump bytecode itself** at `init_pipeline` (it already holds it).

## §2 DLL forensics
`dumpbin /imports x.dll` (who loads what by which name — basename races), `dumpbin /exports` (forwarder
lists). Identify a DLL by size and hash against the project's table. Grep a binary for its real config
keys (DXVK) or for your own build marker (`grep -aoE 'built [A-Z][a-z]{2} [ 0-9]{2} [0-9]{4} [0-9:]{8}'`).

## §3 Builds
- Luma game module (one project): `msbuild "Luma-Framework\Source\Games\<Game>\<Game>.vcxproj"
  /p:Configuration=Publishing-Release /p:Platform=x64 "/p:SolutionDir=<abs>\Luma-Framework\\"
  /p:SolutionName=Luma`. Configurations: Development-Debug, Development-Release, Publishing-Release,
  Test-Release (no plain "Release"). Luma's ReShade: `Source\External\reshade\ReShade.sln`,
  `Release` / `64-bit`.
- A native ReShade add-on (this repository): `build/Wildlands-DLSS.vcxproj` Release|x64 with
  `/p:DlssSdkDir=<sdk>`; its ReShade fork via `reshade-fork/build.ps1` (build the `.sln`, platform `64-bit`);
  stage, manifest and verify the release with `tools/package.py`.
- Shims (x64 Native Tools prompt): `lib /def:nvapi64.def /machine:x64`;
  `cl /O2 /LD dinput8_proxy.cpp /link /DEF:dinput8.def nvapi64.lib`;
  `cl /O2 /LD /DVK_SHIM_FULL_EXPORTS vulkan1_shim.cpp`.
- Post-build copies fail silently: deploy by script, verify by hash, check the game is closed.

## §4 Instrumentation patterns
- **Rate-limited streak:** log the first hit and every Nth with a running count; log the total when
  it ends. Any per-frame warning uses it.
- **Perf counters:** rdtsc RAII scopes → atomic cycles + calls; report per 600 frames calibrated
  against QPC; the ranking is the signal (cycles sum across threads).
- **Flow fingerprints:** per-event lines with identity + payload (`cap out=%p j=(x,y) ctx=%p`); the
  jitter value doubles as a frame fingerprint.
- **Exact-match counters** of one predicate at several observation points (§4 of methodology).
- **Per-thread CPU by start module:** sample every thread's CPU time and group by the module its start
  address lies in — shows whether the driver's worker thread (`nvwgf2umx.dll`) runs.
- **Presentation mode and per-frame waits:** PresentMon 2.x
  (`PresentMon --process_name <exe> --output_file x.csv --terminate_on_proc_exit`): PresentMode, MsInPresentAPI, CPU busy/wait, GPU
  busy/latency.
- **GPU state:** `nvidia-smi --query-gpu=timestamp,pstate,clocks.gr,power.draw,utilization.gpu
  --format=csv -lms 250 -f gpu.csv` in the background during a run.

## §5 Crash and hang capture
- In-process: vectored handler (severe codes) + unhandled filter → code, module+offset, thread,
  registers, bytes at `rip`, an `RtlVirtualUnwind` walk; hard-capped.
- WER LocalDumps (`HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\<exe>`,
  DumpType 2); delete at phase end.
- Hangs: a small script calling `MiniDumpWriteDump` (dbghelp) on the hung process, then a return-address
  scan of the dump's thread stacks; `rundll32 comsvcs.dll,MiniDump <pid> <path> full` as a last resort.
- Device loss: nvlddmkm events (`Get-WinEvent -FilterHashtable @{LogName='System';
  ProviderName='nvlddmkm'}`) and the first device-lost line (methodology §18).

## §6 Environment
- `setx` does not reach a running launcher; a launcher `.cmd` that sets variables is deterministic.
- `DXVK_NVAPI_LOG_LEVEL=info` (+ `_LOG_PATH`), `DISABLE_RTSS_LAYER=1`; NGX logs land beside the exe.
- **`HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` `ShowDlssIndicator`:** the on-screen DLSS
  indicator, read by release DLLs too. It costs 1-6 ms of CPU per D3D11 evaluate; read it (and its
  key's last-write time) before any performance run.
- NVIDIA driver profile: export it read-only (NVIDIA Profile Inspector, or NvAPI's DRS functions) and diff
  against a known-good export. Changing driver settings is the player's call.
- A frozen game holds file locks: kill it before redeploying.

## §7 The DLSS SDK's own documents outrank this skill
`pdftotext -layout "<sdk>/doc/DLSS_Programming_Guide_Release.pdf" guide.txt` (or `pypdf`), then grep.
| where | settles |
|---|---|
| §3.5 | mip bias `log2(render/display) - 1` (+ easing for shimmer) |
| §3.6.1 | MV format and direction |
| §3.7.1.1 | jitter phases `8 × (target/render)²`; NVIDIA trains on Halton |
| §3.7.3 | `InJitterOffsetX/Y`: render pixels, ±0.5, the projection's offset, **same direction system as MVs** |
| §8.4 | jitter troubleshooting; §8.4.1.6.c: negate or scale before the call |
| `utils/DLSS_Debug_Jitter_Configs.txt` | CTRL+ALT+F9/F10 transforms — **dev DLL only** |
The F9/F10/F12 hotkeys need the development `nvngx_dlss.dll` (usually a different version too).
