# LLM guide: retrofitting DLSS into games

`dlss-modding/` is the working knowledge behind this mod, written as a **skill for an AI coding agent**:
how to put NVIDIA DLSS Super Resolution (DLAA and upscaling) into a DirectX 11 or 12 game that never
shipped it - by replacing the game's temporal anti-aliasing, or, in a game without it, by adding jitter and
motion vectors - and how to debug what goes wrong. It was distilled from four integrations (Assassin's
Creed Origins and Odyssey, Ghost Recon Wildlands, Forza Horizon 2) and is meant for anyone, human or model,
who wants to build a similar mod for another game.

| file | what it holds |
|---|---|
| `dlss-modding/SKILL.md` | the entry point: the input contract DLSS needs, the phases of an integration, a symptom → cause triage table |
| `references/integration.md` | the integration playbook: recon, TAA replacement, wiring inputs, taking over a game's upscale, performance, HDR, shipping; a game without TAA (D3D12) |
| `references/bug-catalog.md` | 55 bugs hit and root-caused on real integrations: symptom, cause, how it was found, fix, how to verify |
| `references/methodology.md` | how to work when you cannot attach a debugger: test-run design, logs, instruments that lie, harnesses, in-game input captures, replaying captures through DLSS offline |
| `references/dxvk-vulkan.md` | DLSS for games running on DXVK: load chain, NGX's Vulkan backend, presentation, HDR and VRR |
| `references/tools-reference.md` | concrete commands: shader extraction, disassembly, DLL forensics, builds, crash and hang capture |
| `references/superseded.md` | ideas that were believed and then disproved - check before re-proposing one |

## Using it

- **Claude Code:** copy `dlss-modding/` to `~/.claude/skills/dlss-modding/` (every project) or to
  `.claude/skills/dlss-modding/` in your mod's repository. It loads when you work on DLSS.
- **Any other model or agent:** give it `SKILL.md` first; it says which reference file to read for what.
- **People:** start with the triage table in `SKILL.md` if you have a symptom, or with `integration.md` if
  you are starting a new game.

## Scope and limits

- Game-specific facts (shader hashes, register slots, constant-buffer offsets) are examples of the method,
  not values for another game: re-derive every one (methodology §21).
- Measurements are from one Ampere-class GeForce GPU and the DLSS 310.x DLLs; costs differ on other
  architectures and versions.
- Single-player graphics modding only. Nothing here touches anti-cheat, DRM or online play, and no mod belongs
  in a multiplayer session.
- A game's shader bytecode belongs to its publisher: read it locally for interoperability, never redistribute
  it or its disassembly.
- NVIDIA's DLSS SDK and its programming guide outrank this guide; the SDK's licence forbids reverse
  engineering the DLSS runtime.

Licensed like the rest of this repository ([MIT](../LICENSE)).
