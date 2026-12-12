#!/usr/bin/env python3
"""Parse Relic Chunky files (WHM/WHE), dump chunk tree with names and sizes,
and search payloads for blend-tree tokens."""
import struct, sys, os

MAGIC = b"Relic Chunky\r\n\x1a\x00"

def parse_chunks(buf, off, end, depth, out):
    while off + 20 <= end:
        ctype = buf[off:off+4]          # "DATA" / "FOLD"
        code = buf[off+4:off+8]
        ver = struct.unpack_from("<I", buf, off+8)[0]
        ln = struct.unpack_from("<I", buf, off+12)[0]
        nl = struct.unpack_from("<I", buf, off+16)[0]
        if ctype not in (b"DATA", b"FOLD"): return off
        if off + 20 + nl + ln > end + 1: return off
        name = buf[off+20:off+20+nl].rstrip(b"\x00").decode("latin1")
        data_start = off + 20 + nl
        data_len = ln
        out.append((depth, ctype.decode(), code.decode("latin1"), ver, name, data_start, data_len))
        if ctype == b"FOLD":
            parse_chunks(buf, data_start, data_start + data_len, depth+1, out)
        off = data_start + data_len
    return off

def walk(path):
    buf = open(path, "rb").read()
    if not buf.startswith(MAGIC):
        return None
    # header: 16-byte magic + version(4) + extraVersion(4); chunks start at 0x18
    chunks = []
    parse_chunks(buf, 0x18, len(buf), 0, chunks)
    return buf, chunks

TOKENS = [b"mult", b"add", b"selecta", b"selectb", b"alphacombine", b"dot3",
          b"texture_", b"light:", b"colour:", b"lookup", b"reflectednormal",
          b"spheremap", b"tfactor", b"constant", b"specular", b"diffuse",
          b"invert", b"blend", b"mult4x", b"muladd", b"normal"]

def scan_tokens(buf, start, ln):
    blob = buf[start:start+ln]
    found = {}
    for t in TOKENS:
        c = blob.count(t)
        if c: found[t.decode()] = c
    return found

if __name__ == "__main__":
    path = sys.argv[1]
    r = walk(path)
    if not r:
        print("not chunky"); sys.exit(1)
    buf, chunks = r
    print(f"chunks: {len(chunks)}")
    for d, t, c, v, n, ds, dl in chunks:
        print(f"{'  '*d}{t} {c} v{v} '{n}'  @{ds:#x} len {dl}")
        if t == "DATA" and dl < 4096 and dl > 0:
            toks = scan_tokens(buf, ds, dl)
            if toks:
                print(f"{'  '*d}   TOKENS: {toks}")
