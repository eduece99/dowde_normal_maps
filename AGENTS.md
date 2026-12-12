# Agent pointers — DoW:DE normal-map mod

Working dir for this project:
`/home/edmund/.local/share/Steam/steamapps/common/Dawn of War Definitive Edition/ModTools/DLLinjection/`

## Current state (2026-11-17)

- Engine confirmed: W40k.exe PE32+ x64, DirectX 9 via Relic "Spooge" driver
  **spDx9.dll** (runtime-loaded plugin, no exports). Blend-op token table at
  spDx9 .rdata RVA 0xaae70; **`dot3` = op enum 9 → D3DTOP_DOTPRODUCT3**.
  TFACTOR/TEMP args confirmed usable via spdx9_config.txt flags
  (`allowtfactor`, `allowtemp`).
- WHM mod files contain NO material trees (only texture base names); materials
  resolve at runtime by shader name from a shared shader library inside SGAs.
- **SHADER USAGE log enabled** (see analysis/spdx9_analysis.md): devmode flag =
  `Plat::Options::Exist("dev")`, fed only by `<game root>/runoptions.cfg`
  (`-dev` line, already created). Message is
  `dbWarningfAux('SUDS', "SHADER USAGE -- Loading shared shader '%s'", name)`
  (Debug.dll). Output: `LOGFILES\<timestamp>\Shared Shader Usage Log.txt`.
- Next steps: run game with runoptions.cfg present, collect the shader log,
  enumerate shared shader names → decide Route A (data-only `dot3` shader) vs
  Route B (hook spDx9 stage compiler 0x2f822–0x2fc05 / jump table 0x180019f44
  in spDx9.dll via proxy winmm.dll; W40k.exe statically imports WINMM.dll so a
  proxy works identically under Proton).

## User's mod folder (TTRU_mod)

- Path (Proton prefix): `/home/edmund/.steam/steam/steamapps/compatdata/3556750/pfx/drive_c/users/steamuser/AppData/Roaming/Relic Entertainment/Dawn of War/Mods/TTRU_mod/`
  (also mirrored/installed under the game root as `DoWpro` / `TTRU_mod` in some setups).
- Mod data root: `.../TTRU_mod/Mod/Data/` — loose files, **not** inside SGAs. This is where the
  user's authored assets live, including shared-shader definitions (`*.rsh`) and texture pages (`*.wtp`).
- Example shader the user created and has source for:
  `.../Mod/Data/Art/EBPs/races/tau/texture_share/tau_mounted_knarloc_weapons.rsh`
  (Relic Chunky, `FOLD SHDR` with `INFO` + 6 `CHAN` chunks; textures are separate `.wtp` files:
  `tau_mounted_knarloc_weapons_default.wtp`, `_spec_default.wtp`, `_reflection_bright...`).
- `tau_mounted_knarloc_weapons` appeared in the SHADER USAGE log, so it is a real, engine-loaded
  shared shader — a good test case for Route A (data-only `dot3` normal map).
- Other mods present in the prefix: `DowXP`, `DoWpro`, `DXP2`, `DXP3`.

## Tooling

- **Normal-map pairing is now automatic (v17, 2026-12-05).** `normalmap_test.txt`
  no longer needs `normal_hash`: it sets `normal_dir=normalmaps`, and the proxy
  scans `<game>/normalmaps/*.nmap` at device creation. Each `.nmap` (format v2)
  carries the CRC of the diffuse it was made for in its header, so a new texture
  only needs its own `<name>_normal.nmap` dropped in that folder.
  - Regenerate with `tools/prep_normalmap.py IN OUT.nmap --rsh <mod>.rsh --tex <name>`
    (`--dds`, `--crc 0x...`, `--flip-v`, `--flip-g` also work). It prints the CRC.
  - `tools/check_normalmaps.py normalmaps --rsh-dir <texture_share>` validates the
    headers and lists which `.rsh` textures still have no normal map.
  - v1 `.nmap` files still load, but need `normal_hash=` entries (applied by
    position). `normalmaps/legacy/*.v1` are the old two, kept for reference.
- `Hook_SetTexture`'s `TEXBIND` log used to stop after 64 unique (texture, stage)
  pairs because of a fixed `static binds[64]` array — that made textures look
  "never bound". It now uses a per-texture `seen_stage_mask`, so binds are logged
  for every distinct (texture, stage) for the whole session.
- Base-game texture archives (informational): `DoWDE/DoWDE.sga` is a small patch
  archive with `.rtx` files; DE renames `.rsh`→`.rtx` but the content is the same
  Relic Chunky `FOLD TXTR`. DE also ships `_spc` (specular), `_emi`
  (emissive/glow) and `_ao` (ambient occlusion) companions — **no normal maps
  exist anywhere in the DE data**, so a "bumpy" look on DE assets is
  specular/AO/emissive, not DOT3.
  `Archive.exe -a <sga> -l` lists contents, `-e <dir>` extracts (extraction of
  huge archives can crash on `msvcp140` at the very end; files are written first).

- Python (miniforge in /opt) with numpy. objdump/strings/xxd available.
  Not installed: pefile, capstone, Ghidra — do not install without asking.
- `python3 analysis/rebuild_artifacts.py` regenerates `w40k_disasm.txt`
  (objdump -d) and `w40k_targets.npy` (RIP-relative xref target array,
  index = window RVA − 0x1000). **Scan xrefs with numpy on the npy — naive
  byte searches give false zeros.**
- Xref lookup: `target = window_rva + 4 + signed_disp32`. `.pdata` starts at
  file off 0x1761600 (RVA 0x17e3000), 12-byte entries.
- Key W40k.exe addresses (all in analysis/spdx9_analysis.md):
  - devmode setter 0x140bd70e0, flag byte (App+8)+0x250
  - AppDebug init 0x140bebbc0; channel table .rdata 0x14132c1f0..0x14132c330
  - SUDS handler thunk 0x140beb7e0; common writer 0x140beb870
  - log-name array .data 0x17144f0 (15 × {name*, header*})
  - usage-log trace call site 0x140e29968 (dbWarningfAux 'SUDS')
- Proxy DLL path: game root (W40k.exe statically imports WINMM.dll).
- CV-project repo (~/Documents/programming/cv_writing) is unrelated — don't
  touch its `output/` or `ref/` workflows.
