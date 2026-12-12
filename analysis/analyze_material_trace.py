#!/usr/bin/env python3
"""Analyse the material-signature trace produced by proxy_winmm.c (v3).

The proxy logs one block per *distinct* D3D9 fixed-function material state seen
at a draw call.  This script answers the questions a DOTPRODUCT3 normal-map
injection needs:

  * which texture stages are DISABLEd at draw time (a DISABLEd stage is a
    candidate host for the dot3 stage),
  * how many textures a material actually uses,
  * which TCI modes (texcoord generation) are in play,
  * whether D3DTA_TEMP / ARG0 / RESULTARG are already occupied,
  * what texture formats and sizes the engine binds,
  * how often each signature is drawn (so effort goes to the common cases).

Usage:  analyze_material_trace.py proxy_winmm_loaded.txt [--top N]
"""
import re
import sys
import collections

SIG_RE = re.compile(r"^===== MATERIAL SIGNATURE #(-?\d+)\s+hash=(\w+)\s+draws_so_far=(\d+)", re.M)
ST_RE = re.compile(
    r"^st(?P<st>\d) : C=(?P<cop>\S+?)\((?P<c1>[^,]+),(?P<c2>[^)]*)\)"
    r" A=(?P<aop>\S+?)\((?P<a1>[^,]+),(?P<a2>[^)]*)\)"
    r"(?: ARG0\(c=(?P<a0c>[^,]+),a=(?P<a0a>[^)]+)\) RES=(?P<res>\S+))?"
    r" TCI=0x(?P<tci>\w+) TTF=(?P<ttf>\d+) CONST=(?P<const>\w+)")


def parse(path):
    text = open(path, errors="replace").read()
    blocks = []
    positions = [(m.start(), m) for m in SIG_RE.finditer(text)]
    for idx, (pos, m) in enumerate(positions):
        end = positions[idx + 1][0] if idx + 1 < len(positions) else len(text)
        body = text[pos:end]
        stages = {}
        for line in body.splitlines():
            sm = ST_RE.match(line.strip())
            if sm:
                g = sm.groupdict()
                stages[int(g["st"])] = dict(
                    cop=g["cop"], c1=g["c1"], c2=g["c2"],
                    aop=g["aop"], a1=g["a1"], a2=g["a2"],
                    arg0=(g["a0c"], g["a0a"]) if g["a0c"] else None,
                    res=g["res"],
                    tci=g["tci"], ttf=g["ttf"], const=g["const"])
        texline = next((l for l in body.splitlines() if l.startswith("tex :")), "")
        textures = dict(re.findall(r"s(\d)=(\S+)", texline))
        blocks.append(dict(id=int(m.group(1)), sig=m.group(2),
                           draws=int(m.group(3)), stages=stages, tex=textures))
    return blocks


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    path = sys.argv[1]
    topn = 25
    if "--top" in sys.argv:
        topn = int(sys.argv[sys.argv.index("--top") + 1])

    blocks = parse(path)
    print(f"signatures parsed: {len(blocks)}")

    # frequency of each signature (the trace also has SIGUSAGE lines, but the
    # per-block "draws_so_far" ordering plus the count in SIGUSAGE is enough)
    counts = collections.Counter()
    for line in open(path, errors="replace"):
        if "SIGUSAGE" in line:
            for k, v in re.findall(r"#(-?\d+)=(\d+)", line):
                counts[int(k)] = max(counts[int(k)], int(v))

    by_id = {b["id"]: b for b in blocks}
    print(f"SIGUSAGE ids: {len(counts)}")

    print("\n--- stage usage at draw time (what fraction of signatures) ---")
    for st in range(8):
        ops = collections.Counter()
        for b in blocks:
            s = b["stages"].get(st)
            ops[s["cop"] if s else "absent"] += 1
        total = len(blocks) or 1
        print(f"stage {st}: " + ", ".join(
            f"{k}={v} ({100*v/total:.0f}%)" for k, v in ops.most_common(6)))

    print("\n--- DISABLEd-stage histogram (how many free stages per signature) ---")
    hist = collections.Counter()
    for b in blocks:
        n = sum(1 for st in range(8)
                if (b["stages"].get(st) or {}).get("cop") == "DISABLE")
        hist[n] += 1
    for k in sorted(hist):
        print(f"  {k} disabled stages: {hist[k]} signatures")

    print("\n--- which stage is the *first* DISABLEd one ---")
    first = collections.Counter()
    for b in blocks:
        for st in range(8):
            if (b["stages"].get(st) or {}).get("cop") == "DISABLE":
                first[st] += 1
                break
        else:
            first["none"] += 1
    print("  " + ", ".join(f"{k}:{v}" for k, v in first.most_common()))

    print("\n--- TCI (texcoord index, high word = TCI mode) per stage ---")
    for st in range(8):
        c = collections.Counter()
        for b in blocks:
            s = b["stages"].get(st)
            if s:
                c[s["tci"]] += 1
        if c:
            print(f"stage {st}: " + ", ".join(f"{k}={v}" for k, v in c.most_common(5)))

    print("\n--- TEMP / ARG0 / RESULTARG occupancy ---")
    uses_temp = sum(1 for b in blocks for s in b["stages"].values()
                    if "TEMP" in (s["c1"], s["c2"], s["a1"], s["a2"]))
    uses_arg0 = sum(1 for b in blocks if any(s["arg0"] for s in b["stages"].values()))
    uses_res = collections.Counter(s["res"] for b in blocks for s in b["stages"].values()
                                   if s["res"] or s["arg0"])
    print(f"  signatures referencing D3DTA_TEMP: {uses_temp}")
    print(f"  signatures using COLORARG0/ALPHAARG0: {uses_arg0}")
    print(f"  RESULTARG values: {dict(uses_res)}")

    print("\n--- texture formats / sizes (from TEXNEW lines) ---")
    fmts = collections.Counter()
    for line in open(path, errors="replace"):
        m = re.search(r"TEXNEW #\d+ \S+ type=(-?\d+) (\S+) (\d+)x(\d+) levels=(\d+)", line)
        if m:
            fmts[(m.group(2), m.group(3), m.group(4))] += 1
    for k, v in fmts.most_common(20):
        print(f"  {k[0]:<10} {k[1]}x{k[2]:<5} {v} textures")

    print(f"\n--- most-drawn signatures (top {topn}) ---")
    for sid, cnt in counts.most_common(topn):
        b = by_id.get(sid)
        if not b:
            print(f"  #{sid}: {cnt} draws (block not captured)")
            continue
        st = b["stages"]
        ops = " ".join(f"s{s}={st[s]['cop']}" for s in sorted(st) if st[s]['cop'] != "DISABLE")
        ntex = sum(1 for v in b["tex"].values() if v != "-")
        print(f"  #{sid}: {cnt:7d} draws  textures={ntex}  {ops}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
