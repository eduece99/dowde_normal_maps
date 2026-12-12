#!/usr/bin/env python3
"""Find CRCs for a texture "family" (.rsh/.rtx/.whm/.wtp with the same base name).

Combines (1) computing CRCs from Relic Chunky texture files and (2) enumerating
all variant files for a texture name across the DowXP (and optionally other) mod
folders. Output is suitable for a v22 proxy .crcs sidecar (one hex CRC per line).

Usage:
  python3 tools/find_texture_crcs.py chaos_bike
  python3 tools/find_texture_crcs.py chaos_bike --root /path/to/Mods/DowXP/Mod
  python3 tools/find_texture_crcs.py chaos_bike --write normalmaps/chaos_bike_normal.crcs
  python3 tools/find_texture_crcs.py /abs/path/to/chaos_bike.rsh   # explicit file(s)/globs

Notes:
- A CRC is over the bound mip-0 bytes, so different variants (rsh vs wtp, team-
  colour/badge/dirt, rsh vs rtx) legitimately produce different CRCs.
- --rsh-style parsing here handles DXT chunky (rsh/rtx/whm) and uncompressed BGRA8
  chunky (wtp), matching prep_normalmap.crc_from_chunky.
"""
import argparse
import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import prep_normalmap as p  # noqa: E402

DEFAULT_ROOTS = [
    # DowXP mod (pfx copy) - primary
    "/home/edmund/.steam/steam/steamapps/compatdata/3556750/pfx/drive_c/users/steamuser/AppData/Roaming/Relic Entertainment/Dawn of War/Mods/DowXP/Mod",
    # DowXP mod (workspace copy, if present)
    "/home/edmund/.local/share/Steam/steamapps/common/Dawn of War Definitive Edition/Mods/DowXP/Mod",
]
EXTS = (".rsh", ".rtx", ".whm", ".wtp")


def is_texture_file(path: str) -> bool:
    return os.path.isfile(path) and os.path.splitext(path)[1].lower() in EXTS


def gather_files(names_or_paths, roots, exts):
    files = []
    seen = set()

    def add(path):
        rp = os.path.realpath(path)
        if rp in seen or not is_texture_file(path):
            return
        seen.add(rp)
        files.append(path)

    for arg in names_or_paths:
        # explicit path or glob
        if os.path.sep in arg or any(ch in arg for ch in "*?[]"):
            matches = glob.glob(arg)
            if matches:
                for m in matches:
                    add(m)
            elif os.path.isfile(arg):
                add(arg)
            else:
                # try as a glob under roots too
                for root in roots:
                    for m in glob.glob(os.path.join(root, "**", arg), recursive=True):
                        add(m)
            continue

        # treat as a texture family name: find *<name>*.(ext)
        name = os.path.splitext(arg)[0]
        for root in roots:
            if not os.path.isdir(root):
                continue
            for dirpath, _dirs, filenames in os.walk(root):
                for fn in filenames:
                    low = fn.lower()
                    if not low.endswith(exts):
                        continue
                    # match if the basename equals the name or contains it as a family token
                    base = os.path.splitext(fn)[0].lower()
                    needle = name.lower()
                    if base == needle or needle in base:
                        add(os.path.join(dirpath, fn))

    return sorted(files)


def crc_for_file(path, tex_name=None):
    """Return list of (crc, tex_name, w,h, fmtname) for a chunky texture file."""
    results = []
    textures = p._chunky_textures(path)
    if not textures:
        return results
    for t in textures:
        tname, w, h, fmtname, block, data, is_dxt = t
        leaf = tname.split("/")[-1]
        if tex_name and leaf != tex_name and tname != tex_name:
            continue
        if is_dxt:
            crc = p._crc_mip0(data, w, h, block)
        else:
            mip0 = w * h * 4
            crc = p.zlib.crc32(data[:mip0]) & 0xFFFFFFFF
        results.append((crc, leaf, w, h, fmtname, path))
    return results


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("name", nargs="+", help="Texture family name (e.g. chaos_bike) or explicit file/glob(s)")
    ap.add_argument("--root", action="append", default=[], help="Root dir to search (repeatable). Defaults to DowXP mod locations.")
    ap.add_argument("--ext", default=",".join(e.lstrip('.') for e in EXTS), help="Comma-separated extensions to include (default: rsh,rtx,whm,wtp)")
    ap.add_argument("--tex", help="Only TXTRs with this leaf name inside chunky files")
    ap.add_argument("--write", metavar="FILE", help="Write unique CRCs (hex, one per line) to this file (sidecar-ready)")
    ap.add_argument("--append", action="store_true", help="With --write, append/merge instead of overwrite")
    ap.add_argument("--absolute", action="store_true", help="Print absolute paths")
    args = ap.parse_args()

    roots = args.root if args.root else [r for r in DEFAULT_ROOTS if os.path.isdir(r)]
    if not roots:
        # fall back to defaults even if missing, so the error is clear
        roots = list(DEFAULT_ROOTS)
    exts = tuple("." + e.strip().lstrip(".").lower() for e in args.ext.split(",") if e.strip())

    files = gather_files(args.name, roots, exts)
    if not files:
        print("no texture files found", file=sys.stderr)
        print(f"  names: {args.name}", file=sys.stderr)
        print(f"  roots: {roots}", file=sys.stderr)
        return 2

    all_crcs = []  # (crc, leaf, w,h, fmt, path)
    for path in files:
        try:
            rows = crc_for_file(path, args.tex)
        except Exception as e:
            print(f"ERR  {path}: {e}", file=sys.stderr)
            continue
        if not rows:
            print(f"SKIP {path}: no supported textures", file=sys.stderr)
            continue
        for crc, leaf, w, h, fmtname, pth in rows:
            all_crcs.append((crc, leaf, w, h, fmtname, pth))

    # print grouped by file
    by_path = {}
    for crc, leaf, w, h, fmtname, path in all_crcs:
        by_path.setdefault(path, []).append((crc, leaf, w, h, fmtname))
    for path in files:
        if path not in by_path:
            continue
        show = path if args.absolute else path
        for crc, leaf, w, h, fmtname in by_path[path]:
            print(f"0x{crc:08x}  {w:>4}x{h:<4} {fmtname:<5}  {leaf}  ({show})")

    # unique CRCs
    uniq = []
    seen = set()
    for crc, *_ in all_crcs:
        if crc not in seen:
            seen.add(crc)
            uniq.append(crc)

    print(f"\nunique CRCs ({len(uniq)}):")
    for c in uniq:
        print(f"0x{c:08x}")

    if args.write:
        existing = []
        if args.append and os.path.exists(args.write):
            with open(args.write) as f:
                for line in f:
                    line = line.strip()
                    if line.startswith("0x") or line[:1] in "0123456789abcdefABCDEF":
                        try:
                            existing.append(int(line.split()[0], 0) & 0xFFFFFFFF)
                        except Exception:
                            pass
        merged = []
        seenm = set()
        for c in existing + uniq:
            if c not in seenm:
                seenm.add(c); merged.append(c)
        os.makedirs(os.path.dirname(os.path.abspath(args.write)), exist_ok=True)
        with open(args.write, "w") as f:
            for c in merged:
                f.write(f"0x{c:08x}\n")
        print(f"wrote {len(merged)} CRC(s) -> {args.write}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
