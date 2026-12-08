#!/usr/bin/env python3
"""Host test of the SI runtime guard's layout detection (ABI 3).

The guard reads the listener connect slot and the FakeConnectJob slot count from
the SI image. The model below is a synthetic image; set SI_STOCK_IMAGES to
name=path pairs separated by ':' to also run the real patcher and the guard on
stock smartphone_integrator binaries.
"""
import ctypes
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

SI = Path(__file__).resolve().parent
ROOT = SI.parents[1]
BASE, RX_END, CAVE, RW, RW_END, HEAP = 0x100000, 0x180000, 0x1C6000, 0x1B0000, 0x1C6000, 0x300000
CTRL_PTR, REG_ARRAY, ROOT_VA, JOB_VT, LISTENER_VT = 0x1C5928, 0x1C3C90, 0x1C5E00, 0x1BF248, 0x1C1220
DISPATCH, EXECUTE, JOB_DELETE = 0x1653C0, 0x128DBC, 0x129050
HEADER_WORDS = 33
READER = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_size_t)


class Snapshot(ctypes.Structure):
    _fields_ = [("controller", ctypes.c_uint32), ("impl", ctypes.c_uint32), ("listener", ctypes.c_uint32)]


class Guard:
    """One private copy of the guard library, so every model starts with clean state."""
    count = 0

    def __init__(self, built, workdir):
        Guard.count += 1
        copy = Path(workdir) / ("guard_%d.so" % Guard.count)
        shutil.copy(built, copy)
        self.lib = ctypes.CDLL(str(copy))
        self.lib.si_guard_candidate.argtypes = [READER, ctypes.c_void_p]
        self.lib.si_guard_ready.argtypes = [READER, ctypes.c_void_p, ctypes.POINTER(Snapshot)]
        self.lib.si_guard_dispatch_offset.restype = ctypes.c_uint32
        self.lib.si_guard_job_slots.restype = ctypes.c_uint32


class Memory:
    def __init__(self):
        self.image = bytearray(0x200000)
        self.heap = bytearray(0x4000)
        self.reader = READER(self.read)

    def region(self, va):
        return (self.image, BASE) if va < HEAP else (self.heap, HEAP)

    def store(self, va, value):
        data, base = self.region(va)
        struct.pack_into("<I", data, va - base, value)

    def read(self, _, va, out, size):
        data, base = self.region(va)
        if va < base or va + size > base + len(data):
            return 0
        ctypes.memmove(out, bytes(data[va - base:va - base + size]), size)
        return 1


def synthetic(dispatch_off, job_slots):
    mem = Memory()
    image = mem.image
    image[0:6] = b"\x7fELF\x01\x01"
    struct.pack_into("<I", image, 28, 0x34)
    struct.pack_into("<HH", image, 42, 32, 3)
    loads = ((BASE, RX_END - BASE, RX_END - BASE, 5), (CAVE, 4096, 4096, 5), (RW, 0x10000, RW_END - RW, 6))
    for i, (va, filesz, memsz, flags) in enumerate(loads):
        struct.pack_into("<8I", image, 0x34 + i * 32, 1, 0, va, va, filesz, memsz, flags, 0x1000)
    code = [0x150000 + 0x100 * i for i in range(22)]
    words = [0x58484953, 3, HEADER_WORDS * 4, 0, CAVE, ROOT_VA, CTRL_PTR, REG_ARRAY, DISPATCH,
             code[0], code[1], JOB_VT, JOB_DELETE] + code[2:22]
    assert len(words) == HEADER_WORDS
    header = struct.pack("<%dI" % HEADER_WORDS, *words)
    words[3] = zlib.crc32(header) & 0xFFFFFFFF
    image[CAVE - BASE:CAVE - BASE + len(header)] = struct.pack("<%dI" % HEADER_WORDS, *words)
    slots = [0x12908C, JOB_DELETE, EXECUTE, 0x13E180, 0x128C58, 0x128B00, 0x128A00, 0x128900][:job_slots]
    for i, slot in enumerate(slots):
        mem.store(JOB_VT + 4 * i, slot)
    call = (0xE5903004, 0xE2842020, 0xE2800004, 0xE594101C, 0xE5933000 | dispatch_off, 0xE12FFF33)
    for i, word in enumerate(call):
        mem.store(EXECUTE + 0x18 + 4 * i, word)
    return mem


def make_live(mem, controller_ptr, registration_array, listener_vtable):
    mem.store(controller_ptr, HEAP)
    mem.store(HEAP + 0xCC4, HEAP + 0x2000)
    mem.store(HEAP + 0x2090, 0)
    mem.store(registration_array + 4, HEAP + 0xD8)
    mem.store(HEAP + 0xDC, listener_vtable)


def run(workdir):
    built = Path(workdir) / "guard.so"
    subprocess.run(["cc", "-std=gnu99", "-Wall", "-Wextra", "-Werror", "-DSI_STAGE2", "-shared", "-fPIC",
                    "-I", str(SI), str(SI / "si_runtime_guard.c"), "-o", str(built)], check=True)
    checks = 0

    def check(value, what):
        nonlocal checks
        if not value:
            raise AssertionError(what)
        checks += 1

    snap = Snapshot()
    # US/ER/JP and CN layouts, plus the bounds of both numbers.
    for dispatch_off, job_slots in ((0x18, 5), (0x10, 6), (0x04, 3), (0x40, 8)):
        guard, mem = Guard(built, workdir), synthetic(dispatch_off, job_slots)
        tag = "off=%#x slots=%d" % (dispatch_off, job_slots)
        check(guard.lib.si_guard_dispatch_offset() == 0 and guard.lib.si_guard_job_slots() == 0, tag + " before")
        check(guard.lib.si_guard_candidate(mem.reader, None) == 1, tag + " candidate")
        check(guard.lib.si_guard_dispatch_offset() == dispatch_off, tag + " offset")
        check(guard.lib.si_guard_job_slots() == job_slots, tag + " slots")
        make_live(mem, CTRL_PTR, REG_ARRAY, LISTENER_VT)
        check(guard.lib.si_guard_ready(mem.reader, None, ctypes.byref(snap)) == 0, tag + " empty vtable")
        mem.store(LISTENER_VT + dispatch_off, DISPATCH)
        check(guard.lib.si_guard_ready(mem.reader, None, ctypes.byref(snap)) == 1, tag + " ready")
        check((snap.controller, snap.listener) == (HEAP, HEAP + 0xD8), tag + " snapshot")
        # The thunk in any other slot is another class.
        mem.store(LISTENER_VT + dispatch_off, 0)
        mem.store(LISTENER_VT + (dispatch_off ^ 8), DISPATCH)
        check(guard.lib.si_guard_ready(mem.reader, None, ctypes.byref(snap)) == 0, tag + " wrong slot")
        mem.store(LISTENER_VT + dispatch_off, DISPATCH)
        # The image never changes: a later check that reads another layout fails.
        mem.store(EXECUTE + 0x28, 0xE5933000 | (dispatch_off ^ 8))
        check(guard.lib.si_guard_candidate(mem.reader, None) == 0, tag + " layout changed")

    # Images whose native call or job table the guard must not accept.
    bad = (
        ("first instruction", lambda m: m.store(EXECUTE + 0x18, 0xE5903008)),
        ("no blx", lambda m: m.store(EXECUTE + 0x2C, 0xE12FFF32)),
        ("offset zero", lambda m: m.store(EXECUTE + 0x28, 0xE5933000)),
        ("offset unaligned", lambda m: m.store(EXECUTE + 0x28, 0xE5933012)),
        ("offset too large", lambda m: m.store(EXECUTE + 0x28, 0xE5933044)),
        ("register form", lambda m: m.store(EXECUTE + 0x28, 0xE7933002)),
        ("deleting destructor", lambda m: m.store(JOB_VT + 4, EXECUTE)),
        ("two slots", lambda m: m.store(JOB_VT + 8, 0)),
        ("execute outside code", lambda m: m.store(JOB_VT + 8, RW + 0x100)),
    )
    for name, damage in bad:
        guard, mem = Guard(built, workdir), synthetic(0x18, 5)
        damage(mem)
        check(guard.lib.si_guard_candidate(mem.reader, None) == 0, "rejects " + name)
        check(guard.lib.si_guard_dispatch_offset() == 0, "no offset after " + name)
    guard, mem = Guard(built, workdir), synthetic(0x18, 5)
    for i in range(9):
        mem.store(JOB_VT + 4 * i, 0x128000 + 0x100 * i)
    mem.store(JOB_VT + 4, JOB_DELETE)
    mem.store(JOB_VT + 8, EXECUTE)
    check(guard.lib.si_guard_candidate(mem.reader, None) == 0, "rejects nine slots")

    for item in filter(None, os.environ.get("SI_STOCK_IMAGES", "").split(":")):
        name, path = item.split("=", 1)
        checks += real_image(built, workdir, name, path)
    return checks


def real_image(built, workdir, name, path):
    sys.path.insert(0, str(ROOT / "deploy" / "binpatch"))
    import si_wireless_patcher as patcher
    out = str(Path(workdir) / (name + ".patched"))
    rc, result = patcher.apply_si_stage2(path, out)
    assert rc == 0, (name, result)
    image = Path(out).read_bytes()
    mem = Memory()
    phoff, = struct.unpack_from("<I", image, 28)
    phnum, = struct.unpack_from("<H", image, 44)
    for i in range(phnum):
        p = struct.unpack_from("<8I", image, phoff + i * 32)
        if p[0] == 1:
            mem.image[p[2] - BASE:p[2] - BASE + p[4]] = image[p[1]:p[1] + p[4]]
    cave = next(va for va in range(BASE, BASE + len(mem.image), 0x1000)
                if mem.image[va - BASE:va - BASE + 4] == b"SIHX")
    words = struct.unpack_from("<%dI" % HEADER_WORDS, mem.image, cave - BASE)
    controller_ptr, registration_array, dispatch = words[6], words[7], words[8]
    guard = Guard(built, workdir)
    assert guard.lib.si_guard_candidate(mem.reader, None) == 1, name
    off, slots = guard.lib.si_guard_dispatch_offset(), guard.lib.si_guard_job_slots()
    holders = [BASE + i for i in range(0, cave - BASE, 4)
               if struct.unpack_from("<I", mem.image, i)[0] == dispatch]
    assert len(holders) == 1, (name, holders)
    make_live(mem, controller_ptr, registration_array, holders[0] - off)
    snap = Snapshot()
    assert guard.lib.si_guard_ready(mem.reader, None, ctypes.byref(snap)) == 1, name
    print("%s: listener connect slot +%#x, %d job slots, listener vtable %#x" % (name, off, slots, holders[0] - off))
    return 3


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        print("si guard layout: %d checks passed" % run(tmp))
