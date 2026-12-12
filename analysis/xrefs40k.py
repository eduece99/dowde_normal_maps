#!/usr/bin/env python3
"""Find rip-relative xrefs to given RVAs in a PE, map to .pdata functions."""
import struct, sys, json, bisect, re

PE = sys.argv[1] if len(sys.argv) > 1 else "W40k.exe"
data = open(PE, "rb").read()
BASE = struct.unpack_from("<Q", data, struct.unpack_from("<I", data, 0x3C)[0] + 24 + 24)[0]

pe_off = struct.unpack_from("<I", data, 0x3C)[0]
coff = pe_off + 4
nsec = struct.unpack_from("<H", data, coff + 2)[0]
opt = struct.unpack_from("<H", data, coff + 16)[0]
so = coff + 20 + opt
secs = []
for i in range(nsec):
    o = so + i * 40
    name = data[o:o+8].rstrip(b"\0").decode()
    vs, va, rs, ro = struct.unpack_from("<IIII", data, o + 8)
    secs.append((name, va, vs, ro, rs))

def off_of(rva):
    for n, va, vs, ro, rs in secs:
        if va <= rva < va + max(vs, rs):
            return ro + (rva - va)
    return None

# strings: rva -> text
S = {}
for n, va, vs, ro, rs in secs:
    if n in (".rdata", ".data"):
        blob = data[ro:ro+rs]
        for m in re.finditer(rb"[\x20-\x7e]{5,}", blob):
            S[va + m.start()] = m.group().decode()

# .pdata
s = next(x for x in secs if x[0] == ".pdata")
F = []
for i in range(s[4] // 12):
    b, e, u = struct.unpack_from("<III", data, s[3] + i * 12)
    if b == 0: break
    F.append((b, e))
F.sort()

def func(rva):
    i = bisect.bisect_right(F, (rva, 1 << 32)) - 1
    return F[i] if i >= 0 and F[i][0] <= rva < F[i][1] else None

tx = next(x for x in secs if x[0] == ".text")
blob = data[tx[3]:tx[3]+tx[2]]

def xrefs(target_rva):
    hits = []
    tb = struct.pack("<I", target_rva)
    pos = 0
    while True:
        i = blob.find(tb, pos)
        if i < 0: break
        v = struct.unpack_from("<i", blob, i)[0]
        end_rva = tx[1] + i + 4
        if end_rva + v == target_rva:
            hits.append(end_rva - 4)
        pos = i + 1
    return hits

if __name__ == "__main__":
    targets = {}
    for rva, t in S.items():
        if "Log file for all precached shared shader files" in t:
            targets["usage_log_header"] = rva
        if "SHADER USAGE -- Loading shared shader" in t:
            targets["usage_load_fmt"] = rva
        if "Shared Shader Usage Log" in t:
            targets["usage_log_title"] = rva
        if "Unable to load shader" in t:
            targets["mesh_shader_err"] = rva
    for k, rva in targets.items():
        xs = xrefs(rva)
        print(f"{k} @{rva:#x}: {len(xs)} xref(s)")
        for h in xs:
            f = func(h)
            print(f"   instr ~{h:#x} func {f[0]:#x}-{f[1]:#x}" if f else f"   instr ~{h:#x} (no pdata)")
    json.dump({k: v for k, v in targets.items()}, open("w40k_shader_strings.json", "w"))
