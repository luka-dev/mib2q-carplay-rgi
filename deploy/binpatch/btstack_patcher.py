"""Firmware-agnostic on-device btstack graft patcher (CPython + M.I.B. MicroPython).

Resolves all 13 libc PLT imports (.rel.plt + .plt), the `bt` SDK context GOT slot
(.rel.dyn), and all 21 Blue SDK / hook sites (unique masked ARM signatures) directly
from the target unit's own stock btstack binary, then relocates the ~15 KB PIC
btstack_graft.bin blob into appended RX + RW PT_LOAD segments.

Exit codes:
  0 - ready / patched
  3 - already patched with current graft blob
  4 - foreign/unsupported btstack (fail-closed; skip wireless cleanly)
  1 - invalid arguments, corrupt payload, or I/O error
"""
import gc
import os
import sys

try:
    import struct
except ImportError:
    import ustruct as struct

try:
    import hashlib
except ImportError:
    import uhashlib as hashlib
try:
    import binascii
except ImportError:
    import ubinascii as binascii
try:
    import json
except ImportError:
    import ujson as json

GRAFT_MAGIC = 0x58475442  # 'BTGX'
GRAFT_ABI = 2
HOOK_OP_EXPECTED = 0xE5D53764      # ldrb r3, [r5, #0x764]
EIR_HOOK_OP_EXPECTED = 0xE5C6040C  # strb r0, [r6, #0x40c]

PLT_NAMES = (
    'pthread_create', 'socket', 'connect', 'poll', 'send', 'recv',
    'open64', 'write', 'unlink', 'close', 'usleep', 'slogf', 'clock_gettime',
)

SDK_ORDER = (
    'sdk_lock', 'sdk_unlock', 'sdp_query', 'rf_open', 'rf_owned',
    'cmgr_remote', 'rf_register', 'rf_deregister', 'sdp_add', 'sdp_remove',
    'eir_request', 'rf_accept', 'rf_disconnect', 'rf_send', 'rf_max_payload',
    'rf_credit', 'cmgr_register', 'cmgr_create_link', 'cmgr_remove_link',
)

# (name, target_byte_offset_in_sig, raw_arm_words_hex)
# B/BL/BLX-imm (bits 27..25 == 101) and PC-relative LDR/STR (Rn == 15) are masked automatically.
BT_SIGS = (
    ('HOOK', 8, '010053e3650000da6437d5e5000053e30900000a060094e7f833d0e1030053e3'),
    ('EIR_HOOK', 8, '0710a0e10020a0e10c04c6e50000a0e3b0ca02eb088094e7f833d8e1010053e3'),
    ('sdk_lock', 0, '10402de908d04de291ffffeb68c09fe50cc08fe004e090e50040a0e100005ee30800000a0e00a0e19173faeb000050e30100001a08d08de21080bde808d08de21040bde84b76faea30109fe50e00a0e12c209fe53a30a0e304e08de501108ce0'),
    ('sdk_unlock', 0, '10402de908d04de2b4ffffeb68c09fe50cc08fe004e090e50040a0e100005ee30800000a0e00a0e1be75faeb000050e30100001a08d08de21080bde808d08de21040bde8c273faea30109fe50e00a0e12c209fe53b30a0e304e08de501108ce0'),
    ('sdp_query', 0, '70402de9016071e20060a0330040a0e108d04de20150a0e141a502eb000054e3'),
    ('rf_open', 0, 'f0472de9008050e2cc449fe520d04de20170a0e10250a0e104408fe01100000a'),
    ('rf_owned', 0, '04402de55dc0d0e5f84a00e358309fe55e10d0e5cc250ce3940c0ce04c409fe5'),
    ('cmgr_remote', 0, '10402de90040a0e1abde00eb0400a0e1f9ffffeb000050e30040a0010c309415'),
    ('rf_register', 0, '70402de9004050e20150a0e10260a0e10a00000a083094e5000053e30700000a'),
    ('rf_deregister', 0, '70402de9005050e20140a0e10900000a083095e5000053e30600000a000051e3'),
    ('sdp_add', 0, 'f0412de9fc409fe5005050e204408fe00200000a16f6ffeb000050e30200001a'),
    ('sdp_remove', 0, '70402de9005050e268409fe504408fe01240a0030b00000ad2cb01eb58309fe584010be30510a0e11b0040e3033094e7'),
    ('eir_request', 0, '10402de948409fe5157b02eb44309fe5e0280be304408fe03c109fe5033094e7'),
    ('rf_accept', 0, '70402de90150a0e10040a0e1b02cfeeb000050e31260a0030100001a0600a0e1'),
    ('rf_disconnect', 0, '70402de90050a0e1822cfeebb0409fe504408fe0000050e31240a0030100001a'),
    ('rf_send', 0, 'f0412de90170a0e10050a0e1012dfeeb24419fe504408fe0000050e33000000a'),
    ('rf_max_payload', 0, '70402de90050a0e1632dfeebcc409fe504408fe0000050e30040a0010100001a0400a0e17080bde8220c00eb0500a0e1652dfeeb000050e31900000a5c30d5e5'),
    ('rf_credit', 0, '70402de90160a0e10050a0e1282dfeeb000050e31240a0030100001a0400a0e1'),
    ('cmgr_register', 0, 'f0472de9005050e2b0409fe50160a0e104408fe00e00000a000051e30c00000a'),
    ('cmgr_create_link', 0, '000051e330402de90050a0e10cd04de20a00000a0620a0e30d00a0e1ec4dfbeb'),
    ('cmgr_remove_link', 0, '70402de9004050e2d0509fe51260a00305508fe00900000aebdb00ebc0009fe5'),
)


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


def sha256_bytes(data):
    h = hashlib.sha256()
    h.update(data)
    return binascii.hexlify(h.digest()).decode()


def align(val, boundary):
    return (val + boundary - 1) & ~(boundary - 1)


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


def enc_b(src_va, dst_va):
    delta = dst_va - src_va - 8
    if delta % 4 != 0 or delta < -(1 << 25) or delta >= (1 << 25):
        raise ValueError('ARM branch out of range')
    return 0xEA000000 | ((delta >> 2) & 0xFFFFFF)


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
                    return -2  # multiple matches
                found = base
        pos = idx + 1
    return found


def parse_elf32(raw):
    if len(raw) < 52 or raw[:4] != b'\x7fELF' or raw[4] != 1 or raw[5] != 1:
        raise ValueError('not a 32-bit LE ELF')
    e_type, e_machine = struct.unpack_from('<HH', raw, 16)
    if e_type != 2 or e_machine != 40:  # ET_EXEC, EM_ARM
        raise ValueError('not an ARM32 ET_EXEC')
    e_phoff, e_shoff = struct.unpack_from('<II', raw, 28)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHHHH', raw, 42)
    if e_phentsize != 32 or e_phnum < 4:
        raise ValueError('unexpected ELF PHDR layout')
    phdrs = [list(struct.unpack_from('<8I', raw, e_phoff + i * 32)) for i in range(e_phnum)]
    secs = {}
    shdrs = []
    if e_shoff and e_shnum and e_shentsize == 40:
        shdrs = [struct.unpack_from('<10I', raw, e_shoff + i * 40) for i in range(e_shnum)]
        shstr = raw[shdrs[e_shstrndx][4]:shdrs[e_shstrndx][4] + shdrs[e_shstrndx][5]]
        for sh in shdrs:
            end = shstr.find(b'\x00', sh[0])
            nm = shstr[sh[0]:end].decode('ascii') if end >= sh[0] else ''
            if nm:
                secs[nm] = sh
    return e_phoff, phdrs, shdrs, secs


def has_current_graft(raw, expected_blob_sha=None):
    try:
        _, phdrs, _, _ = parse_elf32(raw)
    except Exception:
        return False
    for p in phdrs:
        if p[0] == 1 and (p[6] & 1) and p[4] >= 16:
            for delta in (0, 0x200):
                off = p[1] + delta
                if off + 16 <= len(raw):
                    m, abi = struct.unpack_from('<II', raw, off)
                    if m == GRAFT_MAGIC and abi == GRAFT_ABI:
                        return True
    return False


def resolve_btstack(raw):
    try:
        e_phoff, phdrs, shdrs, secs = parse_elf32(raw)
    except ValueError as err:
        return None, str(err)
    loads = [p for p in phdrs if p[0] == 1]
    if len(loads) != 2:
        return None, 'expected 2 stock PT_LOADs, got %d' % len(loads)
    rx, rw = loads[0], loads[1]
    if not (rx[6] & 1) or (rw[6] & 1):
        return None, 'unexpected PT_LOAD flags'
    if '.dynsym' not in secs or '.rel.plt' not in secs or '.plt' not in secs or '.rel.dyn' not in secs:
        return None, 'missing dynamic ELF sections'

    # 1. Resolve 13 libc PLT stubs from .rel.plt + .plt
    rp = secs['.rel.plt']
    plt_va = secs['.plt'][3]
    ds = shdrs[rp[6]]
    st = shdrs[ds[6]]
    strtab = raw[st[4]:st[4] + st[5]]
    plt_want = set(PLT_NAMES)
    plt_addrs = {}
    idx = 0
    for off in range(rp[4], rp[4] + rp[5], 8):
        r_off, r_info = struct.unpack_from('<II', raw, off)
        sym_idx = r_info >> 8
        ni = struct.unpack_from('<I', raw, ds[4] + sym_idx * ds[9])[0]
        end = strtab.find(b'\x00', ni)
        nm = strtab[ni:end].decode('ascii') if end >= ni else ''
        if nm in plt_want:
            plt_addrs[nm] = plt_va + 20 + 12 * idx
        idx += 1
    if len(plt_addrs) != len(PLT_NAMES):
        missing = [k for k in PLT_NAMES if k not in plt_addrs]
        return None, 'missing PLT symbols: ' + ','.join(missing)

    # 2. Resolve `bt` GOT slot (LOCAL_SDK_CONTEXT) from .rel.dyn
    rd = secs['.rel.dyn']
    bt_ctx = None
    for off in range(rd[4], rd[4] + rd[5], 8):
        r_off, r_info = struct.unpack_from('<II', raw, off)
        if (r_info & 0xFF) != 21:  # R_ARM_GLOB_DAT
            continue
        sym_idx = r_info >> 8
        ni = struct.unpack_from('<I', raw, ds[4] + sym_idx * ds[9])[0]
        end = strtab.find(b'\x00', ni)
        nm = strtab[ni:end].decode('ascii') if end >= ni else ''
        if nm == 'bt':
            if bt_ctx is not None:
                return None, 'multiple bt GLOB_DAT entries'
            bt_ctx = r_off
    if bt_ctx is None:
        return None, 'missing bt GLOB_DAT symbol'

    # 3. Resolve all 21 Blue SDK functions & hook sites by unique masked ARM sigs
    rx_start, rx_end, rx_va = rx[1], rx[1] + rx[4], rx[2]
    addrs = {}
    for name, targ_off, hexstr in BT_SIGS:
        pos = find_masked_once(raw, hexstr, rx_start, rx_end)
        if pos < 0:
            return None, 'sig %s %s' % (name, 'ambiguous' if pos == -2 else 'not found')
        addrs[name] = rx_va + (pos - rx_start) + targ_off

    # 4. Verify exact displaced instructions at HOOK and EIR_HOOK
    hook_fo = rx_start + (addrs['HOOK'] - rx_va)
    eir_fo = rx_start + (addrs['EIR_HOOK'] - rx_va)
    if struct.unpack_from('<I', raw, hook_fo)[0] != HOOK_OP_EXPECTED:
        return None, 'unexpected HOOK opcode'
    if struct.unpack_from('<I', raw, eir_fo)[0] != EIR_HOOK_OP_EXPECTED:
        return None, 'unexpected EIR_HOOK opcode'

    # 5. Cross-check: RF_REGISTER+0x4c calls sdk_lock, +0x78 calls sdk_unlock
    rf_fo = rx_start + (addrs['rf_register'] - rx_va)
    w_lock = struct.unpack_from('<I', raw, rf_fo + 0x4c)[0]
    w_unlk = struct.unpack_from('<I', raw, rf_fo + 0x78)[0]
    if ((w_lock >> 24) != 0xEB or decode_bl(addrs['rf_register'] + 0x4c, w_lock) != addrs['sdk_lock']):
        return None, 'RF_REGISTER sdk_lock cross-check failed'
    if ((w_unlk >> 24) != 0xEB or decode_bl(addrs['rf_register'] + 0x78, w_unlk) != addrs['sdk_unlock']):
        return None, 'RF_REGISTER sdk_unlock cross-check failed'

    return {
        'e_phoff': e_phoff,
        'phdrs': phdrs,
        'rx': rx,
        'rw': rw,
        'bt_ctx': bt_ctx,
        'sdk': addrs,
        'plt': plt_addrs,
    }, None


def load_blob(blob_dir):
    with open(blob_dir + '/btstack_graft.json') as fp:
        meta = json.load(fp)
    with open(blob_dir + '/btstack_graft.bin', 'rb') as fp:
        blob = bytearray(fp.read())
    if sha256_bytes(blob) != meta['sha256']:
        raise ValueError('btstack_graft.bin SHA mismatch')
    magic, abi = struct.unpack_from('<II', blob, 0)
    if magic != GRAFT_MAGIC or abi != GRAFT_ABI:
        raise ValueError('invalid btstack_graft.bin header')
    return meta, blob


def apply_graft(blob_dir, stock_path, out_path):
    meta, blob = load_blob(blob_dir)
    with open(stock_path, 'rb') as fp:
        raw = fp.read()
    info, err = resolve_btstack(raw)
    if info is None:
        return 4, {'status': 'skipped', 'reason': err}

    phdrs = [list(p) for p in info['phdrs']]
    rx, rw = info['rx'], info['rw']
    new_phnum = len(phdrs) + 2
    phdr_bytes_len = new_phnum * 32

    # Pick where relocated PHDR table lives:
    # - Prefer trailing zero gap between RX and RW (exact proven QNX layout on 5-PHDR images).
    # - If gap is too small (e.g. 6-PHDR CN_P1404), place PHDR table at the start of the
    #   new RX PT_LOAD (0x200-byte prefix before the blob).
    rx_end = rx[1] + rx[4]
    rw_start = rw[1]
    gap = rw_start - rx_end
    use_gap = (gap >= phdr_bytes_len and raw[rx_end:rx_end + phdr_bytes_len] == b'\x00' * phdr_bytes_len)

    code_off = align(len(raw), 0x1000)
    code_load_va = align(rw[2] + rw[5], 0x1000)
    if (code_off - code_load_va) & 0xFFF:
        raise ValueError('LOAD page congruence error')

    blob_prefix = 0 if use_gap else 0x200
    blob_va = code_load_va + blob_prefix
    code_seg_size = blob_prefix + len(blob)
    state_off = align(code_off + code_seg_size, 0x1000)
    state_va = align(code_load_va + code_seg_size, 0x1000)
    state_bytes = int(meta['state_bytes'])

    # Relocate R_ARM_RELATIVE entries inside blob for blob_va
    for rel_off in meta.get('relocs') or ():
        v = struct.unpack_from('<I', blob, rel_off)[0]
        struct.pack_into('<I', blob, rel_off, (v + blob_va) & 0xFFFFFFFF)

    # Populate GraftTable at offset 0 of blob
    hook_va = info['sdk']['HOOK']
    eir_va = info['sdk']['EIR_HOOK']
    struct.pack_into(
        '<IIIIIII', blob, 8,
        blob_va, state_va,
        meta['hook_entry_off'], meta['eir_entry_off'],
        meta['hook_resume_off'], meta['eir_resume_off'],
        info['bt_ctx'],
    )
    off = 36
    for name in SDK_ORDER:
        struct.pack_into('<I', blob, off, info['sdk'][name])
        off += 4
    for name in PLT_NAMES:
        struct.pack_into('<I', blob, off, info['plt'][name])
        off += 4

    # Patch trampoline resume literals
    struct.pack_into('<I', blob, meta['hook_resume_off'], hook_va + 4)
    struct.pack_into('<I', blob, meta['eir_resume_off'], eir_va + 4)

    # Update PHDRs
    if use_gap:
        new_phoff = rx_end
        new_phva = rx[2] + (rx_end - rx[1])
    else:
        new_phoff = code_off
        new_phva = code_load_va

    for p in phdrs:
        if p[0] == 6:  # PT_PHDR
            p[1] = new_phoff
            p[2] = p[3] = new_phva
            p[4] = p[5] = phdr_bytes_len
        elif use_gap and p[0] == 1 and (p[6] & 1):  # extend original RX LOAD to cover gap PHDRs
            p[4] = p[5] = (rx_end - rx[1]) + phdr_bytes_len

    phdrs.append([1, code_off, code_load_va, code_load_va, code_seg_size, code_seg_size, 5, 0x1000])
    phdrs.append([1, state_off, state_va, state_va, 0, state_bytes, 6, 0x1000])
    phdr_blob = b''.join(struct.pack('<8I', *p) for p in phdrs)

    # Prepare sparse header/branch edits on original file bytes (no full 2x bytearray copy!)
    hook_fo = rx[1] + (hook_va - rx[2])
    eir_fo = rx[1] + (eir_va - rx[2])
    b_hook = struct.pack('<I', enc_b(hook_va, blob_va + meta['hook_entry_off']))
    b_eir = struct.pack('<I', enc_b(eir_va, blob_va + meta['eir_entry_off']))

    edits = [
        (28, struct.pack('<I', new_phoff)),
        (44, struct.pack('<H', new_phnum)),
        (hook_fo, b_hook),
        (eir_fo, b_eir),
    ]
    if use_gap:
        edits.append((new_phoff, phdr_blob))
    edits.sort()

    # Verify non-overlapping edits
    for i in range(len(edits) - 1):
        if edits[i][0] + len(edits[i][1]) > edits[i + 1][0]:
            raise ValueError('overlapping btstack edits')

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
        pad1 = code_off - len(raw)
        if pad1:
            out.write(b'\x00' * pad1)
        if not use_gap:
            out.write(phdr_blob)
            out.write(b'\x00' * (blob_prefix - len(phdr_blob)))
        out.write(blob)
        pad2 = state_off - (code_off + code_seg_size)
        if pad2:
            out.write(b'\x00' * pad2)

    del view, raw
    gc.collect()
    return 0, {
        'status': 'patched',
        'code_va': hex(code_load_va),
        'blob_va': hex(blob_va),
        'state_va': hex(state_va),
        'hook_va': hex(hook_va),
        'eir_va': hex(eir_va),
        'bt_ctx': hex(info['bt_ctx']),
        'phdr_in_gap': use_gap,
    }


def check_btstack(blob_dir, bt_path):
    load_blob(blob_dir)
    if stat_reg(bt_path) is None:
        return 4, {'status': 'skipped', 'reason': 'missing btstack'}
    bak = bt_path + '.carplay-stock'
    src = bak if stat_reg(bak) is not None else bt_path
    with open(src, 'rb') as fp:
        raw = fp.read()
    info, err = resolve_btstack(raw)
    del raw
    gc.collect()
    if info is None:
        return 4, {'status': 'skipped', 'reason': err}
    return 0, {'status': 'ready', 'source': src, 'hook_va': hex(info['sdk']['HOOK']), 'bt_ctx': hex(info['bt_ctx'])}


def main(argv):
    try:
        if len(argv) == 4 and argv[1] == 'check':
            rc, res = check_btstack(argv[2], argv[3])
        elif len(argv) == 5 and argv[1] == 'patch':
            rc, res = apply_graft(argv[2], argv[3], argv[4])
        else:
            print('usage: btstack_patcher.py check BLOB_DIR BT_BIN | patch BLOB_DIR STOCK_BT OUT_BT')
            return 1
        print(json.dumps(res))
        return rc
    except Exception as err:
        print('btstack_patcher error: ' + str(err))
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
