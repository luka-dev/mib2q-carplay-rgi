"""Exercise the ABI 3 runtime guard with both SI listener vtable layouts."""
import ctypes
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path


HERE = Path(__file__).resolve().parent
IMAGE_BASE = 0x100000
CONTROLLER, IMPL = 0x300000, 0x302000
LISTENER = CONTROLLER + 0xD8
CAVE = 0x1C4000
P1002 = (0x1C3930, 0x1C1DB8, 0x164598, 0x1BF420)
STANDARD = (0x1C3920, 0x1C1DA0, 0x1653C0, 0x1BF100)
READ_MEMORY = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32,
                               ctypes.c_void_p, ctypes.c_size_t)


class Snapshot(ctypes.Structure):
    _fields_ = [(field, ctypes.c_uint32) for field in ('controller', 'impl', 'listener')]


def listener_fixture(layout):
    controller_ptr, registration_array, dispatch, vtable = layout
    memory = bytearray(0x204000)
    memory[:6] = b'\x7fELF\x01\x01'
    struct.pack_into('<I', memory, 28, 52)
    struct.pack_into('<HH', memory, 42, 32, 3)
    for index, (va, size, flags) in enumerate(((IMAGE_BASE, 0x80000, 5),
                                               (0x1BF000, 0x5000, 6),
                                               (CAVE, 0x1000, 5))):
        struct.pack_into('<8I', memory, 52 + index * 32, 1, 0, va, va,
                         size, size, flags, 0x1000)

    # Model the immutable SIHX header emitted by the production ELF patcher.
    words = [0x58484953, 3, 132, 0, CAVE, 0x1C3DA0, controller_ptr,
             registration_array, dispatch, dispatch, dispatch, vtable] + [dispatch] * 21
    header = bytearray(struct.pack('<33I', *words))
    struct.pack_into('<I', header, 12, zlib.crc32(header))
    memory[CAVE-IMAGE_BASE:CAVE-IMAGE_BASE+len(header)] = header

    def store(address, value):
        struct.pack_into('<I', memory, address - IMAGE_BASE, value)

    @READ_MEMORY
    def read(_, address, out, size):
        offset = address - IMAGE_BASE
        if offset < 0 or offset + size > len(memory):
            return 0
        ctypes.memmove(out, bytes(memory[offset:offset + size]), size)
        return 1

    store(controller_ptr, CONTROLLER)
    store(CONTROLLER + 0xCC4, IMPL)
    store(registration_array + 4, LISTENER)
    store(LISTENER + 4, vtable)
    return read, store


def check_layout(guard, layout, slot):
    read, store = listener_fixture(layout)
    vtable, dispatch = layout[3], layout[2]
    assert guard.si_guard_candidate(read, None) == 1
    snapshot = Snapshot()
    assert guard.si_guard_ready(read, None, ctypes.byref(snapshot)) == 0
    other_slot = 24 if slot == 16 else 16
    store(vtable + other_slot, dispatch)
    assert guard.si_guard_ready(read, None, ctypes.byref(snapshot)) == 0
    store(vtable + other_slot, 0)
    store(vtable + slot, dispatch)
    assert guard.si_guard_ready(read, None, ctypes.byref(snapshot)) == 1
    assert (snapshot.controller, snapshot.impl, snapshot.listener) == (CONTROLLER, IMPL, LISTENER)
    store(IMPL + 0x90, 1)
    assert guard.si_guard_ready(read, None, ctypes.byref(snapshot)) == 0
    store(IMPL + 0x90, 0)
    if layout == P1002:
        wrong_vtable = vtable + 0x100
        store(LISTENER + 4, wrong_vtable)
        store(wrong_vtable + slot, dispatch)
        assert guard.si_guard_ready(read, None, ctypes.byref(snapshot)) == 0


def main():
    with tempfile.TemporaryDirectory() as tmp:
        library = Path(tmp) / 'si_guard.so'
        subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-DSI_STAGE2',
                        '-shared', '-fPIC', str(HERE / 'si_runtime_guard.c'),
                        '-o', str(library)], check=True)
        guard = ctypes.CDLL(str(library))
        guard.si_guard_candidate.argtypes = [READ_MEMORY, ctypes.c_void_p]
        guard.si_guard_ready.argtypes = [READ_MEMORY, ctypes.c_void_p, ctypes.POINTER(Snapshot)]
        check_layout(guard, P1002, 16)
        check_layout(guard, STANDARD, 24)
        # Matching only two addresses must still use the standard slot.
        check_layout(guard, (P1002[0], P1002[1], STANDARD[2], P1002[3]), 24)
    print('SI ABI 3 listener layouts passed')


if __name__ == '__main__':
    main()
