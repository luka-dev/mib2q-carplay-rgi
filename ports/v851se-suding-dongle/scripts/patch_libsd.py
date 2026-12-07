#!/usr/bin/env python3
"""Patch / verify libSdCarplay.so for the CarPlay Virtual Cockpit relay.

The stock function airPlayGetPropertyFromNativeHU (libSdCarplay.so) removes
every display whose index != 0 from the /info advert sent to the iPhone.
That is why the phone never sees the Audi Virtual Cockpit display and never
offers screen stream type 111.

Instruction at file offset 0x4bb2c (verified against firmware 202503140028C):

    0x4bb2c: 02 00 00 0a   beq 0x4bb3c   ; index == 0 -> skip removal

Changing the condition byte at 0x4bb2f from 0x0a (EQ) to 0xea (AL) turns it
into an unconditional branch:

    0x4bb2c: 02 00 00 ea   b   0x4bb3c

The removal is then never executed and the cluster display survives the
/info advert.  This is the ARM equivalent of OMKE's "nostrip" patch.

Usage:
    python3 patch_libsd.py                    # stock/ -> patched/
    python3 patch_libsd.py INPUT OUTPUT
    python3 patch_libsd.py --check FILE       # report state, exit 0/1
"""
import hashlib
import os
import sys

STOCK_MD5 = "9db6ab705e00a82cdbf07ae852458795"
PATCHED_MD5 = "8474cc18822c04e1786d6c8131d6dde5"
OFFSET = 0x4BB2F
EXPECT_INSN = bytes.fromhex("0200000a")
EXPECT_BYTE = 0x0A
NEW_BYTE = 0xEA


def md5(data):
    return hashlib.md5(data).hexdigest()


def state(data):
    if len(data) < OFFSET + 1:
        return "too-short"
    insn = data[OFFSET - 3:OFFSET + 1]
    if data[OFFSET] == NEW_BYTE and insn[:3] == EXPECT_INSN[:3]:
        return "patched"
    if data[OFFSET] == EXPECT_BYTE and insn == EXPECT_INSN:
        return "stock"
    return "unknown"


def main(argv):
    here = os.path.dirname(os.path.abspath(__file__))
    src = os.path.join(here, "stock", "libSdCarplay.so")
    dst = os.path.join(here, "patched", "libSdCarplay.so")

    if len(argv) == 2 and argv[1] == "--check":
        data = open(src, "rb").read()
        print("file:", src)
        print("md5:", md5(data))
        print("state:", state(data))
        return 0 if state(data) in ("stock", "patched") else 1

    if len(argv) == 3:
        src, dst = argv[1], argv[2]
    elif len(argv) != 1:
        print(__doc__)
        return 2

    data = bytearray(open(src, "rb").read())
    st = state(data)
    print("input :", src)
    print("md5   :", md5(data))
    print("state :", st)
    if st == "patched":
        print("already patched; nothing to do")
        return 0
    if st != "stock":
        print("ERROR: unrecognised instruction; refusing to patch", file=sys.stderr)
        return 1
    if data[OFFSET - 3:OFFSET + 1] != EXPECT_INSN:
        print("ERROR: expected 02 00 00 0a at 0x%x, got %s" %
              (OFFSET - 3, data[OFFSET - 3:OFFSET + 1].hex()), file=sys.stderr)
        return 1

    data[OFFSET] = NEW_BYTE
    out = md5(data)
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    open(dst, "wb").write(data)
    print("output:", dst)
    print("md5   :", out, "(expected %s)" % PATCHED_MD5)
    print("bytes :", data[OFFSET - 3:OFFSET + 1].hex())
    if out != PATCHED_MD5:
        print("WARNING: output md5 differs from the known-good patched file",
              file=sys.stderr)
        return 1
    print("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
