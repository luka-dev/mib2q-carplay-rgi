"""Firmware-agnostic on-device SI Stage-2 patcher (CPython + M.I.B. MicroPython).

Starts from the target unit's own stock smartphone_integrator, applies the
signature-based USB re-arm fix if needed, resolves all 5 hook sites and all 28
native symbols/globals via .dynsym, .rel.plt, .rel.dyn, and unique masked ARM
signatures, then builds the R+X 'SIHX' ABI-3 cave (CRC32-verified header + 5
trampolines) in place.

Exit codes:
  0 - ready / patched
  4 - foreign/unsupported smartphone_integrator (fail-closed; skip wireless)
  1 - invalid arguments or I/O error
"""
import gc
import os
import sys

try:
    import struct
except ImportError:
    import ustruct as struct

try:
    import binascii
except ImportError:
    import ubinascii as binascii
try:
    import json
except ImportError:
    import ujson as json

SI_MAGIC = 0x58484953  # 'SIHX'
SI_ABI = 3
PAGE = 0x1000
PT_ARM_EXIDX = 0x70000001

REARM_FLAG_GUARD = binascii.unhexlify('030053e300e0a003')
REARM_FLAG_OLD_TAIL = binascii.unhexlify('0330951700e0d315')
REARM_FLAG_NEW = binascii.unhexlify('40e0a01389e38e1100f020e3')
REARM_PRE = binascii.unhexlify('3015d6e553ce86e23125d6e5d80084e2')
REARM_OLD = binascii.unhexlify('0030a0e3')
REARM_NEW = binascii.unhexlify('2e3309e0')
REARM_POST = binascii.unhexlify('08c08ce204e08de508b08de500c08de5')

# CMediaConnectionService::onJob_switchPort Cleanup-only direction=1 failure fallback (#175).
SWITCHPORT_ANCHOR = binascii.unhexlify(
    '01005ae32300000a0610a0e10720a0e10830a0e10500a0e100b08de5'
)
SWITCHPORT_GUARDS = (
    (-0x74, binascii.unhexlify('f04f2de9028b2ded')),
    (-0x60, binascii.unhexlify('bcd04de2')),
    (-0x38, binascii.unhexlify('fcb09de5')),
    (-0x2c, binascii.unhexlify('e870dde5ec80dde5f0a0dde5f890dde5')),
    (0x020, binascii.unhexlify('0710a0e10830a0e1380085e20020a0e3')),
    (0x034, binascii.unhexlify('010050e30300000a9c309de5f833d3e1040053e3320000da')),
    (0x050, binascii.unhexlify('0500a0e10610a0e1')),
    (0x05c, binascii.unhexlify('0500a0e10610a0e1')),
    (0x06c, binascii.unhexlify('0600a0e1')),
    (0x078, binascii.unhexlify('182b53ec00708de5')),
    (0x084, binascii.unhexlify('0600a0e1')),
    (0x08c, binascii.unhexlify('bcd08de2028bbdecf08fbde8')),
    (0x098, binascii.unhexlify('383085e21c308de5')),
    (0x0c8, binascii.unhexlify('0010a0e30b00a0e1')),
    (0x0d8, binascii.unhexlify('0010a0e11c009de5')),
    (0x0f8, binascii.unhexlify('010053e32e00000a9c209de5f823d2e1040052e3090000da')),
    (0x138, binascii.unhexlify('0300a0e1')),
    (0x150, binascii.unhexlify('0030a0e10600a0e1')),
    (0x1fc, binascii.unhexlify('020053e30d00000a9c209de5f823d2e1040052e3beffffca0300a0e1')),
    (0x22c, binascii.unhexlify('0030a0e10600a0e1')),
    (0x23c, binascii.unhexlify('1c009de50710a0e10a20a0e10830a0e1')),
    (0x250, binascii.unhexlify('010050e30c00000a9c309de5f833d3e1040053e3a9ffffca')),
    (0x270, binascii.unhexlify('0410a0e3')),
    (0x27c, binascii.unhexlify('0030a0e10600a0e1')),
    (0x290, binascii.unhexlify('0500a0e10610a0e1')),
    (0x29c, binascii.unhexlify('0070a0e171ffffea')),
)
SWITCHPORT_BLS = (
    -0x1c, 0x01c, 0x030, 0x058, 0x064, 0x070, 0x080, 0x088,
    0x0c4, 0x0d0, 0x0e0, 0x158, 0x1e4, 0x234, 0x24c, 0x284, 0x298,
)
SWITCHPORT_SETUP_REL = 0x0a0
SWITCHPORT_SETUP_OLD_TAIL = binascii.unhexlify(
    '48b08de2f4109de50b00a0e1033094e70030d3e5030019e10090a0030190a013'
)
SWITCHPORT_SETUP_NEW = binascii.unhexlify(
    '48b08de2f4109de50b00a0e1040000ea800019e3fcb09d15d2ffff1a0070a0e3e9ffffea'
)
SWITCHPORT_SITES = (
    (0x068, binascii.unhexlify('0070a0e1'), binascii.unhexlify('0a70c0e1')),
    (0x0d4, binascii.unhexlify('0920a0e1'), binascii.unhexlify('5923e0e7')),
    (0x110, binascii.unhexlify('0070a0e3d4ffffea'), binascii.unhexlify('e6ffffea00f020e3')),
    (0x13c, binascii.unhexlify('0070a0e3'), binascii.unhexlify('00f020e3')),
    (0x15c, binascii.unhexlify('c2ffffea'), binascii.unhexlify('d3ffffea')),
    (0x218, binascii.unhexlify('0070a0e3'), binascii.unhexlify('00f020e3')),
    (0x238, binascii.unhexlify('8bffffea'), binascii.unhexlify('9cffffea')),
    (0x274, binascii.unhexlify('0070a0e3'), binascii.unhexlify('00f020e3')),
    (0x288, binascii.unhexlify('77ffffea0920a0e1'), binascii.unhexlify('88ffffea5923e0e7')),
)
SI_STOP_GUARDS = (
    (0x00, binascii.unhexlify('f0452de90cd04de20050a0e10170a0e1')),
    (0x1c, binascii.unhexlify('006050e20f00000a')),
    (0x6c, binascii.unhexlify('0600a0e10cd08de2f085bde8')),
    (0x88, binascii.unhexlify('0060a0e3')),
)
SI_OPENER_GUARDS = (
    (0x04, binascii.unhexlify('f0472de9010073e3')),
    (0x24, binascii.unhexlify('0100a0e3a8d08de2f087bde8')),
)

JOB_PROLOGUE = binascii.unhexlify('10402de90040a0e1080090e5')

SI_SIGS = (
    ('prepare', 'f04f2de9286090e50050a0e16cd04de20170a0e10600a0e1d81496e535a5ffeb303095e5b0439fe5'),
    ('cleanup', 'f04f2de9286090e50040a0e1f4d04de20190a0e10600a0e1d81496e502a0a0e14ea6ffeb303094e5'),
    ('connect', '030052e370402de90240a0e10150a0e17080bd887bffffeb0510a0e10420a0e1003090e51c3093e5'),
    ('carplay_device', '000051e304402de50100a0131000001ab8c190e500005ce30c0000dac04190e5003094e5003093e5'),
    ('publish', 'f04f2de961df4de24ca89fe5d8308de22c308de50160a0e140389fe50aa08fe03cc89fe50240a0e1'),
    ('record_ctor', '70402de91b0bdfed0040a0e1020bc0ed0050a0e3240080e2b051c4e10560a0e1b251c4e11450c4e5'),
    ('upsert', 'f04f2de955df4de294279fe5133e8de21c308de50170a0e188379fe502208fe018208de50050a0e1'),
    ('upsert_commit', 'f0472de90180a0e1b81190e5c8d04de22ca29fe50040a0e1000051e30290a0e10aa08fe00d0000da'),
    ('remove_phone', 'b82190e5f0412de9000052e30060a0e1f081bdd8c00190e5003090e5003093e5030051e10040a003'),
    ('get_state', 'd03101e3033090e7080053e3473e83920000a08306308392030190971eff2fe1fc0040e2ffffffea'),
    ('enum_conv', '1c309fe5060050e30000a08303308fe0'),
    ('handler_event', '70402de90040a0e10150a0e1140700eb082094e5040bd4ed00c095e50010a0e3040bc0ed1cc080e5082080e57040bde8476800ea24309fe524209fe503308fe0'),
    ('chk_app_dev', '50319fe504402de503308fe0030051e301f18f90070000ea230000ea010000ea1a0000ea060000ea'),
    ('chk_app_ok', '043490e5010053e30100000a0000a0e31eff2fe1030051e301f18f90faffffea110000ea0b0000ea'),
    ('chk_dev_app', 'b8c190e504402de500005ce30d00000a014082e20030a0e3000053e30c0000ba0c0053e10a0000aa'),
    ('job_enqueue', '70402de9003050e2a0409fe508d04de20150a0e104408fe00800000a082093e5011042e2040051e3'),
    ('listener_dispatch', 'dc0040e2ffffffea002092e5efffffea14309fe514209fe503308fe0022093e7082082e2002080e5'),
)

MASK_R0R3_R12_LR = 0xF | (1 << 12) | (1 << 14)


def stat_reg(path):
    try:
        st = os.stat(path)
    except OSError as err:
        if err.args and err.args[0] == 2:
            return None
        raise
    if st[0] & 0xf000 != 0x8000:
        raise ValueError('not a regular file: ' + path)
    return st


def align(val, boundary):
    return (val + boundary - 1) & ~(boundary - 1)


def ieee_crc32(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xEDB88320
            else:
                crc >>= 1
    return (~crc) & 0xFFFFFFFF


def mask_arm_word(w):
    if ((w >> 25) & 7) == 5:
        return (w & 0xFF000000, 0xFF000000)
    if ((w >> 26) & 3) == 1 and ((w >> 16) & 0xF) == 0xF:
        return (w & 0xFFFFF000, 0xFFFFF000)
    return (w, 0xFFFFFFFF)


def decode_bl(pc_va, word):
    imm24 = word & 0xFFFFFF
    if imm24 & 0x800000:
        imm24 -= 0x1000000
    return (pc_va + 8 + (imm24 << 2)) & 0xFFFFFFFF


def enc_b(addr, target, cond=0xE):
    off = (target - (addr + 8)) >> 2
    if off < -(1 << 23) or off >= (1 << 23):
        raise ValueError('branch out of range')
    return (cond << 28) | (0xA << 24) | (off & 0xFFFFFF)


def enc_ldr_pc(rt, addr, lit_addr):
    off = lit_addr - (addr + 8)
    if off < 0 or off >= 0x1000:
        raise ValueError('literal pool out of range')
    return 0xE59F0000 | (rt << 12) | off


def build_hook_trampoline(slot_off, entry_va, hook_va, root_va, displaced, consumed_result):
    ins = [
        0xE92D0000 | MASK_R0R3_R12_LR,        # 0: stmfd sp!, {r0-r3,r12,lr}
        0,                                    # 1: ldr r12, [pc, #lit]
        0xE5900000 | (12 << 16) | (12 << 12), # 2: ldr r12, [r12, #0]
        0xE3500000 | (12 << 16) | 0,          # 3: cmp r12, #0
        0,                                    # 4: beq orig
        0xE5900000 | (12 << 16) | (12 << 12) | slot_off,  # 5: ldr r12, [r12, #slot_off]
        0xE3500000 | (12 << 16) | 0,          # 6: cmp r12, #0
        0,                                    # 7: beq orig
        0xE12FFF3C,                           # 8: blx r12
        0xE3500000,                           # 9: cmp r0, #0
        0,                                    # 10: beq orig
        0xE8BD0000 | MASK_R0R3_R12_LR,        # 11: ldmfd sp!, {r0-r3,r12,lr}
        0xE3A00000 | (consumed_result & 0xFF),# 12: mov r0, #consumed_result
        0xE12FFF1E,                           # 13: bx lr
        0xE8BD0000 | MASK_R0R3_R12_LR,        # 14: orig: ldmfd sp!, {r0-r3,r12,lr}
    ]
    w0, w1, w2 = struct.unpack_from('<3I', displaced, 0)
    ins.extend((w0, w1, w2))
    ins.append(enc_b(hook_va + len(ins) * 4, entry_va + 12))
    lit_idx = len(ins)
    ins.append(root_va)

    lit_addr = hook_va + lit_idx * 4
    orig_addr = hook_va + 14 * 4
    ins[1] = enc_ldr_pc(12, hook_va + 4, lit_addr)
    ins[4] = enc_b(hook_va + 16, orig_addr, cond=0)
    ins[7] = enc_b(hook_va + 28, orig_addr, cond=0)
    ins[10] = enc_b(hook_va + 40, orig_addr, cond=0)
    return b''.join(struct.pack('<I', w & 0xFFFFFFFF) for w in ins)


def find_masked_once(data, hexstr, start, end):
    raw_sig = binascii.unhexlify(hexstr)
    n = len(raw_sig) >> 2
    sig = []
    exact_idx = -1
    for i in range(n):
        w = struct.unpack_from('<I', raw_sig, i * 4)[0]
        v, m = mask_arm_word(w)
        sig.append((v, m))
        if exact_idx < 0 and m == 0xFFFFFFFF:
            exact_idx = i
    if exact_idx < 0:
        return -1
    needle = struct.pack('<I', sig[exact_idx][0])
    pos = start
    found = -1
    while True:
        idx = data.find(needle, pos, end)
        if idx < 0:
            break
        base = idx - exact_idx * 4
        if base >= start and (base & 3) == 0 and base + n * 4 <= end:
            ok = True
            for j in range(n):
                v, m = sig[j]
                if (struct.unpack_from('<I', data, base + j * 4)[0] & m) != v:
                    ok = False
                    break
            if ok:
                if found >= 0:
                    return -2
                found = base
        pos = idx + 1
    return found


def find_once_bytes(data, needle):
    first = data.find(needle)
    if first < 0 or data.find(needle, first + 1) >= 0:
        return -1
    return first


def parse_elf32(raw):
    if len(raw) < 52 or raw[:4] != b'\x7fELF' or raw[4] != 1 or raw[5] != 1:
        raise ValueError('not a 32-bit LE ELF')
    e_type, e_machine = struct.unpack_from('<HH', raw, 16)
    if e_type != 2 or e_machine != 40:
        raise ValueError('not an ARM32 ET_EXEC')
    e_phoff, e_shoff = struct.unpack_from('<II', raw, 28)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHHHH', raw, 42)
    if e_phentsize != 32 or e_phnum < 4 or e_phoff + e_phnum * 32 > len(raw):
        raise ValueError('unexpected PHDR layout')
    phdrs = [list(struct.unpack_from('<8I', raw, e_phoff + i * 32)) for i in range(e_phnum)]
    secs = {}
    shdrs = []
    if e_shoff and e_shnum and e_shentsize == 40:
        if e_shstrndx >= e_shnum or e_shoff + e_shnum * 40 > len(raw):
            raise ValueError('truncated section headers')
        shdrs = [struct.unpack_from('<10I', raw, e_shoff + i * 40) for i in range(e_shnum)]
        shstr_sh = shdrs[e_shstrndx]
        if shstr_sh[4] + shstr_sh[5] > len(raw):
            raise ValueError('truncated shstrtab')
        shstr = raw[shstr_sh[4]:shstr_sh[4] + shstr_sh[5]]
        for sh in shdrs:
            if sh[1] != 8 and sh[4] + sh[5] > len(raw):
                raise ValueError('truncated section data')
            end = shstr.find(b'\x00', sh[0])
            nm = shstr[sh[0]:end].decode('ascii') if end >= sh[0] else ''
            if nm:
                secs[nm] = sh
    return e_phoff, phdrs, shdrs, secs


def v2f(loads, va):
    for p in loads:
        if p[2] <= va < p[2] + p[4]:
            return p[1] + (va - p[2])
    return None


def check_safe_prologue(raw, fo):
    pro = raw[fo:fo + 12]
    for i in range(3):
        w = struct.unpack_from('<I', pro, i * 4)[0]
        if (w >> 24) in (0xEA, 0xEB, 0xFA, 0xFB, 0x0A, 0x0B):
            return None
        if (w & 0x0F7F0000) in (0x051F0000, 0x059F0000):
            return None
    return pro


def resolve_si(raw):
    try:
        e_phoff, phdrs, shdrs, secs = parse_elf32(raw)
    except ValueError as err:
        return None, str(err)
    loads = [p for p in phdrs if p[0] == 1]
    if len(loads) != 2 or phdrs[0][0] != PT_ARM_EXIDX or e_phoff != 0x34:
        return None, 'unexpected stock SI PHDR layout'
    rx, rw = loads[0], loads[1]
    if rx[2] != 0x100000 or not (rx[6] & 1) or (rw[6] & 1):
        return None, 'unexpected SI segment base/flags'
    if '.dynsym' not in secs or '.rel.plt' not in secs or '.plt' not in secs or '.rel.dyn' not in secs or '.got' not in secs:
        return None, 'missing dynamic ELF sections'

    # 1. USB re-arm + Cleanup error-flag marker (must match stock, legacy 4-byte, or full)
    ra_old = find_once_bytes(raw, REARM_PRE + REARM_OLD + REARM_POST)
    ra_new = find_once_bytes(raw, REARM_PRE + REARM_NEW + REARM_POST)
    if (ra_old >= 0) == (ra_new >= 0):
        return None, 'USB re-arm signature not found'
    ra = ra_old if ra_old >= 0 else ra_new
    rearm_needed = (ra_old >= 0)
    rearm_off = ra + len(REARM_PRE)
    if ra < 20 or (ra & 3) != 0 or raw[ra - 20:ra - 12] != REARM_FLAG_GUARD:
        return None, 'USB re-arm flag guard mismatch'

    flag_slice = raw[ra - 12:ra]
    flag_lit = None
    if flag_slice == REARM_FLAG_NEW:
        flag_done = True
    else:
        w0 = struct.unpack_from('<I', raw, ra - 12)[0]
        if (w0 & 0xFFFFF000) != 0x159F3000 or flag_slice[4:] != REARM_FLAG_OLD_TAIL:
            return None, 'USB re-arm flag site mismatch'
        lit_off = (ra - 12) + 8 + (w0 & 0xFFF)
        if lit_off + 4 > len(raw):
            return None, 'USB re-arm literal out of range'
        flag_lit = struct.unpack_from('<I', raw, lit_off)[0]
        flag_done = False

    # 1b. onJob_switchPort Cleanup-only direction=1 failure fallback
    sp_at = find_once_bytes(raw, SWITCHPORT_ANCHOR)
    if sp_at < 0x74 or (sp_at & 3) != 0 or sp_at + 0x2a4 > len(raw):
        return None, 'onJob_switchPort signature not found'
    for rel, exp in SWITCHPORT_GUARDS:
        if raw[sp_at + rel:sp_at + rel + len(exp)] != exp:
            return None, 'onJob_switchPort guard mismatch'
    for rel in SWITCHPORT_BLS:
        if raw[sp_at + rel + 3] != 0xeb:
            return None, 'onJob_switchPort BL mismatch'
    sw0 = decode_bl(sp_at + 0x030, struct.unpack_from('<I', raw, sp_at + 0x030)[0])
    sw1 = decode_bl(sp_at + 0x24c, struct.unpack_from('<I', raw, sp_at + 0x24c)[0])
    if sw0 != sw1:
        return None, 'onJob_switchPort switchPort BL target mismatch'
    stop_off = decode_bl(sp_at + 0x064, struct.unpack_from('<I', raw, sp_at + 0x064)[0])
    if stop_off < 0 or (stop_off & 3) != 0 or stop_off + 0x8c > len(raw):
        return None, 'onJob_switchPort stop callee out of range'
    for rel, exp in SI_STOP_GUARDS:
        if raw[stop_off + rel:stop_off + rel + len(exp)] != exp:
            return None, 'onJob_switchPort stop callee mismatch'
    op_bl = struct.unpack_from('<I', raw, stop_off + 0x10)[0]
    if (op_bl >> 24) != 0xeb:
        return None, 'onJob_switchPort opener BL mismatch'
    op_off = decode_bl(stop_off + 0x10, op_bl)
    if op_off < 0 or (op_off & 3) != 0 or op_off + 0x30 > len(raw):
        return None, 'onJob_switchPort opener callee out of range'
    for rel, exp in SI_OPENER_GUARDS:
        if raw[op_off + rel:op_off + rel + len(exp)] != exp:
            return None, 'onJob_switchPort opener callee mismatch'

    switchport_edits = []
    sp_done = 0
    setup_at = sp_at + SWITCHPORT_SETUP_REL
    setup_slice = raw[setup_at:setup_at + len(SWITCHPORT_SETUP_NEW)]
    if setup_slice == SWITCHPORT_SETUP_NEW:
        sp_done += 1
    else:
        w0 = struct.unpack_from('<I', raw, setup_at)[0]
        if (w0 & 0xFFFFF000) != 0xE59F3000 or setup_slice[4:] != SWITCHPORT_SETUP_OLD_TAIL:
            return None, 'onJob_switchPort setup site mismatch'
        lit_off = setup_at + 8 + (w0 & 0xFFF)
        if lit_off + 4 > len(raw):
            return None, 'onJob_switchPort setup literal out of range'
        sp_lit = struct.unpack_from('<I', raw, lit_off)[0]
        if flag_lit is not None and sp_lit != flag_lit:
            return None, 'onJob_switchPort flag GOT mismatch'
        switchport_edits.append((setup_at, SWITCHPORT_SETUP_NEW))

    for rel, old, new in SWITCHPORT_SITES:
        cur = raw[sp_at + rel:sp_at + rel + len(old)]
        if cur == old:
            switchport_edits.append((sp_at + rel, new))
        elif cur == new:
            sp_done += 1
        else:
            return None, 'onJob_switchPort site mismatch'

    total_sp = len(SWITCHPORT_SITES) + 1
    if sp_done == total_sp and flag_done and not rearm_needed:
        pass  # already fully patched
    elif sp_done == 0 and not flag_done:
        switchport_edits.append((ra - 12, REARM_FLAG_NEW))
    else:
        return None, 'onJob_switchPort partially patched'

    # 2. .dynsym lookups
    ds = secs['.dynsym']
    st = shdrs[ds[6]]
    strtab = raw[st[4]:st[4] + st[5]]
    want_dyn = {
        '_ZN10smartphone31CSmartphoneIntegratorController11s_pInstanceE': 'controller_ptr',
        '_ZN10smartphone30CControllerInternalJobListener15s_listenerArrayE': 'registration_array',
        '_ZTVN10smartphone40CControllerInternalJob_FakeConnectDeviceE': 'job_ztv',
    }
    dyn_vals = {}
    for off in range(ds[4], ds[4] + ds[5], ds[9]):
        ni, val, sz, info, other, shndx = struct.unpack_from('<IIIBBH', raw, off)
        if not val:
            continue
        end = strtab.find(b'\x00', ni)
        nm = strtab[ni:end].decode('ascii') if end >= ni else ''
        if nm in want_dyn:
            dyn_vals[want_dyn[nm]] = val
    if len(dyn_vals) != len(want_dyn):
        return None, 'missing required .dynsym symbols'

    job_vtable = dyn_vals['job_ztv'] + 8
    vt_fo = v2f(loads, job_vtable)
    if vt_fo is None or vt_fo + 16 > len(raw):
        return None, 'job_vtable not file-backed'
    job_dtor0 = struct.unpack_from('<I', raw, vt_fo)[0]
    job_delete = struct.unpack_from('<I', raw, vt_fo + 4)[0]
    job_exec = struct.unpack_from('<I', raw, vt_fo + 8)[0]
    job_exec_fo = v2f(loads, job_exec)
    if job_exec_fo is None or raw[job_exec_fo:job_exec_fo + 12] != JOB_PROLOGUE:
        return None, 'unexpected FakeConnectJob::execute prologue'

    # 3. .rel.plt -> string_set_plt, string_dtor_plt
    rp = secs['.rel.plt']
    plt_va = secs['.plt'][3]
    want_plt = {
        '_ZN4util14UnicodeString89setStringEPKcNS_20UnicodeString_common8EncodingEjb': 'string_set_plt',
        '_ZN4util14UnicodeString8D1Ev': 'string_dtor_plt',
    }
    plt_vals = {}
    idx = 0
    for off in range(rp[4], rp[4] + rp[5], 8):
        r_off, r_info = struct.unpack_from('<II', raw, off)
        sym_idx = r_info >> 8
        ni = struct.unpack_from('<I', raw, ds[4] + sym_idx * ds[9])[0]
        end = strtab.find(b'\x00', ni)
        nm = strtab[ni:end].decode('ascii') if end >= ni else ''
        if nm in want_plt:
            plt_vals[want_plt[nm]] = plt_va + 20 + 12 * idx
        idx += 1
    if len(plt_vals) != len(want_plt):
        return None, 'missing UnicodeString8 PLT symbols'

    # 4. Resolve job_alloc via .rel.dyn GOT slot of FakeConnectJob vtable, and
    # verify CONNECTION_FLAG_REPORT_CARPLAY_SUPPORTED == 0x40 when replacing the GOT load.
    rd = secs['.rel.dyn']
    got_va = secs['.got'][3]
    ztv_got = None
    flag_sym_va = None
    want_flag_got = (got_va + flag_lit) & 0xFFFFFFFF if flag_lit is not None else None
    for off in range(rd[4], rd[4] + rd[5], 8):
        r_off, r_info = struct.unpack_from('<II', raw, off)
        if (r_info & 0xFF) != 21:  # R_ARM_GLOB_DAT
            continue
        sym_idx = r_info >> 8
        ni, val = struct.unpack_from('<II', raw, ds[4] + sym_idx * ds[9])
        end = strtab.find(b'\x00', ni)
        nm = strtab[ni:end].decode('ascii') if end >= ni else ''
        if nm == '_ZTVN10smartphone40CControllerInternalJob_FakeConnectDeviceE':
            ztv_got = r_off
        elif (want_flag_got is not None and r_off == want_flag_got
              and nm == '_ZN10smartphone27CTypesSmartphoneIntegration40CONNECTION_FLAG_REPORT_CARPLAY_SUPPORTEDE'):
            flag_sym_va = val
    if ztv_got is None:
        return None, 'missing FakeConnectJob vtable GOT entry'
    if want_flag_got is not None:
        flag_fo = v2f(loads, flag_sym_va) if flag_sym_va is not None else None
        if flag_fo is None or raw[flag_fo] != 0x40:
            return None, 'CARPLAY_SUPPORTED flag constant != 0x40'

    # Find FakeConnectJob::ctor by locating GOT offset (ztv_got - got_va) in literal pool
    # of a function that sets vtable+8 and is NOT job_dtor0 / job_delete.
    rx_start, rx_end, rx_va = rx[1], rx[1] + rx[4], rx[2]
    got_diff = ztv_got - got_va
    lit_needle = struct.pack('<I', got_diff)
    ctor_vas = []
    pos = rx_start
    while True:
        i = raw.find(lit_needle, pos, rx_end)
        if i < 0:
            break
        if (i & 3) == 0 and i >= rx_start + 64:
            # Verify preceding word is a GOT base delta (got_va - (add_pc + 8))
            got_delta = struct.unpack_from('<I', raw, i - 4)[0]
            # Scan backwards up to 64B for ADD rX, PC, rX where (add_va + 8 + got_delta) == got_va
            for back in range(8, 68, 4):
                w = struct.unpack_from('<I', raw, i - back)[0]
                if (w & 0xFFFF0FF0) == 0xE08F0000:
                    add_va = rx_va + (i - back - rx_start)
                    if ((add_va + 8 + got_delta) & 0xFFFFFFFF) == got_va:
                        # Scan backwards from add_va for PUSH {r4-r6, lr} (0xe92d4070)
                        for pback in range(4, 36, 4):
                            if struct.unpack_from('<I', raw, i - back - pback)[0] == 0xE92D4070:
                                cva = rx_va + (i - back - pback - rx_start)
                                if cva != job_dtor0 and cva != job_delete and cva not in ctor_vas:
                                    ctor_vas.append(cva)
                                break
                        break
        pos = i + 1
    if len(ctor_vas) != 1:
        return None, 'FakeConnectJob::ctor hits=%d' % len(ctor_vas)
    ctor_va = ctor_vas[0]

    # Find unique caller of ctor_va with MOV R0, #0x28 -> job_alloc
    alloc_vas = []
    mov28 = struct.pack('<I', 0xE3A00028)
    pos = rx_start
    while True:
        i = raw.find(mov28, pos, rx_end - 24)
        if i < 0:
            break
        if (i & 3) == 0:
            w_bl = struct.unpack_from('<I', raw, i + 16)[0]
            w_mov = struct.unpack_from('<I', raw, i + 12)[0]
            if w_mov == 0xE1A04000 and (w_bl >> 24) == 0xEB:
                bl_va = rx_va + (i + 16 - rx_start)
                if decode_bl(bl_va, w_bl) == ctor_va:
                    alloc_vas.append(rx_va + (i - 16 - rx_start))
        pos = i + 4
    if len(alloc_vas) != 1:
        return None, 'job_alloc hits=%d' % len(alloc_vas)
    job_alloc = alloc_vas[0]

    # 5. Resolve all 17 masked ARM signatures
    sigs = {}
    for name, hexstr in SI_SIGS:
        found = find_masked_once(raw, hexstr, rx_start, rx_end)
        if found < 0:
            return None, 'sig %s %s' % (name, 'ambiguous' if found == -2 else 'not found')
        sigs[name] = rx_va + (found - rx_start)

    # 6. Resolve handler_kick & cross-verify handler_event via prepare & cleanup BL calls
    prep_va = sigs['prepare']
    cln_va = sigs['cleanup']
    he_va = sigs['handler_event']

    def scan_bls(fn_va, reg_mov, span):
        fo = rx_start + (fn_va - rx_va)
        saw_he = False
        kicks = set()
        for k in range(8, span, 4):
            w = struct.unpack_from('<I', raw, fo + k)[0]
            if (w >> 24) == 0xEB:
                t = decode_bl(fn_va + k, w)
                if t == he_va:
                    saw_he = True
                w1 = struct.unpack_from('<I', raw, fo + k - 4)[0]
                w2 = struct.unpack_from('<I', raw, fo + k - 8)[0]
                if (w1 == 0xE3A01001 and w2 == reg_mov) or (w2 == 0xE3A01001 and w1 == reg_mov):
                    kicks.add(t)
        return saw_he, kicks

    saw_he_p, kicks_p = scan_bls(prep_va, 0xE1A00005, 0x240)
    saw_he_c, kicks_c = scan_bls(cln_va, 0xE1A00004, 0x240)
    if not (saw_he_p and saw_he_c):
        return None, 'prepare/cleanup do not both call handler_event'
    common_kicks = [x for x in kicks_p if x in kicks_c]
    if len(common_kicks) != 1:
        return None, 'handler_kick ambiguous (%d)' % len(common_kicks)
    handler_kick = common_kicks[0]

    # 7. Resolve ev_ctors[0..4] from handler_event relative BL offsets
    ev_ctors = []
    for rel in (0x0c, -0x2c, -0x60, -0x8c, -0xb4):
        va = he_va + rel
        fo = v2f(loads, va)
        if fo is None:
            return None, 'ev_ctor callsite out of range'
        w = struct.unpack_from('<I', raw, fo)[0]
        if (w >> 24) != 0xEB:
            return None, 'ev_ctor callsite not BL'
        t = decode_bl(va, w)
        if t < rx_va or t >= rx_va + rx[4]:
            return None, 'ev_ctor target outside RX'
        ev_ctors.append(t)

    # 8. Verify all 5 hook prologues are PC-relative-free and branch-free
    hooks = (
        ('prepare',        prep_va,               12, 0),
        ('cleanup',        cln_va,                16, 0),
        ('job',            job_exec,              20, 0),
        ('connect',        sigs['connect'],       24, 0),
        ('carplay_device', sigs['carplay_device'],28, 1),
    )
    displaced = {}
    for hname, hva, _, _ in hooks:
        fo = rx_start + (hva - rx_va)
        pro = check_safe_prologue(raw, fo)
        if pro is None:
            return None, 'unsafe displaced prologue for ' + hname
        displaced[hname] = pro

    return {
        'e_phoff': e_phoff,
        'phdrs': phdrs,
        'rx': rx,
        'rw': rw,
        'rearm_off': rearm_off,
        'rearm_needed': rearm_needed,
        'switchport_edits': switchport_edits,
        'hooks': hooks,
        'displaced': displaced,
        'addrs': {
            'controller_ptr': dyn_vals['controller_ptr'],
            'registration_array': dyn_vals['registration_array'],
            'listener_dispatch': sigs['listener_dispatch'],
            'job_alloc': job_alloc,
            'job_enqueue': sigs['job_enqueue'],
            'job_vtable': job_vtable,
            'job_delete': job_delete,
            'publish': sigs['publish'],
            'string_set_plt': plt_vals['string_set_plt'],
            'string_dtor_plt': plt_vals['string_dtor_plt'],
            'record_ctor': sigs['record_ctor'],
            'upsert': sigs['upsert'],
            'upsert_commit': sigs['upsert_commit'],
            'remove_phone': sigs['remove_phone'],
            'connect_fn': sigs['connect'],
            'get_state': sigs['get_state'],
            'ev_ctors': ev_ctors,
            'enum_conv': sigs['enum_conv'],
            'handler_event': he_va,
            'handler_kick': handler_kick,
            'chk_app_dev': sigs['chk_app_dev'],
            'chk_app_ok': sigs['chk_app_ok'],
            'chk_dev_app': sigs['chk_dev_app'],
        },
    }, None


def apply_si_stage2(stock_path, out_path):
    with open(stock_path, 'rb') as fp:
        raw = fp.read()
    info, err = resolve_si(raw)
    if info is None:
        return 4, {'status': 'skipped', 'reason': err}

    rx = info['rx']
    rw = info['rw']
    rw_phdr_idx = -1
    for idx, p in enumerate(info['phdrs']):
        if p[0] == 1 and (p[6] & 2) and not (p[6] & 1):
            rw_phdr_idx = idx
            break
    if rw_phdr_idx < 0:
        return 4, {'status': 'skipped', 'reason': 'no RW PT_LOAD found'}

    # Reserve 4-byte RW root in BSS tail and place 1-page R+X cave right after
    root_va = align(rw[2] + rw[5], 16)
    cave_va = align(root_va + 4, PAGE)
    # Keep page congruence: (cave_off - cave_va) % 0x1000 == 0
    cave_off = align(len(raw), PAGE)
    rw_memsz_new = (root_va + 4) - rw[2]

    a = info['addrs']
    header_words = [
        SI_MAGIC, SI_ABI, 33 * 4, 0,  # magic, abi, header_size, crc32 placeholder
        cave_va, root_va,
        a['controller_ptr'], a['registration_array'], a['listener_dispatch'],
        a['job_alloc'], a['job_enqueue'], a['job_vtable'], a['job_delete'],
        a['publish'], a['string_set_plt'], a['string_dtor_plt'],
        a['record_ctor'], a['upsert'], a['upsert_commit'], a['remove_phone'],
        a['connect_fn'], a['get_state'],
        a['ev_ctors'][0], a['ev_ctors'][1], a['ev_ctors'][2], a['ev_ctors'][3], a['ev_ctors'][4],
        a['enum_conv'], a['handler_event'], a['handler_kick'],
        a['chk_app_dev'], a['chk_app_ok'], a['chk_dev_app'],
    ]
    hdr_bytes = bytearray(struct.pack('<33I', *header_words))
    crc = ieee_crc32(hdr_bytes)
    struct.pack_into('<I', hdr_bytes, 12, crc)

    cave = bytearray(PAGE)
    cave[0:len(hdr_bytes)] = hdr_bytes

    cursor = 0x100
    edits = []
    if info['rearm_needed']:
        edits.append((info['rearm_off'], REARM_NEW))
    if info['switchport_edits']:
        edits.extend(info['switchport_edits'])

    hook_vas = {}
    for hname, hva, slot_off, consumed_res in info['hooks']:
        code = build_hook_trampoline(
            slot_off, hva, cave_va + cursor, root_va,
            info['displaced'][hname], consumed_res,
        )
        cave[cursor:cursor + len(code)] = code
        hook_vas[hname] = cave_va + cursor
        b_word = enc_b(hva, cave_va + cursor)
        fo = rx[1] + (hva - rx[2])
        edits.append((fo, struct.pack('<3I', b_word, b_word, b_word)))
        cursor = align(cursor + len(code), 16)
    if cursor > PAGE:
        raise ValueError('SI cave overflow')

    # Replace PHDR[0] (PT_ARM_EXIDX) in place with R+X cave PT_LOAD and update RW p_memsz
    hook_phdr = struct.pack('<8I', 1, cave_off, cave_va, cave_va, PAGE, PAGE, 5, PAGE)
    edits.append((info['e_phoff'], hook_phdr))
    edits.append((info['e_phoff'] + rw_phdr_idx * 32 + 20, struct.pack('<I', rw_memsz_new)))
    edits.sort()

    for i in range(len(edits) - 1):
        if edits[i][0] + len(edits[i][1]) > edits[i + 1][0]:
            raise ValueError('overlapping SI edits')

    view = memoryview(raw)
    pos = 0
    with open(out_path, 'wb') as out:
        for at, data in edits:
            if at > pos:
                out.write(view[pos:at])
            out.write(data)
            pos = at + len(data)
        if pos < len(raw):
            out.write(view[pos:])
        pad = cave_off - len(raw)
        if pad:
            out.write(b'\x00' * pad)
        out.write(cave)

    del view, raw
    gc.collect()
    return 0, {
        'status': 'patched',
        'abi': SI_ABI,
        'cave_va': hex(cave_va),
        'root_va': hex(root_va),
        'crc32': hex(crc),
        'controller_ptr': hex(a['controller_ptr']),
        'job_alloc': hex(a['job_alloc']),
    }


def check_si(si_path):
    if stat_reg(si_path) is None:
        return 4, {'status': 'skipped', 'reason': 'missing smartphone_integrator'}
    bak = si_path + '.carplay-stock'
    src = bak if stat_reg(bak) is not None else si_path
    with open(src, 'rb') as fp:
        raw = fp.read()
    info, err = resolve_si(raw)
    del raw
    gc.collect()
    if info is None:
        return 4, {'status': 'skipped', 'reason': err}
    return 0, {
        'status': 'ready',
        'source': src,
        'controller_ptr': hex(info['addrs']['controller_ptr']),
        'job_alloc': hex(info['addrs']['job_alloc']),
    }


def main(argv):
    try:
        if len(argv) == 3 and argv[1] == 'check':
            rc, res = check_si(argv[2])
        elif len(argv) == 4 and argv[1] == 'patch':
            rc, res = apply_si_stage2(argv[2], argv[3])
        else:
            print('usage: si_wireless_patcher.py check SI_BIN | patch STOCK_SI OUT_SI')
            return 1
        print(json.dumps(res))
        return rc
    except Exception as err:
        print('si_wireless_patcher error: ' + str(err))
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
