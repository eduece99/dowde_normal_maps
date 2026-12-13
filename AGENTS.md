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

## v38 — perf + regression fixes (2026-12-13)

- **`minimal_hooks=1` is the working set again**: Present, SetRenderState,
  SetTexture, SetTextureStageState, SetFVF, DrawPrimitive/DrawIndexedPrimitive.
  The Set* hooks are *required*: they keep `g_st` live and remap the engine's
  own stage 6/7 writes while injected (that is why the normal map persists).
  v37 had briefly made `minimal_hooks` draw-only; that removed the remap and
  normal maps stopped showing.
- `draw_hooks_only=1` is now explicitly **experimental/broken visually** —
  only Present+Draw*, state via `Get*` per draw. Used for overhead tests only.
- **Material memo** (`g_memo`, `mat_key()`, `NMEMO=1024`) replaces the old
  injection cache: one FNV fingerprint over `tex[0..7]`, FVF, ALPHABLEND,
  stage7 COLOROP, mode/map/sel then a direct-mapped table lookup. Flushed on
  F8/F9/F10 (`inj_cache_invalidate()` → `memo_flush()`). F8/F10 sidestep the
  old `pick_cache` staleness bug (it now keys on map_active/sel/ncrc).
- `scan_stages=N` (default 4): CRC scan width, raise to 8 if a diffuse binds
  on stages 4-7.
- `profile=1`: RDTSC profiler → `proxy_profile.txt`, one line per 10 s, works
  with `log=0`. Buckets: scan/refresh/apply/remove/crc + memo hit/miss +
  CRC readback count. Use it before optimising further.
- Not yet answered: mode-5 slowdown persisted across every hook reduction
  (v30-v37), so the cost is probably the per-material decision or the stage
  6/7 state churn, not hook dispatch. Get a `profile=1` session before
  changing more code.

## v39/v40 — profiling verdict + FPS measurement (2026-12-13)

- `profile=1` on v38 produced a session in a battle: **all proxy CPU work was
  ~8 ms per 10 s wall time (≈0.08%)** — `scan` 5.4 ms / 8.2k picks (0.66 µs
  each), `crc` 2.2 ms / 3 readbacks (0.7 ms each), `apply`/`remove` 0.6 ms /
  144 calls.  Matches the earlier finding that trimming hooks (v30–v37)
  changed nothing: **the proxy is not the bottleneck**.
- Also observed: memo hit rate only ~39% (memo[hit=86917 miss=100564]) — the
  material set is large and churns, so `pick_target()` runs on most draws; it
  is still only 0.66 µs, so leave it.  One interval showed `crc=296 ms / 77`
  readbacks: a 2048² DXT5 `LockRect` can stall on pending GPU work → rare
  multi-hundred-ms hitches when new textures appear (bounded, ignore for now).
- Task runs under **Wine** (wined3d).  Conclusion: the remaining mode-5 cost is
  the extra fixed-function texture stage chain, which wined3d emulates with
  generated shaders.  `run_hooks`/state churn is a red herring.
- v39: added FPS accounting to the proxy (frames per presented frame, attributed
  to the mode active during the interval) → title bar shows `N fps`, and
  `proxy_profile.txt` lines end with `fps[0=.. 5=..]` (cumulative per mode).
  Added profiler buckets for the hook bodies: `draw`, `sts`, `tex`, `rs`, `fvf`
  plus `sts6` (stage 6/7 remaps while injected).
- v40: `chain=1|2` config knob. `2` (default) = DOT3→TEMP + MODULATE2X.
  `1` = single-stage DOT3 only (no diffuse colour, diagnostic).  If `chain=1`
  restores FPS, the stage-7 pass (D3DTA_TEMP + MODULATE2X) is the cost and the
  next step is a cheaper 2-stage formulation or accepting the single stage.
- Test recipe: one session, mode 5, cycle F9 through 0..5 (~5 s each), play
  ~60 s in mode 5, then read the `fps[...]` table. Compare with `chain=1`.

## v41/v42 — root cause of the mode-5 slowdown (2026-12-13)

**It was `GetAsyncKeyState` in the draw path.**  `profile=1` on v40 showed
`draw=8.6 s` per 10 s of wall time — 206 µs per draw call — while `scan`,
`apply`, `remove`, `crc`, `sts`, `tex`, `rs` were all microseconds.  The four
hotkey pollers gated with

```c
if (now - last < 400) return;
if (!(GetAsyncKeyState(VK_Fx) & 0x8000)) return;
last = now;            /* only updated on a press! */
```

so the 400 ms gate never engaged and the key state was queried on *every*
draw — three of them from `injection_on_draw()`.  Under Wine a
`GetAsyncKeyState` is a server round trip (~70 µs), giving 3 × 70 µs ≈ 206 µs
per draw.  Frame time matched exactly: 376 draws/frame × 206 µs ≈ 77 ms ≈
1/11 fps.  Mode 0 returns before the polls, hence 55 fps.

Fix (v41/v42):
- `last = now` now happens on every poll attempt (gate on the poll, not the
  press).
- All hotkey polling moved to `Hook_Present` (polled per presented frame, each
  self-gated at ~120 ms). **The draw path must never call user32** — it is now
  pure arithmetic plus `GetTickCount` (cheap, shared-memory).
- `Hook_Present` keeps the 250 ms block for FPS accounting + title only.

Consequence: hook count, memo, `scan_stages`, `minimal_hooks` were never the
issue (v30–v37 "no gain" results are all explained).  `chain` (v40) is still a
legitimate GPU-cost knob but was not the cause.  The remaining difference
between modes 1-4 and mode 5 is genuine pixel work: modes 1-4 inject on every
material (including terrain), mode 5 only on CRC-matched ones.

## v43 — build identification (2026-12-13)

- **Stale-DLL trap:** two test runs were wasted because `winmm.dll` on disk had
  been reverted to v39 (the previous copy) while we were discussing v41/v42 —
  the profile therefore still showed 175-190 µs per draw and mode-5 battle FPS
  of 11-13.  Always verify the deployed binary *and* the runtime banner, not
  just the exit code of the copy.
- `PROTO_VER` macro is now the single source of the version: the window title
  reads `DoW NormalMap v43 [F9] mode=…`, and every PROF line starts with
  `PROF v43 …`.  If the user reports numbers, ask for/check that version.
- Per-mode FPS counters reset when switching *into* a mode, so `fps[m]` is the
  latest stint in that mode (battle vs battle) rather than an average that
  includes a menu from 20 minutes earlier.
- Deploy recipe (verify the hash, not just the copy):
  `cp -f /tmp/opencode/winmm_inject_vNN.dll ../winmm.dll`
  `sha256sum ../winmm.dll /tmp/opencode/winmm_inject_vNN.dll`
  `strings ../winmm.dll | grep -m1 "loaded OK"`

## v44 — normal-map mip selection knobs (2026-12-13)

- The proxy never had a distance/LOD threshold: D3D9 selects the mip from the
  screen-space footprint.  What it *does* control is whether mips exist
  (`normal_mips`, since v26) and, from v44, the stage-6 mip state.
- v44 adds `normal_lod_bias` (float → `D3DTSS_MIPMAPLODBIAS`, negative =
  sharper) and `normal_maxmip` (`D3DTSS_MAXMIPLEVEL`, `0` = mip 0 only, `-1` =
  untouched).  Both are emitted in `apply_injection()` and remapped in
  `inj_sts_value()` so engine stage-6 writes cannot clobber them.
- Mip generation (`load_real_normal_tex`) box-filters 2×2 and **renormalises**
  each level, so lighting at distance stays correct but detail is lost — that
  is what reads as "less apparent" at range.
- `scan_stages=4` (v37) silently drops materials whose diffuse binds on stages
  4-7; `scan_stages=8` is the check for "fewer surfaces get a normal map".
