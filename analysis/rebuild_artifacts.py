#!/usr/bin/env python3
"""Regenerate the derived analysis artifacts for Dawn of War: Definitive Edition.

Produces (in this directory):
  w40k_disasm.txt   - full objdump -d of W40k.exe (~173 MB, ~5.5M lines)
  w40k_targets.npy  - uint32 array; for every 4-byte window in .text the
                      RIP-relative target RVA (index = window RVA - 0x1000).
                      Used by fast xref scans, e.g.:

                        import numpy as np
                        t = np.load("w40k_targets.npy")
                        idx = np.nonzero(t == np.uint32(0x132c1f0))[0]
                        print([hex(0x1000 + int(i)) for i in idx])

Usage:  python3 rebuild_artifacts.py
Run time: ~1-2 min (objdump dominates).
"""
import struct
import subprocess
import sys
import os

import numpy as np

GAME = "/home/edmund/.local/share/Steam/steamapps/common/Dawn of War Definitive Edition"
EXE = os.path.join(GAME, "W40k.exe")
HERE = os.path.dirname(os.path.abspath(__file__))

# .text section (from objdump -h of W40k.exe)
TX_FILE_OFF, TX_RVA, TX_LEN = 0x400, 0x1000, 0x1320C54


def build_targets(data: bytes) -> np.ndarray:
    """target_rva[i] = (tx_rva + i + 4) + signed_disp32 at window i."""
    arr = np.frombuffer(data[TX_FILE_OFF : TX_FILE_OFF + TX_LEN], dtype=np.uint8)
    n = len(arr) - 4
    b0 = arr[0:n].astype(np.uint32)
    b1 = arr[1 : n + 1].astype(np.uint32)
    b2 = arr[2 : n + 2].astype(np.uint32)
    b3 = arr[3 : n + 3].astype(np.uint32)
    val = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)
    del b0, b1, b2, b3
    disp = np.where(val >= 0x80000000, val.astype(np.int64) - (1 << 32), val.astype(np.int64))
    del val
    end_rva = (np.arange(n, dtype=np.uint32) + 4 + TX_RVA).astype(np.uint32)
    return (end_rva.astype(np.int64) + disp).astype(np.uint32)


def main() -> None:
    out_disasm = os.path.join(HERE, "w40k_disasm.txt")
    out_targets = os.path.join(HERE, "w40k_targets.npy")

    print("objdump -d W40k.exe ->", out_disasm)
    with open(out_disasm, "w") as f:
        subprocess.run(["objdump", "-d", "--no-show-raw-insn", EXE], stdout=f, check=True)

    print("building rip-relative target array ->", out_targets)
    data = open(EXE, "rb").read()
    np.save(out_targets, build_targets(data))

    print("done.")


if __name__ == "__main__":
    sys.exit(main())
