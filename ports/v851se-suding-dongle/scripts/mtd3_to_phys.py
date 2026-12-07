#!/usr/bin/env python3
"""Convert a logical Allwinner aw-spinand "sys" dump (simulate-multiplane ON)
into the PHYSICAL layout that xfel writes linearly.

Allwinner simulate multiplane (Tina aw_spinand):
  1 logical block (PEB, 256 KiB) = 2 physical blocks (2 x 128 KiB)
  1 logical page  (4 KiB)        = page k of block A + page k of block B
The logical area starts at physical block 40 (0x500000), which is even, so
logical block N -> physical blocks 40+2N (A) and 41+2N (B).

Default: first 2 KiB of each logical page -> even block (A), second -> odd (B).
--swap inverts that, in case the UART log shows bad EC headers afterwards.

Nothing here touches the device. Output is checked by converting back.

Usage:
  python3 mtd3_to_phys.py IN_logical.bin OUT_phys.bin [--swap]
"""
import argparse
import hashlib
import sys

PHYS_PAGE = 2048
PAGES_PER_BLOCK = 64
PHYS_BLOCK = PHYS_PAGE * PAGES_PER_BLOCK  # 128 KiB
LOG_BLOCK = 2 * PHYS_BLOCK                # 256 KiB


def to_phys(log, swap):
    out = bytearray(len(log))
    for b in range(0, len(log), LOG_BLOCK):
        for k in range(PAGES_PER_BLOCK):
            lp = b + k * 2 * PHYS_PAGE
            h0 = log[lp:lp + PHYS_PAGE]
            h1 = log[lp + PHYS_PAGE:lp + 2 * PHYS_PAGE]
            if swap:
                h0, h1 = h1, h0
            a = b + k * PHYS_PAGE
            out[a:a + PHYS_PAGE] = h0
            out[a + PHYS_BLOCK:a + PHYS_BLOCK + PHYS_PAGE] = h1
    return out


def to_log(phys, swap):
    out = bytearray(len(phys))
    for b in range(0, len(phys), LOG_BLOCK):
        for k in range(PAGES_PER_BLOCK):
            a = b + k * PHYS_PAGE
            h0 = phys[a:a + PHYS_PAGE]
            h1 = phys[a + PHYS_BLOCK:a + PHYS_BLOCK + PHYS_PAGE]
            if swap:
                h0, h1 = h1, h0
            lp = b + k * 2 * PHYS_PAGE
            out[lp:lp + PHYS_PAGE] = h0
            out[lp + PHYS_PAGE:lp + 2 * PHYS_PAGE] = h1
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--swap", action="store_true")
    a = ap.parse_args()

    log = open(a.inp, "rb").read()
    if len(log) % LOG_BLOCK:
        sys.exit(f"size {len(log)} is not a multiple of {LOG_BLOCK}")
    if log[:4] != b"UBI#" or log[2048:2052] != b"UBI!":
        sys.exit("input does not look like a logical UBI dump (EC@0, VID@2048)")

    phys = to_phys(log, a.swap)
    if to_log(phys, a.swap) != log:
        sys.exit("round-trip FAILED, not writing output")

    # Sanity: in physical layout the EC header is at the start of block A and
    # the VID header at the start of block B (or the other way with --swap).
    first, second = (b"UBI!", b"UBI#") if a.swap else (b"UBI#", b"UBI!")
    assert phys[:4] == first and phys[PHYS_BLOCK:PHYS_BLOCK + 4] == second

    open(a.out, "wb").write(phys)
    print(f"blocks: {len(log)//LOG_BLOCK} logical / {len(log)//PHYS_BLOCK} physical")
    print(f"swap={a.swap}")
    print(f"sha256 logical  {hashlib.sha256(log).hexdigest()}")
    print(f"sha256 physical {hashlib.sha256(phys).hexdigest()}")
    print(f"wrote {a.out}")


if __name__ == "__main__":
    main()
