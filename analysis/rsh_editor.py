#!/usr/bin/env python3
"""Parse and re-serialize a DoW .rsh (Relic Chunky) shared-shader file.

Supports reading the SHDR/INFO/CHAN structure and modifying channel texture
references, then writing a new .rsh.  Usage:

    python3 rsh_editor.py <input.rsh> <output.rsh> <chan_index> <new_texture_path>

Example:
    python3 rsh_editor.py in.rsh out.rsh 3 art/ebps/races/tau/texture_share/tau_mounted_knarloc_weapons_normal
"""
import struct, sys, os

MAGIC = b"Relic Chunky\r\n\x1a\x00"

# ---------- parsing ----------

def parse_chunky(buf):
    """Return (header_bytes, list_of_top_level_chunks). Each chunk is a dict:
       {type, code, ver, name, payload (bytes), children (list or None)}"""
    assert buf.startswith(MAGIC), "not a Relic Chunky file"
    # header = 16 magic + 4 version + 4 extraVersion = 24 bytes; chunks at 0x18
    off = 0x18
    end = len(buf)
    chunks, _ = parse_chunks(buf, off, end)
    return buf[:0x18], chunks

def parse_chunks(buf, off, end):
    chunks = []
    while off + 20 <= end:
        ctype = buf[off:off+4]
        code = buf[off+4:off+8]
        ver = struct.unpack_from("<I", buf, off+8)[0]
        ln = struct.unpack_from("<I", buf, off+12)[0]
        nl = struct.unpack_from("<I", buf, off+16)[0]
        if ctype not in (b"DATA", b"FOLD"):
            break
        if off + 20 + nl + ln > end + 1:
            break
        name = buf[off+20:off+20+nl].rstrip(b"\x00").decode("latin1")
        data_start = off + 20 + nl
        payload = buf[data_start:data_start+ln]
        node = {"type": ctype, "code": code, "ver": ver, "name": name,
                "payload": payload, "children": None}
        if ctype == b"FOLD":
            node["children"], _ = parse_chunks(buf, data_start, data_start + ln)
        chunks.append(node)
        off = data_start + ln
    return chunks, off

# ---------- CHAN helpers ----------

def parse_chan(payload):
    """Decode a CHAN payload into a dict."""
    off = 0
    idx = struct.unpack_from("<I", payload, off)[0]; off += 4
    hasTex = struct.unpack_from("<I", payload, off)[0]; off += 4
    marker = struct.unpack_from("<I", payload, off)[0]; off += 4
    slen = struct.unpack_from("<I", payload, off)[0]; off += 4
    tex = payload[off:off+slen].rstrip(b"\x00").decode("latin1") if slen > 0 else ""
    off += slen
    # rest: valueA, valueB, then floats
    valueA = struct.unpack_from("<I", payload, off)[0]; off += 4
    valueB = struct.unpack_from("<I", payload, off)[0]; off += 4
    valueC = struct.unpack_from("<I", payload, off)[0]; off += 4
    nfloats = (len(payload) - off) // 4
    floats = list(struct.unpack_from(f"<{nfloats}f", payload, off))
    return {"index": idx, "hasTex": hasTex, "marker": marker, "tex": tex,
            "valueA": valueA, "valueB": valueB, "valueC": valueC, "floats": floats}

def build_chan(ch):
    """Re-serialize a CHAN dict into payload bytes."""
    tex_bytes = ch["tex"].encode("latin1") + b"\x00" if ch["tex"] else b""
    slen = len(tex_bytes)
    # update slen to match
    ch["slen"] = slen
    parts = []
    parts.append(struct.pack("<I", ch["index"]))
    parts.append(struct.pack("<I", 1 if ch["tex"] else 0))  # hasTex
    parts.append(struct.pack("<I", ch["marker"] & 0xFFFFFFFF))
    parts.append(struct.pack("<I", slen))
    parts.append(tex_bytes)
    parts.append(struct.pack("<I", ch["valueA"]))
    parts.append(struct.pack("<I", ch["valueB"]))
    if "valueC" in ch:
        parts.append(struct.pack("<I", ch["valueC"]))
    parts.append(struct.pack(f"<{len(ch['floats'])}f", *ch["floats"]))
    return b"".join(parts)

# ---------- serialization ----------

def serialize_chunk(node):
    """Serialize a chunk node dict into bytes."""
    if node["type"] == b"DATA":
        payload = node["payload"]
        name_bytes = node["name"].encode("latin1")
        header = node["type"] + node["code"] + struct.pack("<III", node["ver"], len(payload), len(name_bytes))
        return header + name_bytes + payload
    else:  # FOLD
        # serialize children first
        child_bytes = b"".join(serialize_chunk(c) for c in (node["children"] or []))
        node["payload"] = child_bytes  # update payload to match
        name_bytes = node["name"].encode("latin1")
        header = node["type"] + node["code"] + struct.pack("<III", node["ver"], len(child_bytes), len(name_bytes))
        return header + name_bytes + child_bytes

def serialize(header, chunks):
    return header + b"".join(serialize_chunk(c) for c in chunks)

# ---------- main ----------

def main():
    if "--add-texture" in sys.argv:
        # Mode: add a TXTR fold + update CHAN
        # Usage: rsh_editor.py --add-texture <input.rsh> <output.rsh> <src_tex_name> <new_tex_name> <chan_index>
        args = [a for a in sys.argv[1:] if a != "--add-texture"]
        if len(args) < 5:
            print("Usage: rsh_editor.py --add-texture <input.rsh> <output.rsh> <src_tex_name> <new_tex_name> <chan_index>")
            print("  src_tex_name: existing texture to clone (e.g. tau_mounted_knarloc_weapons)")
            print("  new_tex_name: new texture name (e.g. tau_mounted_knarloc_weapons_normal)")
            print("  chan_index: which channel to point at new texture (e.g. 3)")
            sys.exit(1)
        inp, outp, src_tex, new_tex, chan_str = args[0], args[1], args[2], args[3], args[4]
        # Optional: --valueA N --valueC N
        va = 1
        vc = None
        if "--valueA" in sys.argv:
            i = sys.argv.index("--valueA")
            va = int(sys.argv[i+1])
        if "--valueC" in sys.argv:
            i = sys.argv.index("--valueC")
            vc = int(sys.argv[i+1])
        add_texture_to_rsh(inp, outp, src_tex, new_tex, valueA=va, valueC=vc)
        # Also update the CHAN
        buf = open(outp, "rb").read()
        header, chunks = parse_chunky(buf)
        modified = False
        for top in chunks:
            if top["type"] != b"FOLD" or top["code"] != b"SHRF":
                continue
            for child in (top["children"] or []):
                if child["type"] != b"FOLD" or child["code"] != b"SHDR":
                    continue
                for ch_node in child["children"]:
                    if ch_node["code"] != b"CHAN":
                        continue
                    ch = parse_chan(ch_node["payload"])
                    if ch["index"] == int(chan_str):
                        ch["tex"] = new_tex
                        ch["hasTex"] = 1
                        ch["marker"] = 0xff000000
                        ch["valueA"] = 1
                        ch_node["payload"] = build_chan(ch)
                        modified = True
                        print(f"  Updated CHAN {chan_str} to reference '{new_tex}'")
        if modified:
            out_bytes = serialize(header, chunks)
            open(outp, "wb").write(out_bytes)
            print(f"Final written: {outp} ({len(out_bytes)} bytes)")
        return

    if len(sys.argv) < 5:
        print("Usage: rsh_editor.py <input.rsh> <output.rsh> <chan_index> <new_texture_path>")
        print("  chan_index: 0-5 (which channel to modify)")
        print("  new_texture_path: e.g. art/ebps/races/tau/texture_share/tau_mounted_knarloc_weapons_normal")
        print("")
        print("Or: rsh_editor.py --add-texture <input.rsh> <output.rsh> <src_tex> <new_tex> <chan_index>")
        sys.exit(1)

    inp, outp, chan_idx_str, new_tex = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
    chan_idx = int(chan_idx_str)

    buf = open(inp, "rb").read()
    header, chunks = parse_chunky(buf)

    # Find SHDR fold(s)
    modified = False
    for top in chunks:
        if top["type"] != b"FOLD" or top["code"] != b"SHRF":
            continue
        for child in (top["children"] or []):
            if child["type"] != b"FOLD" or child["code"] != b"SHDR":
                continue
            # Find INFO and CHANs
            chans = [c for c in child["children"] if c["code"] == b"CHAN"]
            # Find the target channel
            for ch_node in chans:
                ch = parse_chan(ch_node["payload"])
                if ch["index"] == chan_idx:
                    print(f"Found CHAN {chan_idx}: hasTex={ch['hasTex']}, tex='{ch['tex']}'")
                    # Modify: set texture path, hasTex=1, marker=0xff000000
                    ch["tex"] = new_tex
                    ch["hasTex"] = 1
                    ch["marker"] = 0xff000000
                    ch["valueA"] = 1
                    new_payload = build_chan(ch)
                    ch_node["payload"] = new_payload
                    modified = True
                    print(f"  -> changed to tex='{new_tex}', new payload size={len(new_payload)}")
                    break
            if modified:
                break
        if modified:
            break

    if not modified:
        print(f"ERROR: channel {chan_idx} not found in {inp}")
        sys.exit(1)

    # Re-serialize
    out_bytes = serialize(header, chunks)
    open(outp, "wb").write(out_bytes)
    print(f"Written: {outp} ({len(out_bytes)} bytes)")

    # Verify by re-parsing
    h2, c2 = parse_chunky(out_bytes)
    for top in c2:
        if top["code"] != b"SHRF":
            continue
        for child in (top["children"] or []):
            if child["code"] != b"SHDR":
                continue
            for ch_node in child["children"]:
                if ch_node["code"] == b"CHAN":
                    ch = parse_chan(ch_node["payload"])
                    if ch["index"] == chan_idx:
                        print(f"VERIFY: CHAN {chan_idx} tex='{ch['tex']}' hasTex={ch['hasTex']}")



# ---------- TXTR helpers ----------

def find_txtr_fold(shrf_children, name):
    """Find a TXTR fold by name in SHRF's children."""
    for c in shrf_children:
        if c["code"] == b"TXTR" and c["name"] == name:
            return c
    return None

def clone_txtr(txtr_node, new_name):
    """Deep-clone a TXTR fold node, renaming it to new_name."""
    import copy
    clone = copy.deepcopy(txtr_node)
    clone["name"] = new_name
    # Update TXTR fold name
    # Also update any nested name references (TXTR name is the fold name)
    return clone

def add_texture_to_rsh(inp, outp, src_tex_name, new_tex_name, valueA=1, valueC=None):
    """Add a new TXTR fold (cloned from src_tex_name) to the .rsh, named new_tex_name.
    Also updates the CHAN chunk for the first empty channel to reference new_tex_name."""
    buf = open(inp, "rb").read()
    header, chunks = parse_chunky(buf)

    # Find SHRF
    shrf = None
    for c in chunks:
        if c["type"] == b"FOLD" and c["code"] == b"SHRF":
            shrf = c
            break
    if shrf is None:
        print("ERROR: SHRF fold not found")
        sys.exit(1)

    # Find source TXTR to clone
    src_txtr = find_txtr_fold(shrf["children"], src_tex_name)
    if src_txtr is None:
        # Try without exact match - find first TXTR
        for c in shrf["children"]:
            if c["code"] == b"TXTR":
                src_txtr = c
                break
    if src_txtr is None:
        print("ERROR: no source TXTR fold found to clone")
        sys.exit(1)

    print(f"Cloning TXTR '{src_txtr['name']}' -> '{new_tex_name}'")
    new_txtr = clone_txtr(src_txtr, new_tex_name)

    # Insert new TXTR before SHDR fold
    shdr_idx = None
    for i, c in enumerate(shrf["children"]):
        if c["code"] == b"SHDR":
            shdr_idx = i
            break
    if shdr_idx is not None:
        shrf["children"].insert(shdr_idx, new_txtr)
    else:
        shrf["children"].append(new_txtr)

    # Also update CHAN 3 (or first empty channel) to reference new_tex_name
    for child in shrf["children"]:
        if child["code"] != b"SHDR":
            continue
        for ch_node in child["children"]:
            if ch_node["code"] != b"CHAN":
                continue
            ch = parse_chan(ch_node["payload"])
            if ch["index"] == 3 and not ch["tex"]:
                ch["tex"] = new_tex_name
                ch["hasTex"] = 1
                ch["marker"] = 0xff000000
                ch["valueA"] = valueA
                if valueC is not None:
                    ch["valueC"] = valueC
                ch_node["payload"] = build_chan(ch)
                print(f"  Updated CHAN 3 to reference '{new_tex_name}'")

    out_bytes = serialize(header, chunks)
    open(outp, "wb").write(out_bytes)
    print(f"Written: {outp} ({len(out_bytes)} bytes)")

if __name__ == "__main__":
    main()
