#!/usr/bin/env python3
"""Extract mip 0 of every TXTR fold in a Relic Chunky .rsh as DDS/PNG.

Usage:
    python3 rsh_extract.py <file.rsh> <outdir> [--png]

The image INFO payload is (u32 version, u32 width, u32 height, u32 levels)
and ATTR is (u32 bitdepth?, u32 width, u32 height, u32 fmt).  Rather than
trusting the Relic format enum, the pixel format is inferred from the byte
length of the mip chain (DXT1 chains are half the size of DXT5/DXT3).
"""
import os
import struct
import sys

MAGIC = b"Relic Chunky\r\n\x1a\x00"
BLOCK = {b"DXT1": 8, b"DXT3": 16, b"DXT5": 16}


def parse_chunks(buf, off, end):
    out = []
    while off + 20 <= end:
        ctype = buf[off:off + 4]
        code = buf[off + 4:off + 8]
        ver, ln, nl = struct.unpack_from("<III", buf, off + 8)
        if ctype not in (b"DATA", b"FOLD"):
            break
        if off + 20 + nl + ln > end + 1:
            break
        name = buf[off + 20:off + 20 + nl].rstrip(b"\x00").decode("latin1")
        ds = off + 20 + nl
        node = {"type": ctype, "code": code, "ver": ver, "name": name,
                "payload": buf[ds:ds + ln], "children": []}
        if ctype == b"FOLD":
            node["children"] = parse_chunks(buf, ds, ds + ln)
        out.append(node)
        off = ds + ln
    return out


def chain_len(w, h, fourcc):
    bs = BLOCK[fourcc]
    total = 0
    while True:
        total += max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * bs
        if w == 1 and h == 1:
            return total
        w = max(1, w // 2)
        h = max(1, h // 2)


def dds_header(w, h, fourcc, size):
    hdr = bytearray(b"DDS " + struct.pack("<I", 124))
    hdr += struct.pack("<IIIIIII", 0x00081007, h, w, size, 0, 1, 0)
    hdr += b"\x00" * 44
    hdr += struct.pack("<II4sIIIII", 32, 4, fourcc, 0, 0, 0, 0, 0)
    hdr += struct.pack("<IIIII", 0x1000, 0, 0, 0, 0)
    assert len(hdr) == 128, len(hdr)
    return bytes(hdr)


def extract(path, outdir, want_png=False):
    buf = open(path, "rb").read()
    assert buf.startswith(MAGIC)
    top = parse_chunks(buf, 0x18, len(buf))
    base = os.path.splitext(os.path.basename(path))[0]
    made = []
    for shrf in top:
        for node in shrf["children"]:
            if node["code"] != b"TXTR":
                continue
            info = attr = data = None
            for c in node["children"]:
                if c["code"] == b"INFO":
                    info = struct.unpack_from("<IIII", c["payload"], 0)
                elif c["code"] == b"IMAG":
                    for g in c["children"]:
                        if g["code"] == b"ATTR":
                            attr = struct.unpack_from("<IIII", g["payload"], 0)
                        elif g["code"] == b"DATA":
                            data = g["payload"]
            w = h = fmt = None
            if info and info[1] and info[2]:
                w, h, fmt = info[1], info[2], info[3]
            if attr and attr[1] and attr[2]:
                w, h, fmt = attr[1], attr[2], attr[3]
            if not (data and w and h):
                print(f"{node['name']}: w/h unknown info={info} attr={attr}")
                continue
            fourcc = None
            for cand in (b"DXT1", b"DXT5"):
                if len(data) in (chain_len(w, h, cand), chain_len(w, h, cand) + 4):
                    fourcc = cand
                    break
            print(f"{node['name']}: {w}x{h} attr-fmt={fmt} info={info} "
                  f"bytes={len(data)} -> {fourcc.decode() if fourcc else '?'}")
            if not fourcc:
                continue
            bs = BLOCK[fourcc]
            mip0 = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * bs
            off = len(data) - chain_len(w, h, fourcc)  # skip 0/4-byte prefix
            dds = os.path.join(outdir, f"{base}__{node['name'].split('/')[-1]}.dds")
            with open(dds, "wb") as f:
                f.write(dds_header(w, h, fourcc, mip0) + data[off:off + mip0])
            made.append(dds)
            print(f"  -> {dds}")
            if want_png:
                from PIL import Image
                png = dds[:-4] + ".png"
                Image.open(dds).convert("RGB").save(png)
                made.append(png)
                print(f"  -> {png}")
    return made


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    os.makedirs(sys.argv[2], exist_ok=True)
    extract(sys.argv[1], sys.argv[2], "--png" in sys.argv)
