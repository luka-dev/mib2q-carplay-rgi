#!/usr/bin/env python3
"""Run the compiled SI worker against P5087 and a P1404 model in Unicorn.

The QNX loader, clock, process memory, socket API and native job scheduler
are modeled. The adapter and the patcher's job trampoline run as ARM code.
An optional stock P1404 image exercises the real layout without modeling it.
"""
import argparse
import binascii
import struct
import sys
import tempfile
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import (
    UC_ARM_REG_R0, UC_ARM_REG_PC, UC_ARM_REG_LR, UC_ARM_REG_SP,
    UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC,
)

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'deploy/binpatch'))
from si_wireless_patcher import apply_si_stage2
from wireless_install import select_si_adapter

STOCK = ROOT / 'deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087/stock/smartphone_integrator'
BASE, EXT, END, DATA = 0x78000000, 0x500000, 0x510000, 0x520000
# Byte offsets in the ABI 3 SIHX header and the values from the P1404 image.
P1404_FIELDS = {24: 0x1c3938, 28: 0x1c1cc8, 32: 0x164600, 44: 0x1bd6c0}
P1404_VTABLE = 0x1bf420
P5087_VTABLE = 0x1c1220


def run(adapter, image, case, delay, *, layout):
    u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    for start, size in [(BASE, 0x30000), (0x100000, 0x100000), (0x300000, 0x20000),
                        (0x400000, 0x22000), (EXT, 0x30000)]:
        u.mem_map(start, size)

    def word(a):
        return struct.unpack('<I', u.mem_read(a, 4))[0]

    def put(a, x):
        u.mem_write(a, struct.pack('<I', x))

    def string(a):
        return bytes(u.mem_read(a, 160)).split(b'\0', 1)[0].decode()

    # Resolve the adapter's imports to traps, preserving local ARM calls.
    plugs = {EXT: 'open-real'}
    with image.open('rb') as f:
        si = ELFFile(f)
        for index, seg in enumerate(si.iter_segments()):
            if seg['p_type'] == 'PT_LOAD':
                u.mem_write(seg['p_vaddr'], seg.data())
                if seg['p_flags'] & 2:
                    rw_phdr = 0x100000 + si['e_phoff'] + index * si['e_phentsize']
    with adapter.open('rb') as f:
        elf = ELFFile(f)
        for seg in elf.iter_segments():
            if seg['p_type'] == 'PT_LOAD':
                u.mem_write(BASE + seg['p_vaddr'], seg.data())
        sym = {s.name: BASE + s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
        for section in ('.rel.dyn', '.rel.plt'):
            for r in elf.get_section_by_name(section).iter_relocations():
                a, kind = BASE + r['r_offset'], r['r_info_type']
                if kind == 23:  # R_ARM_RELATIVE
                    put(a, word(a) + BASE)
                    continue
                assert kind in (21, 22), kind  # GLOB_DAT, JUMP_SLOT
                dest = EXT + 4 * len(plugs)
                plugs[dest] = elf.get_section_by_name('.dynsym').get_symbol(r['r_info_sym']).name
                put(a, dest)

    u.reg_write(UC_ARM_REG_C1_C0_2, 0xf00000)
    u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
    u.mem_write(DATA + 32, b'1\0')
    # Only the model changes the loaded P5087 image. Keep its real trampoline,
    # job allocator, enqueue address and root so HELLO still crosses the hook.
    cave = 0x1c4000 if layout == 'P1404' else 0x1c6000
    p1404 = layout.startswith('P1404')
    vt, slot, job_slots = (P1404_VTABLE, 0x10, 6) if p1404 else (P5087_VTABLE, 0x18, 5)
    record = cave + word(cave + 8)
    if layout == 'P1404 model':
        # The P1404 job vtable falls in the page just below P5087's RW segment.
        # Extend that segment into the gap, preserving its upper boundary.
        assert word(rw_phdr + 8) == 0x1bda24
        for offset in (4, 8, 12):
            put(rw_phdr + offset, word(rw_phdr + offset) - 0x1000)
        for offset in (16, 20):
            put(rw_phdr + offset, word(rw_phdr + offset) + 0x1000)
        original_job = word(cave + 44)
        for offset, value in P1404_FIELDS.items():
            put(cave + offset, value)
        put(cave + 12, 0)
        put(cave + 12, binascii.crc32(u.mem_read(cave, word(cave + 8))))
        layout_data = struct.pack('<4s4I', b'SCN1', word(cave + 12), vt, slot, job_slots)
        u.mem_write(record, layout_data)
        put(record + 20, binascii.crc32(layout_data))
        model_job = word(cave + 44)
        u.mem_write(model_job - 8, bytes(u.mem_read(original_job - 8, 28)))
        put(model_job + 20, 0x12abc0)  # distinct nonzero sixth entry, never executed
        put(model_job + 24, 0)  # no seventh method
        put(word(model_job + 8) + 0x28, 0xe5933010)
        u.mem_write(vt - 8, bytes(u.mem_read(P5087_VTABLE - 8, 36)))
        put(vt + slot, word(cave + 32))
        put(vt + 24, 0x166684)

    root, ctrl, registry, dispatch, alloc, enqueue, job_vt = [
        word(cave + i) for i in range(20, 48, 4)]
    execute = word(job_vt + 8)
    assert word(vt + slot) == dispatch and word(vt - 8) == 0xffffff24
    if layout == 'P1404':
        assert all(word(cave + off) == value for off, value in P1404_FIELDS.items())
        assert word(vt + 24) == 0x166684
    put(ctrl, 0x300000)
    put(registry + 4, 0x3000d8)
    put(0x3000dc, vt)
    put(0x300000 + 264 + 1240, 0xffffffff)  # idle
    if case == 'slot-16':
        # The non-CN adapter requires the dispatch method at +24.
        put(execute + 0x28, 0xe5933010)
        put(vt + 16, dispatch)
        put(vt + 24, 0x166684)
    elif case == 'slot-24':
        # Both thunks exist, but the native call contradicts the record.
        put(execute + 0x28, 0xe5933018)
        put(vt + 24, dispatch)
    elif case == 'wrong-listener-vtable':
        # The exact same methods, but at an unverified address.
        alternate = P5087_VTABLE if p1404 else P1404_VTABLE
        u.mem_write(alternate - 8, bytes(u.mem_read(vt - 8, 36)))
        put(0x3000dc, alternate)
    elif case == 'bad-dispatch':
        put(vt + slot, 0x165390)
        put(vt + (16 if slot == 24 else 24), dispatch)  # misleading alternate slot
    elif case == 'bad-call':
        put(execute + 0x2c, 0xe12fff34)  # blx r4
    elif case == 'bad-slot':
        put(execute + 0x28, 0xe5933014)
        put(vt + 20, dispatch)
    elif case == 'bad-execute':
        put(job_vt + 8, 0xfffffffc)
    elif case == 'bad-job-top':
        put(job_vt - 8, 4)
    elif case == 'bad-job-delete':
        put(job_vt + 4, execute)
    elif case == 'bad-job-last':
        put(job_vt + 4 * (job_slots - 1), 0)
    elif case == 'bad-job-end':
        put(job_vt + 4 * job_slots, execute)
    elif case == 'bad-crc':
        put(cave + 12, 0)
    elif case.startswith('record-'):
        assert bytes(u.mem_read(record, 4)) == b'SCN1'
        if case == 'record-missing':
            u.mem_write(record, bytes(24))
        elif case == 'record-crc':
            put(record + 20, word(record + 20) ^ 1)
        else:
            off, value = {
                'record-header': (4, word(cave + 12) ^ 1),
                'record-vtable': (8, 0xfffffffc),
                'record-offset': (12, 20),
                'record-slots': (16, 7),
                'record-short': (16, job_slots - 1),
                'record-long': (16, job_slots + 1),
            }[case]
            put(record + off, value)
            put(record + 20, binascii.crc32(u.mem_read(record, 20)))

    put(0x300000 + 0xcc4, 0x302000)
    state = 0x302000 + 0x90
    put(state, 2 if delay else 0)
    reads = now = 0
    opened = False
    replied = False
    job, resume = 0x310000, EXT + 0x8000
    plugs.update({alloc: 'job-alloc', enqueue: 'job-enqueue', resume: 'job-return'})
    enq_lr = None
    enabled = {'CARPLAY_SI_HOOK', 'CARPLAY_SI_HOOK_WIRELESS', 'CARPLAY_SI_HOOK_VERBOSE',
               'CARPLAY_SI_HOOK_TRACK_JOBS', 'IPL_CONFIG_DIR_SMARTPHONE_INTEGRATOR'}

    def intercept(machine, addr, size, user):
        nonlocal now, opened, reads, replied, enq_lr
        name = plugs[addr]
        a, b, c, d = [u.reg_read(UC_ARM_REG_R0 + i) for i in range(4)]
        val = 0
        if name == 'getenv':
            val = DATA + 32 if string(a) in enabled else 0
        elif name == 'strcmp':
            val = int(string(a) != string(b))
        elif name == 'strlen':
            val = len(string(a))
        elif name == 'memset':
            u.mem_write(a, bytes([b & 255]) * c)
            val = a
        elif name == 'memcpy':
            u.mem_write(a, bytes(u.mem_read(b, c)))
            val = a
        elif name == 'memcmp':
            val = int(u.mem_read(a, c) != u.mem_read(b, c))
        elif name == 'dlsym':
            assert string(b) == 'open'
            val = EXT
        elif name == 'getpid':
            val = 1515
        elif name == '__get_errno_ptr':
            val = DATA
        elif name == 'snprintf':
            fmt = string(c)
            result = (fmt % (string(d) if '%s' in fmt else d)) if '%' in fmt else fmt
            u.mem_write(a, result.encode()[:b-1] + b'\0')
            val = len(result)
        elif name == 'vsnprintf':
            u.mem_write(a, b'\0')
        elif name == 'open-real':
            assert string(a) in ('/proc/1515/as', '/ramdisk/var/run/.carplay_si_adapter.lock', '/dev/urandom')
            val = 10
        elif name == 'clock_gettime':
            u.mem_write(b, struct.pack('<II', now // 1000000, now % 1000000 * 1000))
        elif name == 'usleep':
            assert not word(root), 'published while waiting'
            now += a
            if now >= delay * 1000000:
                put(state, 0)
        elif name == 'pread':
            if d == state:
                reads += 1
                if case == 'revoked' and reads == 2:
                    put(state, 2)
                    put(vt + slot, 0x165390)
            if case != 'unreadable' or d != state:
                u.mem_write(b, bytes(u.mem_read(d, c)))
                val = c
        elif name == 'fstat':
            put(b + 44, 0x8000)  # QNX S_IFREG
            put(b + 24, 0)
        elif name == 'read':
            u.mem_write(b, b'12345678')
            val = 8
        elif name == 'socket':
            assert a == 1
            val = 14
        elif name == 'bind':
            assert word(word(root)) == 0x78414953 and word(word(root) + 4) == 3
            assert string(b + 2) == '/tmp/carplay_si_control.sock'
        elif name == 'listen':
            opened = True
            if layout != 'P5087':
                # Two ABI prefix words, then five or six slots. Only the adapter's
                # deleting destructor should replace a native entry.
                noop = sym['g_noop_vtable'] + 8
                for off in range(-8, 4 * job_slots, 4):
                    if off != 4:
                        assert word(noop + off) == word(job_vt + off), off
                assert word(noop + 4) == sym['noop_deleting_destructor']
        elif name == 'select':
            val = 1
        elif name == 'accept':
            val = 15
        elif name == 'recv':
            # SIW2 HELLO must get through both the enqueue and execution guards.
            frame = bytearray(192)
            struct.pack_into('<4sBB2xII8xI', frame, 0, b'SIW2', 2, 1, 192, 42, 7)
            frame[32:36] = b'test'
            frame[64:69] = b'phone'
            assert a == 15 and c >= len(frame)
            u.mem_write(b, bytes(frame))
            val = len(frame)
        elif name == 'job-alloc':
            put(job, job_vt)
            val = job
        elif name == 'job-enqueue':
            assert a == job and b == 0 and word(job + 8) == 1 and word(job + 32) == 0x1001
            # Deliver synchronously via the patched FakeConnectJob::execute.
            enq_lr = u.reg_read(UC_ARM_REG_LR)
            u.reg_write(UC_ARM_REG_LR, resume)
            u.reg_write(UC_ARM_REG_PC, execute)
            return
        elif name == 'job-return':
            assert a == 0 and enq_lr is not None
            u.reg_write(UC_ARM_REG_LR, enq_lr)
            val = 1
        elif name == 'send':
            assert a == 15 and c == 192 and bytes(u.mem_read(b, 6)) == b'SIR2\x02\x01'
            assert word(b + 12) == 42 and word(b + 32) == 0 and word(b + 44) == 0xffffffff
            assert enq_lr is not None and bytes(u.mem_read(b + 16, 8)) == b'12345678'
            replied = True
            machine.emu_stop()
            return
        elif name not in ('fcntl', 'close', 'sigemptyset', 'sigaddset', 'pthread_sigmask',
                          'setsockopt', 'access', 'geteuid', 'fchmod', 'pthread_mutex_lock', 'pthread_mutex_unlock',
                          'fopen', 'fprintf', 'unlink', 'chmod'):
            raise AssertionError((name, hex(machine.reg_read(UC_ARM_REG_LR))))
        machine.reg_write(UC_ARM_REG_R0, val)
        machine.reg_write(UC_ARM_REG_PC, machine.reg_read(UC_ARM_REG_LR))

    u.hook_add(UC_HOOK_CODE, intercept, begin=EXT, end=EXT + 0xffff)
    for target in (alloc, enqueue):
        u.hook_add(UC_HOOK_CODE, intercept, begin=target, end=target)
    for fn in ('cfg_load', 'worker_main'):
        u.reg_write(UC_ARM_REG_SP, 0x41fff0)
        u.reg_write(UC_ARM_REG_LR, END)
        u.emu_start(sym[fn], END, count=12000000)
        assert opened or u.reg_read(UC_ARM_REG_PC) == END, 'worker did not finish'
    assert replied == opened == bool(word(root)), 'slot table, socket and HELLO reply disagree'
    return opened, now


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('adapter', type=Path, nargs='?',
                        default=ROOT / 'build/si-wireless-stage2/libsi_adapter.so')
    parser.add_argument('--cn-adapter', type=Path, help='Shared CN build, defaults to sibling libsi_adapter.cn.so')
    parser.add_argument('--cn-stock', type=Path, help='Optional P1404 smartphone_integrator.carplay-stock')
    args = parser.parse_args()
    cn_adapter = args.cn_adapter or args.adapter.with_name('libsi_adapter.cn.so')
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / 'si.elf'
        rc, info = apply_si_stage2(STOCK, image)
        assert rc == 0, info

        def check(adapter, case, delay, expected, elapsed, *, layout='P5087'):
            actual = run(adapter, image, case, delay, layout=layout)
            label = (adapter, layout, case, delay)
            assert actual == (expected, elapsed * 1000000), (label, actual)
            print(f'PASS {label} HELLO={expected} elapsed={elapsed}s')

        # Original path is still pinned to 24 bytes with a 30-second budget.
        for case, delay, expected, elapsed in [
            ('baseline', 0, True, 0), ('late', 29, True, 29),
            ('slot-16', 0, False, 30), ('stuck', 31, False, 30),
            ('bad-dispatch', 0, False, 30), ('bad-crc', 0, False, 0),
        ]:
            check(args.adapter, case, delay, expected, elapsed)
        assert select_si_adapter('MHI2Q_US_AUG22_P5087') == 'si/libsi_adapter.so'
        assert select_si_adapter('MHI2Q_CN_AUG22_P1404') == 'si/libsi_adapter.cn.so'
        check(cn_adapter, 'baseline', 0, False, 0)  # no SCN1

        def check_p1404(layout):
            check(args.adapter, 'baseline', 0, False, 30, layout=layout)
            for case, delay, expected, elapsed in [
                ('baseline', 0, True, 0), ('late', 48, True, 48),
                ('bad-call', 0, False, 0), ('slot-24', 0, False, 0),
                ('bad-execute', 0, False, 0), ('bad-slot', 0, False, 0),
                ('record-missing', 0, False, 0), ('record-crc', 0, False, 0),
                ('record-short', 0, False, 0), ('bad-job-top', 0, False, 0),
                ('bad-job-delete', 0, False, 0), ('bad-job-last', 0, False, 0),
                ('bad-job-end', 0, False, 0),
                ('bad-crc', 0, False, 0), ('bad-dispatch', 0, False, 90),
                ('wrong-listener-vtable', 0, False, 90),
                ('unreadable', 0, False, 90), ('revoked', 0, False, 90),
                ('stuck', 91, False, 90),
            ]:
                check(cn_adapter, case, delay, expected, elapsed, layout=layout)

        check_p1404('P1404 model')

        # P5087 is a five-slot structural fixture, not a CN firmware sample.
        legacy = image.read_bytes()
        rc, info = apply_si_stage2(STOCK, image, cn=True)
        assert rc == 0, info
        detected = image.read_bytes()
        start = len(legacy) - 4096 + 132
        assert detected[:start] == legacy[:start] and detected[start+24:] == legacy[start+24:]
        for case, delay, expected, elapsed in [
            ('baseline', 0, True, 0), ('late', 48, True, 48),
            ('bad-dispatch', 0, False, 90), ('wrong-listener-vtable', 0, False, 90),
            ('bad-call', 0, False, 0), ('bad-slot', 0, False, 0),
            ('record-crc', 0, False, 0), ('record-header', 0, False, 0),
            ('record-vtable', 0, False, 0), ('record-offset', 0, False, 0),
            ('record-slots', 0, False, 0), ('record-short', 0, False, 0),
            ('record-long', 0, False, 0),
        ]:
            check(cn_adapter, case, delay, expected, elapsed, layout='auto')
        if args.cn_stock:
            rc, info = apply_si_stage2(args.cn_stock, image, cn=True)
            assert rc == 0, info
            check_p1404('P1404')


if __name__ == '__main__':
    main()
