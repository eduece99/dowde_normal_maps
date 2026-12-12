
## SHADER USAGE debug log — how to enable (2026-11-17, W40k.exe x64)

- The "SHADER USAGE -- Loading shared shader '%s'" message is a **channel-tagged warning**:
  `dbWarningfAux(channel FourCC 'SUDS', fmt, name)` — import from **Debug.dll**
  (`?dbWarningfAux@@YAXKPEBDZZ`, IAT slot 0x1413231a0; call site 0x140e29968, loader func ~0x140e29930).
- Channels are gated by a **developer-mode flag**: byte at `[(App+8)+0x250]`, set by
  `0x140bd70e0`: `settings->devmode = Plat::Options::Exist("dev")`
  (Platform.dll `?Exist@Options@Plat@@YA_NPEBD@Z`).
- `Plat::Options` is populated ONLY from **`<exedir>\runoptions.cfg`**:
  `Options::Setup` (export 249, called from W40k init 0x140c11b1f) → `ParseOptionsFile` (0x18001a410):
  GetModuleFileNameA + _splitpath(drive,dir) + "runoptions.cfg", fopen "rt", one option per line,
  optional leading '-' stripped, ';' starts comment. NO GetCommandLine anywhere in Platform.dll;
  no injection path into the vector. Steam launch options do NOT reach this store.
- With devmode on, AppDebug init `0x140bebbc0` constructs 15 LogFile objects (offsets 0x30..0x2a0 in
  global 0x141762e48; LogFile ctor Util.dll `??0LogFile@@QEAA@XZ`) and walks the 20-entry channel
  table `.rdata 0x14132c1f0..0x14132c330` (stride 0x10: {char tag[8]; void* handler; int 1}),
  calling `dbWarningHandlerAdd(channel, handler)` per entry. Tag→handler→LogFile slot:
  - TADG/DOMS→0x140beb590, TRA..IU→0x140beb5c0(+0x30), RACS(SCAR)→0x140beb550(+0x150),
    IA(AI)→0x140beb510(+0x180), CERP(PREC)→0x140beb660, TSNA→0x140beb6a0, NATM→0x140beb6e0,
    RABT(TBAR)→0x140beb620, DNS(SND)→0x140beb720(+0x1e0), SUXF(FXUS)→0x140beb760(+0x1e0?),
    SUMR(RMUS)→0x140beb7a0(+0x1e0), **SUDS(SDUS)→0x140beb7e0 (+0x210 = "Shared Shader Usage Log")**,
    TATS(STAT)→0x140beb820(+0x240). Table ends at ".txt" (0x14132c330).
- Common writer `0x140beb870(LogFile* this, name, header, msgs, count)`:
  `LogFile::IsOpened()` → if not: `LogFile::Create(name, ".txt", true)` (Util.dll
  `?Create@LogFile@@QEAA_NPEBD0_N1@Z`), then `puts` each message line.
  Log names/headers from .data array `0x17144f0` (15 × {name*, header*}, 16-byte stride):
  AILog, ScarLog, DesignMessages, ArtMessages, UIMessages, TaskbarMessages, PrecacheMessages,
  AnimStateMessages, MotionAnimHookupMessages, SoundMessages, "FX Usage Log",
  "Render Model Usage Log", "Shared Shader Usage Log", Warnings, ScaleformMessages.
- Files land in `LOGFILES\<YYYY-MM-DD.HH-MM-SS>\` ("logfiles\%04d-%02d-%02d.%02d-%02d-%02d").
- `rldebuglogging` (Plat::Options::Get int, default 2, read at 0x140bebd6c) — warnings verbosity,
  same runoptions.cfg store (NOT Local.ini).
- Enable: create `<game root>/runoptions.cfg` containing `-dev`. (Created 2026-11-17.)
- SCAR ('RACS' 0x53434152) and 'AI' (0x4149) handlers (0x140beba80) are registered unconditionally
  (after init, 0x140bebd2c–0x140bebd4a).

## Shared shader inventory (2026-11-19 capture)

- Full dev-mode run (runoptions.cfg `-dev`) produced `LOGFILES\2026-11-19.20-04-04\Shared Shader Usage Log.txt`
  with **80 distinct shared-shader loads** (one per texture-share page; all loaded exactly once
  during a single large skirmish). Saved as `analysis/shared_shaders.txt` and
  `logs/shared_shader_usage_log_2026-11-19_20-04-04.txt`.
- Naming pattern: `art/ebps/races/<race>/texture_share/<page>` (e.g. `.../chaos/texture_share/chaos_marine_unit`,
  `.../orks/texture_share/boyz_unit_page`, `.../space_marines/texture_share/force_commander_unit`).
  Races seen: chaos, tau, imperial_guard, space_marines, eldar, orks, ctc (Chaos? campaign), npc.
- No normal/bump/dot3 tokens anywhere in the names — confirms the engine has **no normal-map slot**
  in its material system (slots are diffuse/emissive/AO/opacity/team patterns only).
- Implication for the mod: a normal map must be authored per texture-share page, and the shader
  that consumes it must be grafted onto the same material tree that the shared-shader library
  references. The library lives inside the `.sga` archives (user prefers no extraction) — next
  reverse-engineering target is locating the shader library (search SGAs for chunk code `SSHR`/
  `SHRD` and the names above) and reverse the tree serialization
  (`FBX→SGM` via `FBXtoSGM.exe`, same `sp::Shader`/`sp::Node`/`m_channelOp` grammar as spDx9).
- Route decision still open: Route A (data-only: author a `dot3` blend-tree shader referencing a
  `*_normal` texture) vs Route B (hook spDx9 stage compiler at 0x2f822–0x2fc05 / jump table
  0x180019f44 via proxy winmm.dll, binding normal textures by SSHR texture name).

## Loose shader definitions (.rsh) — Route A is feasible

- The user's shared shaders are NOT in SGAs: they are loose `.rsh` (Relic Chunky) files under
  the mod's `Mod/Data/Art/.../texture_share/` folder, e.g.
  `.../Mods/TTRU_mod/Mod/Data/Art/EBPs/races/tau/texture_share/tau_mounted_knarloc_weapons.rsh`.
  The texture pages are separate `.wtp` files (`*_default.wtp`, `*_spec_default.wtp`, ...).
- `.rsh` structure (parsed by `analysis/chunky.py`): top-level `FOLD SHRF` (name = shader path),
  containing one `FOLD TXTR` per texture page (each with `DATA HEAD` + `FOLD IMAG` with
  `DATA ATTR`/`DATA DATA`) and one `FOLD SHDR` (name = shader path) containing:
    - `DATA INFO` (17 bytes): `dword numChannels` (6), `dword ?` (7), `float` (0.1), `dword` (1), `byte` (0)
    - N × `DATA CHAN` (v3): `dword channelIndex`, `dword hasTexture`, `dword 0`, `byte 0xff`,
      `dword strlen`, `char path[...]`, `dword` (?), `dword` (?), then float32 blend params.
  Channel 0 = diffuse texture, 1 = specular, 2 = reflection, 3-5 = no texture (float-only).
- Route A (data-only `dot3` normal map) is therefore practical: edit a loose `.rsh` to add a
  channel referencing a `_normal` texture, with no SGA extraction and no injection. Open question:
  which CHAN field encodes the blend op (dot3/mult/add/...) vs. TFACTOR/weights, and whether the
  runtime compiler honours a `dot3` channel in this format.
