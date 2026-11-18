"""Execute MU1316's exported descriptor/report builders on emulated ARM.
Usage: python3 tests/test_cursor_firmware_hid.py /path/to/stock/libairplay.so
The only emulated calls are allocation, libc and firmware logging.
"""
import hashlib
import struct
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
                              UC_ARM_REG_R3, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC)

def main(path):
    fw = Path(path)
    assert hashlib.sha256(fw.read_bytes()).hexdigest() == '01c116b1674215daa0602d556a6d9b2eb48c2113ca294ea1f5d58787e3f656f2'
    vm = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    with fw.open('rb') as source:
        elf = ELFFile(source)
        segments = [s for s in elf.iter_segments() if s['p_type'] == 'PT_LOAD']
        end = max(s['p_vaddr'] + s['p_memsz'] for s in segments)
        vm.mem_map(0, (end + 4095) & ~4095)
        for seg in segments:
            vm.mem_write(seg['p_vaddr'], seg.data())
        symbols = {s.name: s['st_value'] for s in elf.get_section_by_name('.dynsym').iter_symbols()}

    heap, sp, stop = 0x1000000, 0x10f0000, 0x10ff000
    vm.mem_map(heap, 0x100000)
    regs = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
    arena = heap + 0x1000
    def external(cpu, address, size, _):
        nonlocal arena
        a, b, c = (cpu.reg_read(r) for r in regs[:3])
        result = a
        if address in (0x19414, 0x18b2c):
            length = a if address == 0x19414 else a*b
            result = arena
            arena += (length + 7) & ~7
            cpu.mem_write(result, bytes(length))
        elif address == 0x1a944:
            cpu.mem_write(a, bytes([b & 255])*c)
        elif address == 0x18e5c:
            cpu.mem_write(a, bytes(cpu.mem_read(b,c)))
        elif address != 0x1b6a0:
            raise AssertionError(f'unexpected external call at {address:#x}')
        cpu.reg_write(UC_ARM_REG_R0, result)
        cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))

    vm.hook_add(UC_HOOK_CODE, external, begin=0x18000, end=0x1bfff)
    def call(name, args):
        for reg, arg in zip(regs,args):
            vm.reg_write(reg,arg)
        vm.reg_write(UC_ARM_REG_SP,sp)
        vm.reg_write(UC_ARM_REG_LR,stop)
        for i,arg in enumerate(args[4:]):
            vm.mem_write(sp+4*i,struct.pack('<I',arg))
        vm.emu_start(symbols[name],stop,count=50000)
        assert vm.reg_read(UC_ARM_REG_PC) == stop and vm.reg_read(UC_ARM_REG_R0) == 0
        pointer,length = struct.unpack('<II',vm.mem_read(heap,8))
        return bytes(vm.mem_read(pointer,length))

    vm.mem_write(heap+32,struct.pack('<HHI',1023,479,2))
    desc = call('HIDMultiTouchScreenCreateDescriptor',[heap,heap+4,heap+32])
    assert len(desc) == 117 and desc.count(bytes.fromhex('09 22 a1 02')) == 2
    assert desc.count(bytes.fromhex('26 ff 03')) == 2 and desc.count(bytes.fromhex('26 df 01')) == 2
    vm.mem_write(heap+32,struct.pack('<HHBxHHBx',100,17,1,939,311,1))
    for lift in (0,1):
        actual = call('HIDMultiTouchScreenFillReport',[heap,heap+4,heap+32,2,2,lift])
        expected = struct.pack('<BHHBHH',1-lift,100,17,1-lift,939,311)
        assert actual == expected, (actual,expected)
    print('MU1316 ARM HID PASS: two 1024x480 slots, 117-byte descriptor, exact 10-byte press/release reports')

if __name__ == '__main__':
    main(sys.argv[1])
