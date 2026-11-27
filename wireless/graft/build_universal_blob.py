#!/usr/bin/env python3
"""Compile the firmware-agnostic PIC btstack graft blob (btstack_graft.bin + .json).

Zero hardcoded btstack addresses: the on-device MicroPython patcher resolves all
13 libc PLT imports, the `bt` context GOT slot, and all 21 Blue SDK / hook sites
directly from the target unit's own stock btstack binary, relocates R_ARM_RELATIVE
entries for the dynamically chosen code_va, and fills GraftTable at offset 0.
"""
from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT_DIR = HERE / 'out'
STATE_BYTES = 0x20000


def run(*args: str) -> None:
    p = subprocess.run(args, cwd=HERE, capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"command failed: {' '.join(args)}\n{p.stdout}\n{p.stderr}")


def parse_elf32(raw: bytes):
    e_shoff = struct.unpack_from('<I', raw, 32)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHH', raw, 46)
    shdrs = [struct.unpack_from('<10I', raw, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    shstr = raw[shdrs[e_shstrndx][4]:shdrs[e_shstrndx][4] + shdrs[e_shstrndx][5]]
    secs = {}
    for sh in shdrs:
        end = shstr.find(b'\x00', sh[0])
        secs[shstr[sh[0]:end].decode('ascii', 'replace')] = sh
    return shdrs, secs


def main() -> None:
    with tempfile.TemporaryDirectory(prefix='mhi2q-bt-univ-') as td:
        tmp = Path(td)
        ld_path = tmp / 'graft_dynamic.ld'
        ld_path.write_text(
            'PHDRS { blob PT_LOAD FLAGS(5); dyn PT_DYNAMIC FLAGS(6); }\n'
            'SECTIONS {\n'
            '  . = 0x0;\n'
            '  .graft : { KEEP(*(.graft.header)) *(.text*) *(.rodata*) *(.data*) *(.got*) } :blob\n'
            '  .dynamic : { *(.dynamic) } :dyn\n'
            '  .rel.dyn : { *(.rel.dyn) }\n'
            '  .dynsym : { *(.dynsym) }\n'
            '  .dynstr : { *(.dynstr) }\n'
            '  .hash : { *(.hash) }\n'
            '  .bss : { *(.bss*) *(COMMON) }\n'
            '  /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.eh_frame*) *(.comment*) *(.note*) }\n'
            '}\n'
        )
        cflags = [
            'clang', '-target', 'armv7-none-eabi', '-march=armv7-a', '-marm',
            '-O2', '-ffreestanding', '-fno-builtin', '-fno-unwind-tables',
            '-fno-asynchronous-unwind-tables', '-fno-stack-protector',
            '-fPIC', '-fvisibility=hidden', '-DMHI2Q_GRAFT_DYNAMIC',
        ]
        obj_g = tmp / 'graft.o'
        obj_e = tmp / 'eir.o'
        linked = tmp / 'graft_dyn.elf'
        run(*cflags, '-c', str(HERE / 'graft.c'), '-o', str(obj_g))
        run(*cflags, '-c', str(HERE / 'eir.c'), '-o', str(obj_e))
        run('ld.lld', '-flavor', 'gnu', '-m', 'armelf', '-shared', '-Bsymbolic',
            '--no-undefined', '--hash-style=sysv', '-T', str(ld_path),
            str(obj_g), str(obj_e), '-o', str(linked))

        raw = linked.read_bytes()
        shdrs, secs = parse_elf32(raw)
        if '.bss' in secs and secs['.bss'][5] != 0:
            raise RuntimeError(f"unexpected non-empty .bss: {secs['.bss'][5]} bytes")
        gsec = secs['.graft']
        if gsec[3] != 0:
            raise RuntimeError(f".graft sh_addr expected 0, got {gsec[3]:#x}")
        blob = bytearray(raw[gsec[4]:gsec[4] + gsec[5]])

        # Collect symbols
        symsec = secs['.symtab']
        strsec = shdrs[symsec[6]]
        strtab = raw[strsec[4]:strsec[4] + strsec[5]]
        syms = {}
        undef = []
        for off in range(symsec[4], symsec[4] + symsec[5], symsec[9]):
            ni, val, sz, info, other, shndx = struct.unpack_from('<IIIBBH', raw, off)
            nm = strtab[ni:strtab.find(b'\x00', ni)].decode('ascii', 'replace')
            if not nm:
                continue
            if shndx == 0:
                undef.append(nm)
            else:
                syms[nm] = val
        if undef:
            raise RuntimeError(f"unresolved symbols: {undef}")

        # Verify only R_ARM_RELATIVE inside .graft
        relocs = []
        if '.rel.dyn' in secs:
            rsec = secs['.rel.dyn']
            for off in range(rsec[4], rsec[4] + rsec[5], 8):
                r_off, r_info = struct.unpack_from('<II', raw, off)
                r_type = r_info & 0xFF
                if r_type != 23:  # R_ARM_RELATIVE
                    raise RuntimeError(f"unsupported relocation type {r_type} at {r_off:#x}")
                if not (0 <= r_off <= len(blob) - 4):
                    raise RuntimeError(f"relocation {r_off:#x} outside .graft ({len(blob):#x})")
                relocs.append(r_off)

        # Verify CarPlay SDP & EIR UUID bytes are present
        if bytes.fromhex('35 11 1c ec 88 43 48 cd 41 40 a2 97 27 57 5d 50 bf 1f d3') not in blob:
            raise RuntimeError('CarPlay SDP UUID missing from blob')
        if bytes.fromhex('d3 1f bf 50 5d 57 27 97 a2 40 41 cd 48 43 88 ec') not in blob:
            raise RuntimeError('CarPlay EIR UUID missing from blob')

        # Patch build-time offsets into GraftTable at offset 0
        magic, abi = struct.unpack_from('<II', blob, 0)
        if (magic, abi) != (0x58475442, 2):
            raise RuntimeError(f"bad GraftTable header: magic={magic:#x} abi={abi}")
        hook_off = syms['graft_hook']
        eir_off = syms['graft_eir_hook']
        hook_res_off = syms['graft_hook_resume_lit']
        eir_res_off = syms['graft_eir_resume_lit']
        struct.pack_into('<IIII', blob, 16, hook_off, eir_off, hook_res_off, eir_res_off)

        OUT_DIR.mkdir(parents=True, exist_ok=True)
        out_bin = OUT_DIR / 'btstack_graft.bin'
        out_bin.write_bytes(blob)
        meta = {
            'magic': 'BTGX',
            'abi_version': 2,
            'size': len(blob),
            'sha256': hashlib.sha256(blob).hexdigest(),
            'state_bytes': STATE_BYTES,
            'hook_entry_off': hook_off,
            'eir_entry_off': eir_off,
            'hook_resume_off': hook_res_off,
            'eir_resume_off': eir_res_off,
            'relocs': sorted(relocs),
        }
        (OUT_DIR / 'btstack_graft.json').write_text(json.dumps(meta, indent=2, sort_keys=True) + '\n')
        print(json.dumps(meta, indent=2))


if __name__ == '__main__':
    main()
