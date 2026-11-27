#!/usr/bin/env python3
"""Build the firmware-agnostic Wi-Fi latency PIC payload (deploy/wifi/runtime/).

Links code at link-VA 0x200 and state at link-VA 0x10000 (invariant delta 0xFE00)
so the on-device MicroPython patcher (wifi_runtime.py) can relocate the payload to
ANY page-aligned base VA on ANY compatible devnp-mrvl_wlan-sdiorm.so + /sbin/io-pkt-v6-hc.
"""
from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
OUT_DIR = REPO / 'deploy/wifi/runtime'

CODE_LINK_VA = 0x200
STATE_LINK_VA = 0x10000
SOURCES = (
    'wifi_latency_runtime.c',
    'wifi_latency_policy.c',
    'wifi_latency_rx_runtime.c',
    'wifi_latency_rx_runtime.S',
    'rx_timer_churn_policy.S',
)
GATEWAY_NAMES = ('rx', 'create', 'delete', 'flush', 'attach', 'detach')


def run(args: list[str]) -> None:
    p = subprocess.run(args, capture_output=True, text=True, timeout=60)
    if p.returncode != 0:
        raise RuntimeError(f"command failed: {' '.join(args)}\n{p.stdout}\n{p.stderr}")


def parse_elf32(raw: bytes):
    e_phoff, e_shoff = struct.unpack_from('<II', raw, 28)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHHHH', raw, 42)
    phdrs = [struct.unpack_from('<8I', raw, e_phoff + i * e_phentsize) for i in range(e_phnum)]
    shdrs = [struct.unpack_from('<10I', raw, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    shstr = raw[shdrs[e_shstrndx][4]:shdrs[e_shstrndx][4] + shdrs[e_shstrndx][5]]
    secs = {}
    for sh in shdrs:
        end = shstr.find(b'\x00', sh[0])
        secs[shstr[sh[0]:end].decode('ascii', 'replace')] = sh
    return phdrs, shdrs, secs


def compile_inline_frag(tmp: Path, src_name: str) -> str:
    obj = tmp / (src_name + '.o')
    run(['clang', '--target=armv7-none-eabi', '-march=armv7-a', '-marm',
         '-c', str(HERE / src_name), '-o', str(obj)])
    raw = obj.read_bytes()
    _, _, secs = parse_elf32(raw)
    t = secs['.text']
    return raw[t[4]:t[4] + t[5]].hex()


def main() -> None:
    with tempfile.TemporaryDirectory(prefix='mhi2q-wifi-univ-') as td:
        tmp = Path(td)

        # Build universal gateways.S with exported literal/branch patch slots
        asm = [
            '.syntax unified', '.arm',
            '.section .text.wl_native_base,"ax",%progbits',
            '.global wl_native_base', '.hidden wl_native_base', '.type wl_native_base,%function',
            'wl_native_base:',
            '  adr r0, wl_native_base',
            '  ldr r1, wl_native_base_lit',
            '  sub r0, r0, r1',
            '  bx lr',
            '.global wl_native_base_lit',
            'wl_native_base_lit: .word 0',
            '.size wl_native_base,.-wl_native_base',
            '.section .text.wl_gateways,"ax",%progbits',
        ]
        for name in GATEWAY_NAMES:
            asm += [
                f'.global wl_orig_{name}', f'.hidden wl_orig_{name}', f'.type wl_orig_{name},%function',
                f'wl_orig_{name}:',
                f'.global wl_orig_insn_{name}', f'wl_orig_insn_{name}: .word 0xe1a00000',
                f'.global wl_resume_{name}', f'wl_resume_{name}: .word 0xea000000',
                f'.size wl_orig_{name},.-wl_orig_{name}',
            ]
        asm += [
            '.global wl_tx_gate_trampoline', '.hidden wl_tx_gate_trampoline',
            '.type wl_tx_gate_trampoline,%function',
            'wl_tx_gate_trampoline:',
            '  push {r0-r3,r12,lr}',
            '  mov r0, r4',
            '  mov r1, r5',
            '  ldr r2, [r6, #24]',
            '  bl wl_tx_runtime_gate',
            '  cmp r0, #0',
            '  pop {r0-r3,r12,lr}',
            '.global wl_tx_gate_stock_skip', 'wl_tx_gate_stock_skip: .word 0x0a000000',
            '.global wl_tx_gate_early_continue', 'wl_tx_gate_early_continue: .word 0xea000000',
            '.size wl_tx_gate_trampoline,.-wl_tx_gate_trampoline', '',
        ]
        gw_path = tmp / 'gateways.S'
        gw_path.write_text('\n'.join(asm))

        cflags = [
            'clang', '--target=armv7-none-eabi', '-march=armv7-a', '-marm', '-O2',
            '-mfloat-abi=soft', '-fno-vectorize', '-fno-slp-vectorize',
            '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
            '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
            '-fPIC', '-fvisibility=hidden', '-ffunction-sections', '-fdata-sections',
            '-Wall', '-Wextra', '-Werror', '-Wno-unused-but-set-global', '-DWL_DYNAMIC_CONFIG',
            '-I', str(HERE),
        ]
        objs = []
        for src in [*(HERE / s for s in SOURCES), gw_path]:
            obj = tmp / (src.name.replace('.', '_') + '.o')
            # .S files need preprocessor (-x assembler-with-cpp) for #ifdef WL_DYNAMIC_CONFIG
            extra = ['-x', 'assembler-with-cpp'] if src.suffix == '.S' else []
            run([*cflags, *extra, '-c', str(src), '-o', str(obj)])
            objs.append(obj)

        ld_path = tmp / 'payload.ld'
        ld_path.write_text(
            'PHDRS { code PT_LOAD FLAGS(5); state PT_LOAD FLAGS(6); dynamic PT_DYNAMIC FLAGS(6); }\n'
            'SECTIONS {\n'
            f'  . = {CODE_LINK_VA:#x};\n'
            '  .text : { KEEP(*(.text.wl_native_base)) KEEP(*(.rodata.wl_patch_cfg)) *(.text*) *(.rodata*) } :code\n'
            f'  . = {STATE_LINK_VA:#x};\n'
            '  .data : { *(.data*) *(.got*) } :state\n'
            '  .dynamic : { *(.dynamic) } :state :dynamic\n'
            '  .rel.dyn : { *(.rel.dyn) } :state\n'
            '  .dynsym : { *(.dynsym) } :state\n'
            '  .dynstr : { *(.dynstr) } :state\n'
            '  .hash : { *(.hash) } :state\n'
            '  .bss (NOLOAD) : { *(.bss*) *(COMMON) } :state\n'
            '  /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment*) *(.note*) *(.eh_frame*) }\n'
            '}\n'
        )
        elf_path = tmp / 'wifi_payload.elf'
        run(['ld.lld', '-shared', '-Bsymbolic', '--no-undefined', '--hash-style=sysv',
             '-T', str(ld_path), *(str(o) for o in objs), '-o', str(elf_path)])

        raw = elf_path.read_bytes()
        phdrs, shdrs, secs = parse_elf32(raw)
        loads = [p for p in phdrs if p[0] == 1]
        if len(loads) != 2:
            raise RuntimeError(f"expected 2 PT_LOADs, got {len(loads)}")
        code_seg, state_seg = loads
        if code_seg[2] != CODE_LINK_VA or state_seg[2] != STATE_LINK_VA:
            raise RuntimeError(f"unexpected link VAs: code={code_seg[2]:#x} state={state_seg[2]:#x}")
        if code_seg[2] + code_seg[5] > STATE_LINK_VA - 0x4000:
            raise RuntimeError("code segment too large for invariant 0x10000 state delta")

        code_blob = raw[code_seg[1]:code_seg[1] + code_seg[4]]
        state_init = raw[state_seg[1]:state_seg[1] + state_seg[4]]
        state_memsz = state_seg[5]

        # Extract symbols
        symsec = secs['.symtab']
        strsec = shdrs[symsec[6]]
        strtab = raw[strsec[4]:strsec[4] + strsec[5]]
        syms = {}
        for off in range(symsec[4], symsec[4] + symsec[5], symsec[9]):
            ni, val, sz, info, other, shndx = struct.unpack_from('<IIIBBH', raw, off)
            nm = strtab[ni:strtab.find(b'\x00', ni)].decode('ascii', 'replace')
            if not nm:
                continue
            if shndx == 0:
                raise RuntimeError(f"unresolved symbol: {nm}")
            syms[nm] = val

        # Extract R_ARM_RELATIVE relocations (all must be inside state segment)
        relocs = []
        if '.rel.dyn' in secs:
            rsec = secs['.rel.dyn']
            for off in range(rsec[4], rsec[4] + rsec[5], 8):
                r_off, r_info = struct.unpack_from('<II', raw, off)
                if (r_info & 0xFF) != 23:
                    raise RuntimeError(f"unsupported relocation type {r_info & 0xFF} at {r_off:#x}")
                if not (STATE_LINK_VA <= r_off < STATE_LINK_VA + state_seg[4]):
                    raise RuntimeError(f"relocation {r_off:#x} outside initialized state")
                relocs.append(r_off - STATE_LINK_VA)

        # Inline patch fragments compiled from the reviewed .S sources
        frags = {
            'expiry': compile_inline_frag(tmp, 'rx_reorder_expiry_candidate.S'),
            'window': compile_inline_frag(tmp, 'rx_reorder_window_candidate.S'),
            'harden': compile_inline_frag(tmp, 'rx_timer_harden_candidate.S'),
        }

        want_syms = [
            'wl_patch_cfg', 'wl_native_base_lit',
            'wl_rx_runtime_receive', 'wl_rx_runtime_create', 'wl_rx_runtime_delete',
            'wl_rx_runtime_flush', 'wl_tx_runtime_attach', 'wl_tx_runtime_detach',
            'wl_rx_runtime_tail_trampoline', 'wl_rx_tail_res0_lit', 'wl_rx_tail_res1_lit',
            'wl_tx_gate_trampoline', 'wl_tx_gate_stock_skip', 'wl_tx_gate_early_continue',
            'wl_tx_runtime_request',
            *(f'wl_orig_insn_{n}' for n in GATEWAY_NAMES),
            *(f'wl_resume_{n}' for n in GATEWAY_NAMES),
        ]
        sym_offsets = {k: syms[k] - CODE_LINK_VA for k in want_syms}

        OUT_DIR.mkdir(parents=True, exist_ok=True)
        (OUT_DIR / 'wifi_code.bin').write_bytes(code_blob)
        (OUT_DIR / 'wifi_state.bin').write_bytes(state_init)
        meta = {
            'profile': 'mhi2q-wifi-latency-universal',
            'magic': 'MWLX',
            'abi_version': 1,
            'code_link_va': CODE_LINK_VA,
            'state_link_va': STATE_LINK_VA,
            'code_size': len(code_blob),
            'code_sha256': hashlib.sha256(code_blob).hexdigest(),
            'state_init_size': len(state_init),
            'state_init_sha256': hashlib.sha256(state_init).hexdigest(),
            'state_memsz': state_memsz,
            'state_relocs': sorted(relocs),
            'symbols': sym_offsets,
            'inline_fragments': frags,
        }
        (OUT_DIR / 'payload_manifest.json').write_text(json.dumps(meta, indent=2, sort_keys=True) + '\n')
        print(json.dumps(meta, indent=2))


if __name__ == '__main__':
    main()
