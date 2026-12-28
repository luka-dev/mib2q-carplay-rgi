"""Firmware-agnostic Wi-Fi latency driver patcher & stock rollback (CPython + MicroPython).

Patches the target unit's own stock devnp-mrvl_wlan-sdiorm.so on-device using:
  - 12 dynamic symbols + 10 FNV-1a guards resolved from the unit's own /sbin/io-pkt-v6-hc
    via PT_DYNAMIC (DT_SYMTAB/DT_STRTAB/DT_HASH; works on stripped IFS binaries too);
  - 9 functions resolved by .symtab name in devnp-mrvl_wlan-sdiorm.so with exact
    instruction verification at every hook & inline patch site (fail-closed!).

Never restarts a process or the HU. Unknown or foreign binaries are left untouched
(exit code 4 = skipped). Upgrade-safe and idempotent: always patches from .carplay-stock
if already installed, and skips rewriting when output SHA-256 already matches.

Exit codes:
  0 - ready (check) / installed / restored
  3 - already up-to-date (install/check) or already stock (restore)
  4 - foreign/unsupported driver or io-pkt (skipped cleanly; stock preserved)
  1 - corrupt staged resource, lock conflict, or I/O error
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

WL_CONFIG_MAGIC = 0x584C574D  # 'MWLX'
WL_CONFIG_ABI = 1
PAGE = 0x1000

IOPKT_NEEDED = (
    'pthread_mutex_lock', 'pthread_mutex_unlock', 'pthread_mutex_trylock',
    'dlsym', 'dlopen', 'hardclock_ticks', 'hz', 'stk_context_callback_2',
    'callout_init', 'callout_reset', 'callout_stop', 'softclock',
)
IOPKT_GUARD_ORDER = (
    'pthread_mutex_lock', 'pthread_mutex_unlock', 'pthread_mutex_trylock',
    'dlsym', 'dlopen', 'callout_init', 'callout_reset', 'callout_stop',
    'softclock', 'stk_context_callback_2',
)
THUNK_IMPORTS = ('pthread_mutex_lock', 'pthread_mutex_unlock', 'pthread_mutex_trylock', 'dlsym', 'dlopen')

ENTRY_SYMS = (
    ('rx',     'mlan_11n_rxreorder_pkt',             'wl_rx_runtime_receive'),
    ('create', 'wlan_cmd_11n_addba_rspgen',          'wl_rx_runtime_create'),
    ('delete', 'wlan_11n_delete_rxreorder_tbl_entry','wl_rx_runtime_delete'),
    ('flush',  'wlan_flush_data',                    'wl_rx_runtime_flush'),
    ('attach', 'mrvl_attach',                        'wl_tx_runtime_attach'),
    ('detach', 'mrvl_detach',                        'wl_tx_runtime_detach'),
)

ORIG_EXPIRY = binascii.unhexlify('012082e20c0094e5022aa0e1222aa0e1')
ORIG_WINDOW = binascii.unhexlify('14a091e502005ae118a091a5030000aa02a06ae0183091e503005ae103a0a0a1')
ORIG_HARDEN = binascii.unhexlify('0500000a')
ORIG_RX_TAIL = binascii.unhexlify('2430d5e5')  # ldrb r3, [r5, #36]
ORIG_TX_GATE = binascii.unhexlify('0700001a')  # bne +0x24
ORIG_TX_R6_24 = binascii.unhexlify('182096e5') # ldr r2, [r6, #24]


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


def sha256_file(path):
    if stat_reg(path) is None:
        raise ValueError('missing file: ' + path)
    h = hashlib.sha256()
    with open(path, 'rb') as fp:
        while True:
            chunk = fp.read(16384)
            if not chunk:
                break
            h.update(chunk)
    return binascii.hexlify(h.digest()).decode()


def align(val, boundary=PAGE):
    return (val + boundary - 1) & ~(boundary - 1)


def fnv1a(data):
    h = 2166136261
    for v in data:
        h = ((h ^ v) * 16777619) & 0xFFFFFFFF
    return h


def enc_branch(src_va, dst_va, link=False, cond=14):
    delta = dst_va - src_va - 8
    if (delta & 3) != 0 or delta < -(1 << 25) or delta >= (1 << 25):
        raise ValueError('ARM branch range/alignment')
    op = 0x0B000000 if link else 0x0A000000
    return struct.pack('<I', (cond << 28) | op | ((delta >> 2) & 0xFFFFFF))


def chmod755(path):
    if hasattr(os, 'chmod'):
        os.chmod(path, 0o755)
    else:
        quoted = "'" + path.replace("'", "'\"'\"'") + "'"
        if os.system('chmod 755 ' + quoted):
            raise ValueError('chmod failed: ' + path)


def sync():
    if hasattr(os, 'sync'):
        os.sync()
    elif os.system('sync'):
        raise ValueError('sync failed')


def load_resources(directory):
    mpath = directory + '/payload_manifest.json'
    if stat_reg(mpath) is None:
        raise ValueError('missing Wi-Fi payload_manifest.json')
    with open(mpath) as fp:
        meta = json.load(fp)
    if meta.get('magic') != 'MWLX' or meta.get('abi_version') != WL_CONFIG_ABI:
        raise ValueError('unsupported Wi-Fi payload manifest')
    with open(directory + '/wifi_code.bin', 'rb') as fp:
        code = bytearray(fp.read())
    with open(directory + '/wifi_state.bin', 'rb') as fp:
        state = bytearray(fp.read())
    if sha256_bytes(code) != meta['code_sha256']:
        raise ValueError('wifi_code.bin SHA mismatch')
    if sha256_bytes(state) != meta['state_init_sha256']:
        raise ValueError('wifi_state.bin SHA mismatch')
    return meta, code, state


def v2f(loads, va, size=1):
    found = None
    for p in loads:
        if p[2] <= va and va + size <= p[2] + p[4]:
            if found is not None:
                return None
            found = p[1] + (va - p[2])
    return found


def resolve_iopkt(stack_path):
    """Resolve all 12 symbols and 10 FNV-1a guards via PT_DYNAMIC (works on stripped IFS)."""
    if stat_reg(stack_path) is None:
        return None, 'missing io-pkt at ' + stack_path
    with open(stack_path, 'rb') as fp:
        raw = fp.read()
    if len(raw) < 52 or raw[:4] != b'\x7fELF' or raw[4] != 1 or raw[5] != 1:
        return None, 'io-pkt is not 32-bit LE ELF'
    e_type, e_machine = struct.unpack_from('<HH', raw, 16)
    if e_type != 2 or e_machine != 40:
        return None, 'io-pkt is not ARM32 ET_EXEC'
    e_phoff = struct.unpack_from('<I', raw, 28)[0]
    e_phentsize, e_phnum = struct.unpack_from('<HH', raw, 42)
    if e_phentsize != 32 or e_phnum < 2:
        return None, 'unexpected io-pkt PHDRs'
    phdrs = [struct.unpack_from('<8I', raw, e_phoff + i * 32) for i in range(e_phnum)]
    loads = [p for p in phdrs if p[0] == 1]
    dyn = None
    for p in phdrs:
        if p[0] == 2:
            dyn = p
            break
    if dyn is None:
        return None, 'io-pkt missing PT_DYNAMIC'

    tags = {}
    for off in range(dyn[1], dyn[1] + dyn[4], 8):
        tag, val = struct.unpack_from('<II', raw, off)
        if tag == 0:
            break
        tags[tag] = val
    for req in (4, 5, 6, 10, 11):  # DT_HASH, DT_STRTAB, DT_SYMTAB, DT_STRSZ, DT_SYMENT
        if req not in tags:
            return None, 'io-pkt missing dynamic tag %d' % req

    h_off = v2f(loads, tags[4], 8)
    str_off = v2f(loads, tags[5], tags[10])
    sym_off = v2f(loads, tags[6], tags[11])
    if h_off is None or str_off is None or sym_off is None:
        return None, 'io-pkt dynamic tables not file-backed'
    nbucket, nchain = struct.unpack_from('<II', raw, h_off)
    syment = tags[11]
    strtab = raw[str_off:str_off + tags[10]]
    want = set(IOPKT_NEEDED)
    syms = {}
    for i in range(nchain):
        ni, val, sz, info, other, shndx = struct.unpack_from('<IIIBBH', raw, sym_off + i * syment)
        if not val:
            continue
        end = strtab.find(b'\x00', ni)
        nm = strtab[ni:end].decode('ascii') if end >= ni else ''
        if nm in want:
            syms[nm] = (val, sz)
    if len(syms) != len(IOPKT_NEEDED):
        missing = [k for k in IOPKT_NEEDED if k not in syms]
        return None, 'io-pkt missing symbols: ' + ','.join(missing)

    guards = []
    for name in IOPKT_GUARD_ORDER:
        va, sz = syms[name]
        if sz == 0 and name in THUNK_IMPORTS:
            sz = 12
        if sz == 0 or sz > 65536:
            return None, 'invalid io-pkt symbol size for ' + name
        fo = v2f(loads, va, sz)
        if fo is None:
            return None, 'io-pkt symbol not file-backed: ' + name
        guards.append((va, sz, fnv1a(raw[fo:fo + sz])))

    del raw
    gc.collect()
    return {'syms': {k: v[0] for k, v in syms.items()}, 'guards': guards}, None


def parse_driver_elf(raw):
    if len(raw) < 52 or raw[:4] != b'\x7fELF' or raw[4] != 1 or raw[5] != 1:
        return None, 'driver is not 32-bit LE ELF'
    e_type, e_machine = struct.unpack_from('<HH', raw, 16)
    if e_type != 3 or e_machine != 40:  # ET_DYN, EM_ARM
        return None, 'driver is not ARM32 ET_DYN'
    e_phoff, e_shoff = struct.unpack_from('<II', raw, 28)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHHHH', raw, 42)
    if e_phentsize != 32 or e_shentsize != 40 or not e_shoff or not e_shnum:
        return None, 'unexpected driver ELF headers'
    phdrs = [list(struct.unpack_from('<8I', raw, e_phoff + i * 32)) for i in range(e_phnum)]
    shdrs = [struct.unpack_from('<10I', raw, e_shoff + i * 40) for i in range(e_shnum)]
    shstr = raw[shdrs[e_shstrndx][4]:shdrs[e_shstrndx][4] + shdrs[e_shstrndx][5]]
    secs = {}
    sec_idx = {}
    for i, sh in enumerate(shdrs):
        end = shstr.find(b'\x00', sh[0])
        nm = shstr[sh[0]:end].decode('ascii') if end >= sh[0] else ''
        if nm:
            secs[nm] = sh
            sec_idx[nm] = i
    return {
        'e_phoff': e_phoff, 'e_shoff': e_shoff,
        'phdrs': phdrs, 'shdrs': shdrs, 'secs': secs, 'sec_idx': sec_idx,
    }, None


def is_patched_driver(raw):
    parsed, _ = parse_driver_elf(raw)
    if not parsed:
        return False
    for p in parsed['phdrs']:
        if p[0] == 1 and (p[6] & 1) and p[4] >= 0x220:
            off = p[1] + 0x200 + 20  # wl_patch_cfg right after wl_native_base (20 bytes)
            if off + 8 <= len(raw):
                m, abi = struct.unpack_from('<II', raw, off)
                if m == WL_CONFIG_MAGIC and abi == WL_CONFIG_ABI:
                    return True
    return False


def resolve_driver(raw):
    parsed, err = parse_driver_elf(raw)
    if parsed is None:
        return None, err
    phdrs = parsed['phdrs']
    secs = parsed['secs']
    loads = [p for p in phdrs if p[0] == 1]
    if len(loads) != 2:
        return None, 'expected 2 stock PT_LOADs, got %d' % len(loads)
    for req in ('.symtab', '.dynamic', '.hash', '.note.gnu.build-id'):
        if req not in secs:
            return None, 'driver missing section ' + req

    note_seg = None
    for p in phdrs:
        if p[0] == 4 and p[1] == 0xF4:
            note_seg = p
            break
    if note_seg is None:
        return None, 'driver missing expected PT_NOTE at 0xf4'
    if (len(phdrs) + 2) * 32 > 512:
        return None, 'PHDR prefix would exceed 512B'

    # Parse .symtab
    st = secs['.symtab']
    sb = raw[parsed['shdrs'][st[6]][4]:parsed['shdrs'][st[6]][4] + parsed['shdrs'][st[6]][5]]
    want_syms = {
        'mlan_11n_rxreorder_pkt', 'wlan_cmd_11n_addba_rspgen',
        'wlan_11n_delete_rxreorder_tbl_entry', 'wlan_flush_data',
        'wlan_11n_dispatch_pkt_until_start_win', 'wlan_11n_get_rxreorder_tbl',
        'mrvl_attach', 'mrvl_detach', 'moal_send_packet_complete',
    }
    syms = {}
    for off in range(st[4], st[4] + st[5], st[9]):
        ni, val, sz, info, other, shndx = struct.unpack_from('<IIIBBH', raw, off)
        if not val or shndx == 0:
            continue
        end = sb.find(b'\x00', ni)
        nm = sb[ni:end].decode('ascii') if end >= ni else ''
        if nm in want_syms:
            syms[nm] = val
    if len(syms) != len(want_syms):
        missing = [k for k in sorted(want_syms) if k not in syms]
        return None, 'driver missing symbols: ' + ','.join(missing)

    # Verify all 6 entry functions begin with safe PUSH (no PC)
    entry_insns = {}
    for key, sname, _ in ENTRY_SYMS:
        va = syms[sname]
        fo = v2f(loads, va, 4)
        if fo is None:
            return None, 'entry not file-backed: ' + sname
        w = struct.unpack_from('<I', raw, fo)[0]
        if (w >> 16) != 0xE92D or (w & 0x8000):
            return None, 'unsafe entry prologue (not push without pc): ' + sname
        entry_insns[key] = (va, fo, w)

    # Verify all inline sites byte-identically
    rx_tail_va = syms['mlan_11n_rxreorder_pkt'] + 0x3A0
    tx_gate_va = syms['moal_send_packet_complete'] + 0x11C
    tx_req_va = syms['moal_send_packet_complete'] + 0x13C
    expiry_va = syms['wlan_flush_data'] + 0x6C
    window_va = syms['wlan_11n_dispatch_pkt_until_start_win'] + 0x18
    harden_va = syms['wlan_11n_delete_rxreorder_tbl_entry'] + 0x4C

    site_checks = (
        ('rx_tail', rx_tail_va, ORIG_RX_TAIL),
        ('tx_gate', tx_gate_va, ORIG_TX_GATE),
        ('tx_r6_24', tx_req_va - 4, ORIG_TX_R6_24),
        ('expiry', expiry_va, ORIG_EXPIRY),
        ('window', window_va, ORIG_WINDOW),
        ('harden', harden_va, ORIG_HARDEN),
    )
    for label, va, expected in site_checks:
        fo = v2f(loads, va, len(expected))
        if fo is None or raw[fo:fo + len(expected)] != expected:
            return None, 'driver instruction mismatch at ' + label
    tx_req_fo = v2f(loads, tx_req_va, 4)
    if tx_req_fo is None or (struct.unpack_from('<I', raw, tx_req_fo)[0] >> 24) != 0xEB:
        return None, 'driver tx_req is not BL'

    # Parse .dynamic tags
    dyn_sh = secs['.dynamic']
    tags = {}
    tag_offs = {}
    for off in range(dyn_sh[4], dyn_sh[4] + dyn_sh[5], 8):
        t, v = struct.unpack_from('<II', raw, off)
        if t == 0:
            break
        tags[t] = v
        tag_offs[t] = off + 4
    # DT_HASH=4, DT_REL=17, DT_RELSZ=18, DT_RELCOUNT=0x6ffffffa
    for req in (4, 17, 18, 0x6FFFFFFA):
        if req not in tags:
            return None, 'driver missing dynamic tag 0x%x' % req

    rel_off = v2f(loads, tags[17], tags[18])
    if rel_off is None:
        return None, 'driver DT_REL not file-backed'
    rel_count = tags[0x6FFFFFFA]
    if rel_count * 8 > tags[18]:
        return None, 'invalid DT_RELCOUNT'
    for i in range(0, rel_count * 8, 8):
        if struct.unpack_from('<II', raw, rel_off + i)[1] != 23:
            return None, 'non-relative entry inside DT_RELCOUNT prefix'

    return {
        'parsed': parsed,
        'loads': loads,
        'note_seg': note_seg,
        'syms': syms,
        'entry_insns': entry_insns,
        'rx_tail_va': rx_tail_va,
        'tx_gate_va': tx_gate_va,
        'tx_req_va': tx_req_va,
        'expiry_va': expiry_va,
        'window_va': window_va,
        'harden_va': harden_va,
        'tags': tags,
        'tag_offs': tag_offs,
        'rel_off': rel_off,
    }, None


def build_patched_driver(stock_raw, meta, code_in, state_in, drv, iopkt):
    code = bytearray(code_in)
    state = bytearray(state_in)
    parsed = drv['parsed']
    loads = drv['loads']
    secs = parsed['secs']
    syms = meta['symbols']

    code_off = align(len(stock_raw), PAGE)
    max_load_end = max(p[2] + p[5] for p in loads)
    base = align(max(code_off, max_load_end), PAGE)
    code_load_va = base
    code_va = base + int(meta['code_link_va'])
    state_va = base + int(meta['state_link_va'])

    # 1. Populate wl_patch_cfg + literal/gateway slots in code blob
    io_s = iopkt['syms']
    guards = iopkt['guards']
    cfg_off = syms['wl_patch_cfg']
    struct.pack_into(
        '<19I', code, cfg_off,
        WL_CONFIG_MAGIC, WL_CONFIG_ABI, code_load_va, state_va,
        io_s['pthread_mutex_lock'], io_s['pthread_mutex_unlock'], io_s['pthread_mutex_trylock'],
        io_s['dlsym'], io_s['dlopen'], io_s['hardclock_ticks'], io_s['hz'],
        io_s['stk_context_callback_2'],
        io_s['callout_init'], io_s['callout_reset'], io_s['callout_stop'],
        drv['syms']['wlan_11n_get_rxreorder_tbl'],
        drv['rx_tail_va'] + 4, drv['rx_tail_va'] + 0x48,
        len(guards),
    )
    g_off = cfg_off + 19 * 4
    for va, length, hval in guards:
        struct.pack_into('<3I', code, g_off, va, length, hval)
        g_off += 12

    struct.pack_into('<I', code, syms['wl_native_base_lit'], code_va)
    struct.pack_into('<I', code, syms['wl_rx_tail_res0_lit'], drv['rx_tail_va'] + 4)
    struct.pack_into('<I', code, syms['wl_rx_tail_res1_lit'], drv['rx_tail_va'] + 0x48)

    for key, _, _ in ENTRY_SYMS:
        entry_va, _, orig_w = drv['entry_insns'][key]
        struct.pack_into('<I', code, syms['wl_orig_insn_' + key], orig_w)
        res_off = syms['wl_resume_' + key]
        code[res_off:res_off + 4] = enc_branch(code_va + res_off, entry_va + 4)

    tx_skip_off = syms['wl_tx_gate_stock_skip']
    tx_cont_off = syms['wl_tx_gate_early_continue']
    code[tx_skip_off:tx_skip_off + 4] = enc_branch(code_va + tx_skip_off, drv['tx_gate_va'] + 0x24, cond=0)
    code[tx_cont_off:tx_cont_off + 4] = enc_branch(code_va + tx_cont_off, drv['tx_gate_va'] + 4)

    # 2. Relocate payload state R_ARM_RELATIVE addends (+ base) & merge DT_REL
    payload_relocs = []
    for roff in meta.get('state_relocs') or ():
        v = struct.unpack_from('<I', state, roff)[0]
        struct.pack_into('<I', state, roff, (v + base) & 0xFFFFFFFF)
        payload_relocs.append((state_va + roff, 23))

    state_memsz = int(meta['state_memsz'])
    pad_bss = align(max(len(state), state_memsz), 4) - len(state)
    if pad_bss:
        state.extend(b'\x00' * pad_bss)
    rel_delta = len(state)

    old_rel_off = drv['rel_off']
    old_rel_sz = drv['tags'][18]
    old_rel = stock_raw[old_rel_off:old_rel_off + old_rel_sz]
    rel_prefix = drv['tags'][0x6FFFFFFA] * 8
    merged_rel = (
        old_rel[:rel_prefix]
        + b''.join(struct.pack('<II', r[0], r[1]) for r in payload_relocs)
        + old_rel[rel_prefix:]
    )
    state.extend(merged_rel)

    # 3. Assemble RX code segment: 512B prefix (relocated PT_NOTE) + code + relocated .hash
    note_seg = drv['note_seg']
    hash_sh = secs['.hash']
    hash_data = stock_raw[hash_sh[4]:hash_sh[4] + hash_sh[5]]
    hash_delta = 512 + len(code)
    new_hash_va = code_load_va + hash_delta

    code_bytes = bytearray(512)
    code_bytes[0:note_seg[4]] = stock_raw[note_seg[1]:note_seg[1] + note_seg[4]]
    code_bytes.extend(code)
    code_bytes.extend(hash_data)

    state_off = align(code_off + len(code_bytes), PAGE)
    if code_load_va + len(code_bytes) > state_va:
        raise ValueError('Wi-Fi code segment exceeds 64 KiB budget before state_va')

    # 4. Update PHDRs in place at e_phoff
    phdrs = [list(p) for p in parsed['phdrs']]
    for p in phdrs:
        if p[0] == 4 and p[1] == note_seg[1]:
            p[1] = code_off
            p[2] = p[3] = code_load_va
    phdrs.append([1, code_off, code_load_va, code_load_va, len(code_bytes), len(code_bytes), 5, PAGE])
    phdrs.append([1, state_off, state_va, state_va, len(state), len(state), 6, PAGE])
    phdr_blob = b''.join(struct.pack('<8I', *p) for p in phdrs)

    # 5. Sparse edits on original stock driver bytes
    frags = meta['inline_fragments']
    edits = [
        (44, struct.pack('<H', len(phdrs))),
        (parsed['e_phoff'], phdr_blob),
        (drv['tag_offs'][17], struct.pack('<I', state_va + rel_delta)),
        (drv['tag_offs'][18], struct.pack('<I', len(merged_rel))),
        (drv['tag_offs'][0x6FFFFFFA], struct.pack('<I', drv['tags'][0x6FFFFFFA] + len(payload_relocs))),
        (drv['tag_offs'][4], struct.pack('<I', new_hash_va)),
        (parsed['e_shoff'] + parsed['sec_idx']['.hash'] * 40 + 12,
         struct.pack('<II', new_hash_va, code_off + hash_delta)),
        (parsed['e_shoff'] + parsed['sec_idx']['.note.gnu.build-id'] * 40 + 12,
         struct.pack('<II', code_load_va, code_off)),
        (v2f(loads, drv['expiry_va'], 16), binascii.unhexlify(frags['expiry'])),
        (v2f(loads, drv['window_va'], 32), binascii.unhexlify(frags['window'])),
        (v2f(loads, drv['harden_va'], 4), binascii.unhexlify(frags['harden'])),
        (v2f(loads, drv['rx_tail_va'], 4),
         enc_branch(drv['rx_tail_va'], code_va + syms['wl_rx_runtime_tail_trampoline'])),
        (v2f(loads, drv['tx_gate_va'], 4),
         enc_branch(drv['tx_gate_va'], code_va + syms['wl_tx_gate_trampoline'], cond=1)),
        (v2f(loads, drv['tx_req_va'], 4),
         enc_branch(drv['tx_req_va'], code_va + syms['wl_tx_runtime_request'], link=True)),
    ]
    for key, _, target_sym in ENTRY_SYMS:
        entry_va, entry_fo, _ = drv['entry_insns'][key]
        edits.append((entry_fo, enc_branch(entry_va, code_va + syms[target_sym])))

    edits.sort()
    for i in range(len(edits) - 1):
        if edits[i][0] + len(edits[i][1]) > edits[i + 1][0]:
            raise ValueError('overlapping Wi-Fi driver edits')

    out = bytearray()
    pos = 0
    for at, data in edits:
        if at > pos:
            out.extend(stock_raw[pos:at])
        out.extend(data)
        pos = at + len(data)
    if pos < len(stock_raw):
        out.extend(stock_raw[pos:])
    if code_off > len(out):
        out.extend(b'\x00' * (code_off - len(out)))
    out.extend(code_bytes)
    if state_off > len(out):
        out.extend(b'\x00' * (state_off - len(out)))
    out.extend(state)
    return bytes(out), {
        'code_load_va': hex(code_load_va),
        'state_load_va': hex(state_va),
        'sha256': sha256_bytes(out),
        'size': len(out),
    }


def write_atomic(target, data, expected_sha):
    staged = target + '.carplay-new'
    if stat_reg(staged) is not None:
        os.remove(staged)
    made = False
    try:
        with open(staged, 'wb') as fp:
            made = True
            fp.write(data)
        if sha256_file(staged) != expected_sha:
            raise ValueError('readback SHA mismatch: ' + staged)
        chmod755(staged)
        sync()
        os.rename(staged, target)
        sync()
    except Exception:
        if made and stat_reg(staged) is not None:
            os.remove(staged)
        raise


def backup_once_verified(src_path, bak_path):
    if stat_reg(bak_path) is not None:
        return
    with open(src_path, 'rb') as fp:
        raw = fp.read()
    write_atomic(bak_path, raw, sha256_bytes(raw))
    del raw
    gc.collect()


def check(directory, path, stack, train=None):
    meta, code, state = load_resources(directory)
    if not path.endswith('/devnp-mrvl_wlan-sdiorm.so'):
        raise ValueError('unexpected Wi-Fi target filename')
    if stat_reg(path) is None:
        return 4, {'status': 'skipped', 'reason': 'missing driver'}
    iopkt, ierr = resolve_iopkt(stack)
    if iopkt is None:
        return 4, {'status': 'skipped', 'reason': ierr}

    bak = path + '.carplay-stock'
    stock_src = bak if stat_reg(bak) is not None else path
    with open(stock_src, 'rb') as fp:
        stock_raw = fp.read()
    drv, derr = resolve_driver(stock_raw)
    if drv is None:
        # If no backup exists and current file is already our universal patched driver, keep it
        if stock_src == path and is_patched_driver(stock_raw):
            return 3, {'status': 'already', 'reason': 'already patched (no stock backup)'}
        return 4, {'status': 'skipped', 'reason': derr}

    patched, pinfo = build_patched_driver(stock_raw, meta, code, state, drv, iopkt)
    cur_sha = sha256_file(path)
    del stock_raw, patched
    gc.collect()
    already = (cur_sha == pinfo['sha256'])
    return (3 if already else 0), {
        'status': 'already' if already else 'ready',
        'current_sha256': cur_sha,
        'target_sha256': pinfo['sha256'],
        'code_load_va': pinfo['code_load_va'],
        'state_load_va': pinfo['state_load_va'],
    }


def install(directory, path, stack, train=None, out=None):
    meta, code, state = load_resources(directory)
    if not path.endswith('/devnp-mrvl_wlan-sdiorm.so'):
        raise ValueError('unexpected Wi-Fi target filename')
    if stat_reg(path) is None:
        return 4, {'status': 'skipped', 'reason': 'missing driver'}
    iopkt, ierr = resolve_iopkt(stack)
    if iopkt is None:
        return 4, {'status': 'skipped', 'reason': ierr}

    bak = path + '.carplay-stock'
    stock_src = bak if stat_reg(bak) is not None else path
    with open(stock_src, 'rb') as fp:
        stock_raw = fp.read()
    drv, derr = resolve_driver(stock_raw)
    if drv is None:
        if stock_src == path and is_patched_driver(stock_raw):
            return 3, {'status': 'already', 'reason': 'already patched (no stock backup)'}
        return 4, {'status': 'skipped', 'reason': derr}

    patched, pinfo = build_patched_driver(stock_raw, meta, code, state, drv, iopkt)
    cur_sha = sha256_file(path)
    if cur_sha == pinfo['sha256']:
        del stock_raw, patched
        gc.collect()
        return 3, {'status': 'already', 'current_sha256': cur_sha, 'target_sha256': pinfo['sha256']}

    lock = path + '.carplay-install-lock'
    os.mkdir(lock)
    try:
        backup_once_verified(stock_src, bak)
        write_atomic(out or path, patched, pinfo['sha256'])
    finally:
        try:
            os.rmdir(lock)
        except OSError:
            pass
    del stock_raw, patched
    gc.collect()
    return 0, {
        'status': 'staged' if out else 'installed-on-disk',
        'previous_sha256': cur_sha,
        'target_sha256': pinfo['sha256'],
        'code_load_va': pinfo['code_load_va'],
        'state_load_va': pinfo['state_load_va'],
        'activation': 'manual owner reboot required',
    }


def restore(directory, path):
    if not path.endswith('/devnp-mrvl_wlan-sdiorm.so'):
        raise ValueError('unexpected Wi-Fi target filename')
    bak = path + '.carplay-stock'
    if stat_reg(bak) is None:
        return 3, {'status': 'no-backup'}
    bak_sha = sha256_file(bak)
    cur_sha = sha256_file(path) if stat_reg(path) is not None else ''
    if cur_sha == bak_sha:
        os.remove(bak)
        sync()
        return 3, {'status': 'already-stock', 'stock_sha256': bak_sha}
    with open(bak, 'rb') as fp:
        raw = fp.read()
    write_atomic(path, raw, bak_sha)
    os.remove(bak)
    sync()
    del raw
    gc.collect()
    return 0, {
        'status': 'stock-restored-on-disk',
        'previous_sha256': cur_sha,
        'stock_sha256': bak_sha,
        'activation': 'manual owner reboot required',
    }


def main(argv):
    try:
        if len(argv) in (5, 6) and argv[1] in ('check', 'install'):
            fn = check if argv[1] == 'check' else install
            code, result = fn(argv[2], argv[3], argv[4], argv[5] if len(argv) == 6 else None)
        elif len(argv) == 5 and argv[1] == 'stage':
            # like install, but the patched driver goes to DRIVER.carplay-staged for the caller to rename
            code, result = install(argv[2], argv[3], argv[4], out=argv[3] + '.carplay-staged')
        elif len(argv) == 4 and argv[1] in ('restore', 'rollback'):
            code, result = restore(argv[2], argv[3])
        else:
            print('usage: wifi_runtime.py check|install|stage RES DRIVER IO_PKT [TRAIN] | restore|rollback RES DRIVER')
            return 1
        print(json.dumps(result))
        return code
    except Exception as error:
        print('Wi-Fi runtime error: ' + str(error))
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
