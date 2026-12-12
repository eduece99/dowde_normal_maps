#!/usr/bin/env python3
"""Extract textures from Relic Chunky .rsh/.rtx/.whm/.wtp files to DDS (and/or PNG/TGA).

Supports DXT1/DXT3/DXT5 and uncompressed BGRA8 (common in WTP team-colour textures).
Extracts mip 0 by default.

Usage:
  python3 tools/extract_textures.py chaos_bike.rsh outdir
  python3 tools/extract_textures.py chaos_bike.rsh outdir --png
  python3 tools/extract_textures.py *.wtp outdir --tga
  python3 tools/extract_textures.py some.rtx outdir --dds --png
"""
import argparse
import os
import struct
import sys

import prep_normalmap as p


def dds_header(w, h, fourcc, linear_size, fmt):
    # 4 (magic) + 4 (dwSize) + 124 (header) = 128
    hdr = bytearray(b"DDS ")
    hdr += struct.pack("<I", 124)  # dwSize
    hdr += struct.pack("<IIIIII", 0x00081007, h, w, linear_size, 0, 1)  # flags,height,width,pitch,depth,mipcount
    hdr += b"\x00" * 44  # dwReserved1[11]
    if fmt == 'BGRA8':
        # DDS_PIXELFORMAT: size, flags, fourcc, bitcount, R,G,B,A masks
        hdr += struct.pack("<II4sIIIII", 32, 0x41, b"\x00\x00\x00\x00", 32,
                           0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
    else:
        hdr += struct.pack("<II4sIIIII", 32, 0x4, fourcc.encode('latin1'), 0,
                           0, 0, 0, 0)
    # caps, caps2, caps3, caps4, reserved2
    hdr += struct.pack("<IIIII", 0x1000, 0, 0, 0, 0)
    assert len(hdr) == 128, len(hdr)
    return bytes(hdr)


def safe_name(s: str) -> str:
    s = s.split('/')[-1].split('\\')[-1]
    out = []
    for ch in s:
        out.append(ch if ch.isalnum() or ch in '._- ' else '_')
    name = ''.join(out).strip().strip('.')
    return name or 'texture'


def extract_file(path, outdir, want_dds=True, want_png=False, want_tga=False, tex_name=None):
    base = os.path.splitext(os.path.basename(path))[0]
    textures = p._chunky_textures(path)
    if tex_name:
        textures = [t for t in textures if t[0].split('/')[-1] == tex_name or t[0] == tex_name]
    if not textures:
        print(f"SKIP {path}: no supported textures")
        return []

    made = []
    used = {}
    for tname, w, h, fmtname, block, data, is_dxt in textures:
        leaf = safe_name(tname)
        key = leaf.lower()
        used[key] = used.get(key, 0) + 1
        suffix = f"__{used[key]}" if used[key] > 1 else ""
        stem = f"{base}__{leaf}{suffix}"

        if is_dxt:
            mip0 = p._crc_mip0.__code__  # not used; compute mip0 size
            mip0_size = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * block
            payload = data[:mip0_size]
            fourcc = fmtname
            linear = mip0_size
        else:
            mip0_size = w * h * 4
            payload = data[:mip0_size]
            fourcc = 'BGRA8'
            linear = mip0_size

        dds_path = os.path.join(outdir, stem + '.dds')
        if want_dds or want_png or want_tga:
            dds_bytes = dds_header(w, h, fourcc, linear, fmtname) + payload
            with open(dds_path, 'wb') as f:
                f.write(dds_bytes)
            if want_dds:
                made.append(dds_path)
                print(f"  -> {dds_path}  ({w}x{h} {fmtname})")
            # For png/tga conversion, use Pillow if available
            if want_png or want_tga:
                try:
                    from PIL import Image
                    # BGRA8 DDS payload is already BGRA; DXT DDS handled by Pillow
                    im = Image.open(dds_path)
                    # keep alpha for tga/png
                    if want_png:
                        png_path = os.path.join(outdir, stem + '.png')
                        im.save(png_path)
                        made.append(png_path)
                        print(f"  -> {png_path}")
                    if want_tga:
                        tga_path = os.path.join(outdir, stem + '.tga')
                        im.save(tga_path)
                        made.append(tga_path)
                        print(f"  -> {tga_path}")
                except Exception as e:
                    print(f"  WARN convert {dds_path}: {e}")
            if not want_dds:
                try:
                    os.remove(dds_path)
                except OSError:
                    pass
        else:
            print(f"  {stem} ({w}x{h} {fmtname})")
    return made


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('inputs', nargs='+', help='Input .rsh/.rtx/.whm/.wtp file(s) or globs')
    ap.add_argument('outdir', help='Output directory')
    ap.add_argument('--png', action='store_true', help='Also write PNG')
    ap.add_argument('--tga', action='store_true', help='Also write TGA')
    ap.add_argument('--dds', action='store_true', help='Write DDS (default if no format specified)')
    ap.add_argument('--no-dds', action='store_true', help='Do not keep DDS when also writing png/tga')
    ap.add_argument('--tex', help='Only extract TXTR with this leaf name')
    args = ap.parse_args()

    want_png = args.png
    want_tga = args.tga
    want_dds = args.dds or (not want_png and not want_tga)
    if args.no_dds:
        want_dds = False
    if not (want_dds or want_png or want_tga):
        want_dds = True

    os.makedirs(args.outdir, exist_ok=True)

    files = []
    for inp in args.inputs:
        m = glob(inp)
        if m:
            files.extend(sorted(m))
        else:
            files.append(inp)
    # de-dup
    seen = set(); uniq=[]
    for f in files:
        if f not in seen: seen.add(f); uniq.append(f)
    files = uniq

    rc = 0
    for path in files:
        if not os.path.isfile(path):
            print(f"MISS {path}")
            rc = 2
            continue
        print(f"{path}:")
        try:
            extract_file(path, args.outdir, want_dds=want_dds, want_png=want_png, want_tga=want_tga, tex_name=args.tex)
        except Exception as e:
            print(f"ERR  {path}: {e}")
            rc = 1
    return rc


def glob(pat):
    import glob as _glob
    return _glob.glob(pat)


if __name__ == '__main__':
    raise SystemExit(main())
