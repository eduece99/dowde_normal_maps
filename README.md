# DoW: Definitive Edition — DLL injection / render modding workspace

Workspace for reverse-engineering DoW:DE's renderer and building a DLL-injection
mod (proxy `winmm.dll` next to `W40k.exe`) that adds normal-map support to the
engine's fixed-function material pipeline.

**Goal:** object-space normal maps rendered via
`DOTPRODUCT3(normalmap, TFACTOR)` fixed-function stages — either data-only
(authoring a `dot3` blend-tree shader the engine already supports) or by
hooking spDx9.dll's tree→stage compiler at runtime.

## Layout

| Path | Purpose |
|---|---|
| `analysis/` | RE scripts, notes and derived artifacts (see below) |
| `.opencode/` | OpenCode workspace for this project (commands/agents when running `opencode` from here) |
| `AGENTS.md` | State summary + pointers for future agent runs |

**Runtime files must stay in the game root**, not here:

- `../../runoptions.cfg` — one line `-dev`. Enables developer mode, which is
  what turns on the `Shared Shader Usage Log` (channel `SUDS`) and the other
  usage logs. Delete to revert. Do not use with online play.

## analysis/

Regenerate the two big derived files with `python3 analysis/rebuild_artifacts.py`
(needs objdump + numpy; ~2 min):

- `w40k_disasm.txt` — full objdump of W40k.exe (not stored; ~173 MB)
- `w40k_targets.npy` — RIP-relative xref target table for fast scans (not stored; ~77 MB)

Kept in the repo:

- `spdx9_analysis.md` — the master notes: spDx9.dll blend-op/texture tables,
  W40k.exe debug-log architecture, the `SUDS` enable chain, all key addresses.
- `xrefs40k.py` — PE/xref helpers (objdump-address lookup style).
- `chunky.py` — Relic Chunky parser (WHM/WHE/SGM chunks).
- `w40k_shader_strings.json` — RVAs of the shader-log strings.
