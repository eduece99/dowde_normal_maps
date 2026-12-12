# DoW: Definitive Edition — DLL injection / render modding workspace

Workspace for reverse-engineering DoW:DE's renderer and building a DLL-injection
mod (proxy `winmm.dll` next to `W40k.exe`) that adds normal-map support to the
engine's fixed-function material pipeline.

**Goal:** object-space normal maps rendered via
`DOTPRODUCT3(normalmap, TFACTOR)` fixed-function stages — either data-only
(authoring a `dot3` blend-tree shader the engine already supports) or by
hooking spDx9.dll's tree→stage compiler at runtime.


## Usage in Dawn of War: Definitive Edition

Ensure these files are in the base directory of your dawn of war DE installation:

| Path | Purpose |
|---|---|
| `winmm.dll` | DLL file which performs the texture injection |
| `normalmap_test.txt` | configuration file which the above dll file reads to configure the way normal maps are injected |
| `.normalmaps/` | normal maps go here |

normal map files can be prepared from a .tga file which you have generated prior.  a python script has been included which can be executed to create the .nmap file necessary to match your texture

python3 prep_normalmap.py INPUT OUTPUT.nmap --rsh chaos_bike.rsh --tex chaos_bike

INPUT = .tga file normal map
OUTPUT = name (not path) of output .nmap file
--rsh = path to .rsh file which the game uses.  Can also use .rtx and .wtp files with this argument.
--tex = the name of the texture (usually same as the file, minus the extension)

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
