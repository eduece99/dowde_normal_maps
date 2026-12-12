# DoW: Definitive Edition — DLL injection / render modding workspace

Workspace for reverse-engineering DoW:DE's renderer and prototyping a runtime normal-map injection mod for the engine's fixed-function D3D9 material path.

**Current approach:** a proxy `winmm.dll` placed next to `W40k.exe` exports the normal `winmm` entry points, captures the D3D9 device, and (when enabled) applies object-space normal maps via fixed-function `DOTPRODUCT3` / texture-stage combiner state.

> Scope: singleplayer/modding experiments only. This is not for multiplayer use.
> Expect instability/crashes on some exits/drivers/Wine setups; keep backups.

## Quick install (use the prebuilt/provided DLL)

Copy these into the Dawn of War: Definitive Edition game root (the folder containing `W40k.exe`):

| Path (game root) | Purpose |
|---|---|
| `winmm.dll` | Proxy DLL that loads the real `winmm.dll` and installs D3D9 hooks/injection. |
| `normalmap_test.txt` | Runtime config read by `winmm.dll` at startup (and some values on mode switches). |
| `normalmaps/` | Folder containing `.nmap` files (scanned at startup by default). |

Notes:
- `normalmap_test.txt` and `normalmaps/` are read from the game root (resolved relative to the DLL/game directory).
- `winmm.dll.old` / other backup names are ignored by the game; keep a backup before replacing.
- Remove/rename `winmm.dll` to disable the mod.

## Build (Linux cross-compile)

Prerequisite: MinGW-w64 (`x86_64-w64-mingw32-gcc`).

From `ModTools/DLLinjection`:

```bash
x86_64-w64-mingw32-gcc -shared \
  -O2 -Wall -Wextra \
  -Wno-unused-parameter -Wno-cast-function-type -Wno-format-truncation \
  -o /tmp/opencode/winmm_inject_vXX.dll \
  src/proxy_winmm_inject.c src/winmm_proxy.def \
  -Wl,--out-implib,/tmp/opencode/libwinmm_injXX.a \
  -lkernel32 -lm

cp /tmp/opencode/winmm_inject_vXX.dll \
  "/path/to/Dawn of War Definitive Edition/winmm.dll"
```

`compile.txt` contains the same command. Restart the game (fresh Wine prefix/session) after copying a new DLL.

## Runtime usage / controls

The proxy reads `normalmap_test.txt` from the game root. `log=1` writes `proxy_winmm_loaded.txt` in the game root (noisy; keep off for normal play).

Hotkeys (in-game):

| Key | Action |
|---|---|
| `F9` | Cycle mode: `0 off -> 1 flat -> 2 bump -> 3 tag-colour -> 4 checker -> 5 real normal map` |
| `F8` | Cycle forced normal-map selection (`auto` / specific loaded `.nmap` index) |
| `F10` | Cycle candidate texture selection (debug aid for identifying which texture is being drawn) |
| `F11` | Dump draw/candidate report and texture dumps (diagnostic; use with `log=1` when needed) |

Mode notes:
- `mode=0` is the low-overhead baseline (heavy D3D hooks are not installed).
- `mode=5` is the real normal-map mode.
- Modes `1-4` are debug/visualization modes.

## `normalmap_test.txt` (config)

Example:

```ini
mode=5
worldlight=0
light=0.4,-0.5,0.77
normal_ambient=0.15
normal_gain=1.7
normal_mips=1
strict_fvf=1
allow_alpha=0
disable_hooks=0
minimal_hooks=1
draw_hooks_only=0
normal_format=dxt5
log=0
```

Common keys (see `read_config()` in `src/proxy_winmm_inject.c` for the full set):

| Key | Meaning / values |
|---|---|
| `mode` | Initial mode (`0`-`5`). |
| `normal_dir` | Directory scanned for `*.nmap` (default `normalmaps`). Set empty to disable scan. |
| `normal_file` | Explicit `.nmap` file(s) (comma/space separated). Scanned dir files are also loaded. |
| `normal_hash` | Manual CRC(s) for v1/manual mapping cases (comma/space separated). |
| `normal_mips` | `1` generates mipmaps on upload (default). |
| `normal_format` | Upload format: `bgra8`/`a8r8g8b8` (default quality), `dxt1`/`bc1`, `dxt5`/`bc3`. `bc5`/`ati2` falls back to `dxt5` (fixed-function DOT3 needs RGB). |
| `worldlight` | `0` object-space/headlamp-style (recommended with minimal hooks); `1` uses world transform (requires transform hook / not compatible with `minimal_hooks`/`draw_hooks_only`). |
| `light` | Light direction vector (`x,y,z`) used for DOT3. |
| `normal_ambient` / `normal_gain` | Lighting/tint tuning for the DOT3 result. |
| `strict_fvf` | `1` only inject likely unit/terrain draws (XYZ|NORMAL|TEX). Set `0` only for diagnosis. |
| `allow_alpha` | `1` allows alpha-blended draws (can be slower / unintended). |
| `minimal_hooks` | `1` installs only hooks needed for injection (default). |
| `draw_hooks_only` | `1` experimental: hook only Present+Draw* and query device state (slower, but useful for debugging). Forces `worldlight=0`. |
| `disable_hooks` | `1` loads proxy but disables D3D hooks (debug/safety). |
| `log` | `1` enables `proxy_winmm_loaded.txt` logging. |

## Normal maps (`.nmap`) and matching

The runtime loader reads a custom `.nmap` container (not DDS at runtime): header + raw BGRA8 mip0 pixels. The proxy can generate mip levels on upload (`normal_mips=1`).

### How matching works
- The proxy computes a CRC32 of the bound diffuse texture's mip-0 bytes.
- A `.nmap` v2 header may contain the target diffuse CRC.
- Additional CRCs can be provided via sidecar files next to the map:
  - `<name>.crcs`
  - `<name>.nmap.crcs` (accepted; `<name>.crcs` also works)
- One `.nmap` can match many CRCs (useful for WTP/RTX/team-colour variants).

### Prepare a normal map

`tools/prep_normalmap.py` converts an image (TGA/PNG/DDS/BMP/JPG) into `.nmap` and can compute/patch the diffuse CRC.

```bash
# Compute CRC from a Relic Chunky texture (.rsh/.rtx/.whm/.wtp) and write .nmap
python3 tools/prep_normalmap.py chaos_bike_normal.tga normalmaps/chaos_bike_normal.nmap \
  --rsh /path/to/chaos_bike.rsh --tex chaos_bike

# Or compute CRC from a DDS diffuse
python3 tools/prep_normalmap.py input.tga normalmaps/out.nmap --dds diffuse.dds

# Or set CRC(s) manually
python3 tools/prep_normalmap.py input.tga normalmaps/out.nmap --crc 0x94bc4633

# Patch CRC(s) into an existing .nmap (no re-encode)
python3 tools/prep_normalmap.py existing.nmap --set-crc 0x94bc4633,0x5a2ea7d5
```

Useful flags:
- `--flip-v` / `--flip-g` for orientation/convention fixes
- `--crc-file` / `--set-crc-file` to read CRCs from logs/text files or a directory of `texdump_*.dds`

## Tools primer (`tools/`)

Run from `ModTools/DLLinjection` (scripts import local helpers).

- `tools/prep_normalmap.py` — main converter. Image -> `.nmap` (v2), computes diffuse CRC from `.rsh/.rtx/.whm/.wtp` or DDS, can patch CRCs into an existing `.nmap`, can emit multiple per-CRC outputs.
- `tools/find_texture_crcs.py` — scans mod folders for a texture family (same base name across `.rsh/.rtx/.whm/.wtp`) and prints unique CRCs; can write/append a `.crcs` sidecar. Useful when runtime CRC differs by variant (e.g. WTP/RTX).
- `tools/extract_textures.py` — extracts mip0 textures from Relic Chunky files to DDS (and optionally PNG/TGA via Pillow). Handy for inspecting the actual diffuse a normal was authored against.
- `tools/check_normalmaps.py` — sanity-checks a `normalmaps/` folder (`.nmap` headers/payload sizes, CRC=0 warnings, duplicate CRCs; optional cross-reference against `.rsh` dir).
- `tools/rsh_extract.py` — Relic Chunky texture parser/helper used by the other scripts.

Typical workflow for a new asset:
1. Find the diffuse texture(s) in the mod (`.rsh/.rtx/.whm/.wtp`) and confirm the family/variants.
2. Extract/inspect the diffuse if needed (`extract_textures.py`).
3. Generate `.nmap` from your normal image with the matching diffuse CRC (`prep_normalmap.py --rsh ... --tex ...`).
4. If variants use different CRCs, collect them (`find_texture_crcs.py`) and write a `.crcs` sidecar (or regenerate with multiple CRCs).
5. Put `.nmap` (+ optional `.crcs`) in `normalmaps/`, set `mode=5`, launch fresh and test.

## Troubleshooting

- **No visible change**: confirm `winmm.dll` is in the game root and a fresh session was launched; set `log=1` temporarily and check `proxy_winmm_loaded.txt` for the `proxy_winmm.dll loaded OK` banner and config line.
- **No match for a specific unit**: the bound runtime CRC may differ from the source file CRC (team colour/WTP/RTX variants). Use `find_texture_crcs.py` and a `.crcs` sidecar.
- **Slow / unstable**: use `mode=0` as baseline; prefer `minimal_hooks=1`, `draw_hooks_only=0`, `strict_fvf=1`, `allow_alpha=0`, `log=0`. `draw_hooks_only=1` is experimental.
- **Normal map looks dark/inverted**: adjust `worldlight`, `normal_gain`, `normal_ambient`, and regenerate with `--flip-g` / `--flip-v` if needed.

## Layout

| Path | Purpose |
|---|---|
| `src/proxy_winmm_inject.c` | Proxy DLL + D3D9 hook/injection implementation. |
| `src/winmm_proxy.def` | Export definitions for `winmm.dll` proxy. |
| `tools/` | Python helpers for extracting textures, computing CRCs, and building/checking `.nmap` files. |
| `analysis/` | RE scripts/notes and derived artifacts (see below). |
| `normalmap_test_example.txt` | Example config. |
| `compile.txt` | Build command. |
| `AGENTS.md` | State summary + pointers for future agent runs. |

**Runtime files used by the game (game root, not this folder):**
- `winmm.dll`
- `normalmap_test.txt`
- `normalmaps/*.nmap` (+ optional `.crcs` sidecars)
- `proxy_winmm_loaded.txt` (only when `log=1`)

## analysis/

Regenerate the two big derived files with `python3 analysis/rebuild_artifacts.py`
(needs objdump + numpy; ~2 min):

- `w40k_disasm.txt` — full objdump of W40k.exe (not stored; ~173 MB)
- `w40k_targets.npy` — RIP-relative xref target table for fast scans (not stored; ~77 MB)

Kept in the repo:

- `spdx9_analysis.md` — master notes: spDx9.dll blend-op/texture tables, W40k.exe debug-log architecture, the `SUDS` enable chain, all key addresses.
- `xrefs40k.py` — PE/xref helpers (objdump-address lookup style).
- `chunky.py` — Relic Chunky parser (WHM/WHE/SGM chunks).
- `w40k_shader_strings.json` — RVAs of the shader-log strings.
