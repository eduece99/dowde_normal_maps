#!/usr/bin/env python3
"""Convert an image (TGA/PNG/DDS/BMP/JPG) into the raw texel file that the
proxy winmm.dll normal-map loader reads.

Output format (little endian):
    char[4]  magic   = "NMAP"
    uint32   version = 2
    uint32   width
    uint32   height
    uint32   format  = 1  (BGRA8, one 32-bit texel per pixel, top-left origin)
    uint32   flags   = bit0: V flipped, bit1: G flipped
    uint32   diffuse_crc   <- CRCs of the diffuse this map belongs to
    uint32   reserved = 0
    uint8    pixels[width * height * 4]   (B, G, R, A order)

The diffuse_crc is the zlib CRC-32 of mip 0 of the texture it was authored
for, in exactly the layout the DLL hashes (one row per block row, no padding).
The DLL reads it from the header and applies the map whenever that diffuse is
bound, so dropping the file into <game>/normalmaps is enough: no config line
and no hash list.

Compute it from the matching diffuse with --rsh/--rtx (a Relic Chunky texture)
or --dds, or pass it in directly with --crc.  Omit it and the file is written
with crc 0, which the DLL will not match on its own.

Usage:
    python3 prep_normalmap.py INPUT OUTPUT.nmap --rsh chaos_bike.rsh
    python3 prep_normalmap.py INPUT OUTPUT.nmap --rsh chaos_bike.rsh --tex chaos_bike
    python3 prep_normalmap.py INPUT OUTPUT.nmap --dds chaos_bike.dds
    python3 prep_normalmap.py INPUT OUTPUT.nmap --crc 0x94bc4633
    python3 prep_normalmap.py INPUT OUTPUT.nmap [--flip-v] [--flip-g] [--preview OUT.png]
"""
import argparse
import os
import struct
import sys
import zlib

try:
    from PIL import Image
except ImportError:
    sys.exit("Pillow is required: python3 -m pip install Pillow")

DDS_MAGIC = b"DDS "
CHUNKY_MAGIC = b"Relic Chunky\r\n\x1a\x00"
DXT_BLOCK = {b"DXT1": 8, b"DXT3": 16, b"DXT5": 16}


# --------------------------------------------------------------- diffuse CRC

def _chain_len(w, h, block):
    total = 0
    while True:
        total += max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * block
        if w == 1 and h == 1:
            break
        w, h = max(1, w // 2), max(1, h // 2)
    return total


def _crc_mip0(data, w, h, block):
    mip0 = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * block
    if len(data) < mip0:
        raise ValueError(f"payload is {len(data)} bytes, need {mip0} for mip 0")
    return zlib.crc32(data[:mip0]) & 0xFFFFFFFF


def crc_from_dds(path):
    with open(path, "rb") as f:
        head = f.read(128)
        if len(head) < 128 or head[:4] != DDS_MAGIC:
            raise ValueError(f"{path}: not a DDS file")
        h = struct.unpack_from("<I", head, 12)[0]
        w = struct.unpack_from("<I", head, 16)[0]
        pfflags = struct.unpack_from("<I", head, 80)[0]
        fourcc = head[84:88]
        if pfflags & 0x4:
            if fourcc not in DXT_BLOCK:
                raise ValueError(f"{path}: unsupported DDS fourcc {fourcc!r}")
            block = DXT_BLOCK[fourcc]
        else:
            bitcount = struct.unpack_from("<I", head, 88)[0]
            block = None
            if bitcount != 32:
                raise ValueError(f"{path}: unsupported uncompressed {bitcount}bpp")
        data = f.read()
    if block is None:
        mip0 = w * h * 4
        if len(data) < mip0:
            raise ValueError(f"{path}: truncated pixel data")
        return zlib.crc32(data[:mip0]) & 0xFFFFFFFF
    return _crc_mip0(data, w, h, block)


def _parse_chunks(buf, off, end):
    """Minimal Relic Chunky reader (same layout as rsh_extract.py)."""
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
                "payload": buf[ds:ds + ln] if ctype == b"DATA" else b"",
                "children": []}
        if ctype == b"FOLD":
            node["children"] = _parse_chunks(buf, ds, ds + ln)
        out.append(node)
        off = ds + ln
    return out


def _walk(nodes):
    for n in nodes:
        yield n
        yield from _walk(n.get("children", []))


def _chunky_textures(path):
    with open(path, "rb") as f:
        buf = f.read()
    if not buf.startswith(CHUNKY_MAGIC):
        raise ValueError(f"{path}: not a Relic Chunky file")
    found = []
    seen_data = set()
    for node in _walk(_parse_chunks(buf, 0x18, len(buf))):
        # TXTR/FOLD containers (rsh/rtx/whm): IMAG is a child holding ATTR/DATA.
        # WTP team-colour textures store IMAG directly (often under TPAT) with
        # ATTR/DATA as its children. Prefer the TXTR name when present.
        imag_nodes = []
        if node["code"] == b"TXTR":
            for c in node["children"]:
                if c["code"] == b"IMAG":
                    imag_nodes.append((node["name"] or c["name"], c))
        elif node["code"] == b"IMAG":
            # skip if this IMAG is also a TXTR child (walker will visit it);
            # we detect that by only taking IMAGs that have ATTR/DATA directly
            # and were not emitted via a TXTR parent by deduping on payload id.
            imag_nodes.append((node["name"], node))
        else:
            continue
        for tname, imag in imag_nodes:
            attr = data = None
            for g in imag["children"]:
                if g["code"] == b"ATTR":
                    attr = struct.unpack_from("<IIII", g["payload"], 0)
                elif g["code"] == b"DATA":
                    data = g["payload"]
            if not (attr and data):
                continue
            key = (id(data), len(data))
            if key in seen_data:
                continue
            w, h = attr[1], attr[2]
            # DXT-compressed
            matched = False
            for fourcc, block in DXT_BLOCK.items():
                if len(data) in (_chain_len(w, h, block),
                                 _chain_len(w, h, block) - 8,
                                 _chain_len(w, h, block) + 4):
                    found.append((tname, w, h, fourcc.decode('latin1'), block, data, True))
                    seen_data.add(key)
                    matched = True
                    break
            if matched:
                continue
            # Uncompressed BGRA8 (common in WTP team-colour textures)
            mip0 = w * h * 4
            if len(data) >= mip0:
                found.append((tname, w, h, 'BGRA8', 0, data, False))
                seen_data.add(key)
    return found


def crc_from_chunky(path, want=None):
    """CRC of mip 0 of the first (or named) TXTR in a .rsh/.rtx/.whm/.wtp file."""
    found = _chunky_textures(path)
    if not found:
        raise ValueError(f"{path}: no supported texture found")
    if want:
        named = [t for t in found if t[0].split("/")[-1] == want or t[0] == want]
        if not named:
            names = ", ".join(t[0].split("/")[-1] for t in found)
            raise ValueError(f"{path}: no texture named {want!r} (have: {names})")
        found = named
    name, w, h, fmtname, block, data, is_dxt = found[0]
    if is_dxt:
        crc = _crc_mip0(data, w, h, block)
    else:
        mip0 = w * h * 4
        crc = zlib.crc32(data[:mip0]) & 0xFFFFFFFF
    print(f"diffuse: {path}::{name.split('/')[-1]}  {w}x{h} ({fmtname}) crc=0x{crc:08x}")
    return crc


def _parse_crc(s: str) -> int:
    s = s.strip()
    try:
        return int(s, 0) & 0xFFFFFFFF
    except ValueError:
        return int(s, 16) & 0xFFFFFFFF


def patch_nmap_crc(src_path: str, dst_path: str, crc: int) -> int:
    with open(src_path, "rb") as f:
        buf = bytearray(f.read())
    if len(buf) < 32 or buf[:4] != b"NMAP":
        raise ValueError(f"{src_path}: not an NMAP file")
    ver, w, h, fmt, flags, old_crc, _reserved = struct.unpack_from("<IIIIIII", buf, 4)
    struct.pack_into("<I", buf, 24, crc & 0xFFFFFFFF)
    with open(dst_path, "wb") as f:
        f.write(buf)
    print(f"patched: {dst_path} ({w}x{h} ver={ver} fmt={fmt} flags=0x{flags:x})")
    print(f"  diffuse_crc: 0x{old_crc:08x} -> 0x{crc & 0xFFFFFFFF:08x}")
    return 0


def _parse_crc_list(s: str):
    # accepts: 0xAAA,0xBBB  or  0xAAA 0xBBB  or repeated values
    parts = [p for p in s.replace(',', ' ').split() if p]
    return [_parse_crc(p) for p in parts]

def _crcs_from_path(path):
    # Extract CRCs from a text file, proxy log, or a directory of texdump_*.dds files.
    import re
    crcs = []
    if os.path.isdir(path):
        for name in os.listdir(path):
            m = re.match(r'texdump_([0-9a-fA-F]{8})_.*\.dds$', name)
            if m:
                crcs.append(int(m.group(1), 16))
        return sorted(set(crcs))
    with open(path, 'r', errors='ignore') as f:
        text = f.read()
    for m in re.finditer(r'(?:texdump_|crc=0x|exp=0x|hash=0x)([0-9a-fA-F]{8})', text):
        crcs.append(int(m.group(1), 16))
    for line in text.splitlines():
        line = line.strip()
        if re.fullmatch(r'0x[0-9a-fA-F]{1,8}|[0-9a-fA-F]{8}', line):
            crcs.append(_parse_crc(line))
    seen = set(); out = []
    for c in crcs:
        if c not in seen:
            seen.add(c); out.append(c)
    return out



def _output_for_crc(base_output: str, crc: int, multi: bool) -> str:
    if not multi:
        return base_output
    root, ext = os.path.splitext(base_output)
    if not ext:
        ext = '.nmap'
    return f"{root}_{crc:08x}{ext}"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input")
    ap.add_argument("output", nargs="?")
    ap.add_argument("--flip-v", action="store_true",
                    help="flip rows vertically (use if the texture looks upside down)")
    ap.add_argument("--flip-g", action="store_true",
                    help="invert the green channel (OpenGL -> DirectX normal convention)")
    ap.add_argument("--preview", metavar="PNG",
                    help="also write a downscaled PNG preview for eyeballing")
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--crc", metavar="0xXXXXXXXX[,0xYYYYYYYY,...]",
                     help="CRC(s) of matching diffuse(s). Comma/space separated for multiple variants; "
                          "when multiple are given, one .nmap is written per CRC (suffix _<crc> added).")
    src.add_argument("--crc-file", metavar="FILE_OR_DIR",
                     help="Read CRCs from a proxy log/text file (parses crc=0x..., exp=0x..., texdump_* names) "
                          "or from a directory of texdump_*.dds files. Writes one .nmap per CRC.")
    src.add_argument("--rsh", metavar="FILE.rsh",
                     help="compute the diffuse CRC from a .rsh/.rtx/.whm/.wtp TXTR (DXT or uncompressed BGRA8)")
    src.add_argument("--dds", metavar="FILE.dds",
                     help="compute the diffuse CRC from a DDS mip 0")
    ap.add_argument("--tex", metavar="NAME",
                    help="with --rsh: which TXTR to use (default: the first)")
    ap.add_argument("--set-crc", metavar="0xXXXXXXXX[,0xYYYYYYYY,...]",
                    help="Patch CRC into an existing .nmap without re-encoding pixels. "
                         "INPUT is the .nmap; OUTPUT optional (in-place when omitted). "
                         "Multiple CRCs write one file per CRC (suffix _<crc> added).")
    ap.add_argument("--set-crc-file", metavar="FILE_OR_DIR",
                    help="Like --set-crc but reads CRCs from a log/text file or a texdump_*.dds directory.")
    args = ap.parse_args()

    if args.set_crc or args.set_crc_file:
        crcs = _parse_crc_list(args.set_crc) if args.set_crc else _crcs_from_path(args.set_crc_file)
        if not crcs:
            ap.error("--set-crc/--set-crc-file needs at least one CRC")
        if len(crcs) == 1:
            dst = args.output or args.input
            return patch_nmap_crc(args.input, dst, crcs[0])
        # multiple: write copies
        base = args.output or args.input
        for crc in crcs:
            dst = _output_for_crc(base, crc, True)
            patch_nmap_crc(args.input, dst, crc)
        return 0

    if not args.output:
        ap.error("output is required unless --set-crc is used")

    im = Image.open(args.input)
    im.load()
    print(f"input : {args.input} ({im.size[0]}x{im.size[1]} {im.mode})")

    if args.crc:
        crcs = _parse_crc_list(args.crc)
    elif args.crc_file:
        crcs = _crcs_from_path(args.crc_file)
        if not crcs:
            ap.error(f"no CRCs found in {args.crc_file}")
        print(f"crcs: {', '.join(f'0x{c:08x}' for c in crcs)} (from {args.crc_file})")
    elif args.rsh:
        crcs = [crc_from_chunky(args.rsh, args.tex)]
    elif args.dds:
        crcs = [crc_from_dds(args.dds)]
    else:
        crcs = [0]

    rgba = im.convert("RGBA")
    if args.flip_v:
        rgba = rgba.transpose(Image.FLIP_TOP_BOTTOM)
    # Image.split() returns the bands by *position*, i.e. (R, G, B, A).
    r, g, b, a = rgba.split()
    if args.flip_g:
        g = g.point(lambda v: 255 - v)

    w, h = rgba.size
    # D3DFMT_A8R8G8B8 in memory (little endian) is B,G,R,A, so the payload
    # must be byte0=blue(Z), byte1=green(Y), byte2=red(X), byte3=alpha.
    # Merge reuses the "RGBA" mode names positionally, so passing
    # (b, g, r, a) here really writes B,G,R,A into the output bytes.
    bgra = Image.merge("RGBA", (b, g, r, a))
    payload = bgra.tobytes()

    flags = (1 if args.flip_v else 0) | (2 if args.flip_g else 0)
    multi = len(crcs) > 1
    for crc in crcs:
        out_path = _output_for_crc(args.output, crc, multi)
        header = b"NMAP" + struct.pack("<IIIIIII", 2, w, h, 1, flags, crc & 0xFFFFFFFF, 0)
        with open(out_path, "wb") as f:
            f.write(header)
            f.write(payload)
        print(f"output: {out_path} ({w}x{h}, {len(payload)} bytes payload, "
              f"flags=0x{flags:x}, diffuse_crc=0x{crc & 0xFFFFFFFF:08x})")
        if not crc:
            print("warning: no diffuse CRC recorded; the DLL cannot auto-match this "
                  "map. Pass --rsh/--dds/--crc/--set-crc.", file=sys.stderr)

    if args.preview:
        rgba.resize((min(w, 256), min(h, 256))).save(args.preview)
        print(f"preview: {args.preview}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
