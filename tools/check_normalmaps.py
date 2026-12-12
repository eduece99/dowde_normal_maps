#!/usr/bin/env python3
"""Sanity-check the automatic normal-map folder before launching the game.

For each <game>/normalmaps/*.nmap (or a folder given on the command line) this
prints the parsed v2 header and verifies the payload length.  It also reports
maps that would never match (CRC 0), duplicate CRCs, and - if --rsh-dir points
at a mod's texture_share folder - which .rsh textures already have a map.

Usage:
    python3 check_normalmaps.py [FOLDER] [--rsh-dir DIR]

Exit status: 0 if every file is usable, 1 if something needs attention.
"""
import argparse
import glob
import os
import struct
import sys

MAGIC = b"NMAP"
V1_HDR = 24
V2_HDR = 32


def read_nmap(path):
    with open(path, "rb") as f:
        head = f.read(V2_HDR)
        if len(head) < V1_HDR or head[:4] != MAGIC:
            raise ValueError("not an NMAP file")
        ver, w, h, fmt, flags = struct.unpack_from("<IIIII", head, 4)
        if ver == 1:
            hdr = V1_HDR
            crc = 0
        elif ver == 2:
            hdr = V2_HDR
            crc = struct.unpack_from("<I", head, 24)[0]
        else:
            raise ValueError(f"unsupported version {ver}")
        if fmt != 1:
            raise ValueError(f"unsupported format {fmt}")
        got = os.path.getsize(path) - hdr
        want = w * h * 4
        if got != want:
            raise ValueError(f"payload is {got} bytes, header says {want}")
        return {"ver": ver, "w": w, "h": h, "flags": flags, "crc": crc, "bytes": got}


def rsh_crcs(folder):
    """CRC of mip 0 for every DXT TXTR in the .rsh/.rtx files in folder."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import rsh_extract as R

    def chain_len(w, h, block):
        total = 0
        while True:
            total += max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * block
            if w == 1 and h == 1:
                break
            w, h = max(1, w // 2), max(1, h // 2)
        return total

    def walk(nodes):
        for n in nodes:
            yield n
            yield from walk(n.get("children", []))

    out = {}
    for path in sorted(glob.glob(os.path.join(folder, "*.rsh")) +
                       glob.glob(os.path.join(folder, "*.rtx"))):
        try:
            buf = open(path, "rb").read()
            if not buf.startswith(R.MAGIC):
                continue
            top = R.parse_chunks(buf, 0x18, len(buf))
        except Exception:
            continue
        for node in walk(top):
            if node["code"] != b"TXTR":
                continue
            attr = data = None
            for c in node["children"]:
                if c["code"] == b"IMAG":
                    for g in c["children"]:
                        if g["code"] == b"ATTR":
                            attr = struct.unpack_from("<IIII", g["payload"], 0)
                        elif g["code"] == b"DATA":
                            data = g["payload"]
            if not (attr and data):
                continue
            w, h = attr[1], attr[2]
            for block in (8, 16):
                if len(data) in (chain_len(w, h, block),
                                 chain_len(w, h, block) - 8,
                                 chain_len(w, h, block) + 4):
                    mip0 = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * block
                    import zlib
                    crc = zlib.crc32(data[:mip0]) & 0xFFFFFFFF
                    out.setdefault(crc, []).append(
                        f"{os.path.basename(path)}::{node['name'].split('/')[-1]}")
                    break
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder", nargs="?", default="normalmaps")
    ap.add_argument("--rsh-dir", help="texture_share folder to cross-reference")
    args = ap.parse_args()

    files = sorted(glob.glob(os.path.join(args.folder, "*.nmap")))
    if not files:
        print(f"no *.nmap in {args.folder}")
        return 1

    bad = 0
    seen = {}
    print(f"{'file':38s} {'ver':3s} {'size':11s} {'flags':5s} {'diffuse crc':12s} note")
    for path in files:
        name = os.path.basename(path)
        try:
            m = read_nmap(path)
        except Exception as e:
            print(f"{name:38s} -   {'':11s} {'':5s} {'':12s} ERROR: {e}")
            bad += 1
            continue
        note = ""
        if not m["crc"]:
            note = "no CRC -> can never match"
            bad += 1
        elif m["crc"] in seen:
            note = f"duplicate of {seen[m['crc']]}"
            bad += 1
        else:
            seen[m["crc"]] = name
        print(f"{name:38s} v{m['ver']}  {m['w']}x{m['h']:<6d} 0x{m['flags']:03x} "
              f"0x{m['crc']:08x}  {note}")

    if args.rsh_dir:
        crcs = rsh_crcs(args.rsh_dir)
        print(f"\ntextures in {args.rsh_dir}: {len(crcs)} unique CRC(s)")
        for crc, names in sorted(crcs.items()):
            hit = crc in seen
            print(f"  0x{crc:08x} {'OK  ' if hit else 'none'}  {', '.join(names)}")
        missing = [n for c, names in crcs.items() if c not in seen for n in names]
        if missing:
            print(f"\n{len(missing)} texture(s) have no normal map yet:")
            for n in missing:
                print(f"  {n}")
    else:
        print(f"\n{len(files)} map(s) checked, {bad} problem(s)")
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
