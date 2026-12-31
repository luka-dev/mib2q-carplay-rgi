#!/usr/bin/env python3
"""Build the ultimate discrete 5.1.2 J525 (8W0035465 / AMP16bAPN) firmware & SWUP.

Reads the verified stock PA00003_1420_Apl.bin from amp_rollback_SWUP/, applies:
  1. V850 SinkNr 0x32 MOST channel labels: 0x13/0x14 (BCL/BCR) -> 0x0D/0x0F (TFL/TFR)
  2. V850 outer_api18_writer hook (0x000AA7DA -> cave 0x000EE840):
     - Leaves pair_b[0..7] (r12 <= 15, Symphoria Surround) on stock path so MMI Surround Level
       slider works normally at all 3D Effect settings.
     - Bank 1 & 2 (5.1 & 5.1.2) on Height pair_b[8..9] (r12 = 17, 19):
       * MMI 3D Effect = Off (r27 == 1): true mute -100 dB (0.0f) so 3D Off actually turns off
         ceiling/height speakers.
       * Bank 1 (5.1) Low/Med/High/Bypass: stock Symphoria 3D.
       * Bank 2 (5.1.2) discrete Height: Bypass (r27 == 0) = 0.0 dB (flat linear),
         Low (r27 == 2) = 0.0 dB, Med (r27 == 3) = +3.0 dB, High (r27 == 4) = +6.0 dB.
  3. V850 matrix writer hook (loc_A9138 @ 0x000A9138 -> cave 0x000EE8B0):
     - Bank 1 & 2 (5.1 & 5.1.2): eliminate mid/high crosstalk in matrix while preserving
       hardware Bus_LFE (out == 3) 33-66 Hz subwoofer bass management (doors R21/R23 have
       HP 62 Hz, sub R211 has LP 66 Hz): out <= 2 mutes in != out (removing C->L/R and
       L/R->C bleed); out == 3 (Bus_LFE) stays 100% stock; out >= 4 mutes in <= 1
       (removing Front L/R -> Ls/Rs/Effect -3 dB bleed). Stereo Bank 0 untouched.
  4. V850 C4AB7 loudness builder patch (0x000A8984):
     - Replace `ld.h [r18], r17` with `mov r0, r17; nop` so all 16 volume banks of C4AB7
       (55 Hz / 10 kHz / 4.5 kHz) are built flat at 0.0 dB without ODIS-E dataset flash.
  5. V850 C4A54 input-delay writer hook (0x000A9E3A clamp + 0x000A9E96 -> cave 0x000EE8F0):
     - Bypassing first_b skips C4AF7 (1632) + C4B0F (87 for FL/FR), leaving discrete Height
       (R220/R221/R276/R277) ~36-37 ms early relative to FL/FR.
     - Clamp uniform base delay at 9170 samples (8*9170 + 2*1719 = 76798 <= 76800 ring cap)
       and add +1719 samples on lanes 6 & 7 (TFL/TFR), aligning R276/R277 to -0.17/-0.08 ms
       of FL/FR mid/tw while preserving stock R220/R221 alignment.
  6. SHARC SPI stream (Apl +0x01014, exact length 0x27764):
     - Initialize C4A54 target delays DM(0xE0012..0xE0013) = [1719, 1719] right from DSP boot
       (splitting ZERO_L32 blk[490] @ 0xE0000 and merging lossless PM blk[552..558]).
     - Reorder DM[0xC579F..0xC57A1]: [first_b, deint44, deint45] -> [deint44, deint45, first_b]
       so post-EQ TFL/TFR (ports 36/37) are deinterleaved BEFORE first_b runs, and update the
       parallel 2-bit-per-node boot-mode bitmask DM[0xC57E4] (0x55D55555 -> 0x5D555555) so
       first_b (now slot 13) keeps its stock flag=3 boot-in-bypass (0x124D64) until V850
       uploads the vehicle's B01 dataset and sends Event 44 (0x20001).
     - first_b port_ids [3..4]: [97, 97] -> [36, 37] (TopFrontL/R), and 0x124E31 LCNTR=5 -> 3
       so Symphoria's 5-ch FFT still receives only L/R/C (matching stock silent slots 3..4).
     - Hook 0x124EA8 -> 0x133410 (separate INIT_L16 block in verified free Block 0 SRAM gap
       0x133402..0x1380FC, preserving live 48-bit blk[2] @ NW 0x091090..0x091156): guard R13 <= 0;
       when DM(0xC0260) >= 0.0078f (-42 dB, Bank 2), copy port 36 -> port 40 (Height L) and
       port 37 -> port 41 (Height R) using 48-bit VISA DO-loop instructions (ADSP-214xx loop-end
       rule), and zero ports 36/37 to prevent C-pillar bleed.
  7. Recalculate V850 CRC-16/CCITT-FALSE at +0xBFFFC.
  8. Emit amp_upgrade_SWUP/{AMP16bAPN,AMP16qAPN} (Apl.bin + stock Pbl.bin) and BB'06-signed
     metainfo2.txt for BOTH amp_upgrade_SWUP and amp_rollback_SWUP (Version = 420,
     EnableUserDefinedSWDLMode = true, per-device scriptPost only — no [common] FinalScript
     so the amp_512 marker is never written when AMP Application is skipped as N/A).
"""

from __future__ import annotations

import hashlib
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import extract_amp_sharc_app as sharc_ex  # noqa: E402
import inspect_amp_visa as visa  # noqa: E402

STOCK_APL = ROOT / "amp_rollback_SWUP/AMP16bAPN/AMP16bAPPL/11/default/PA00003_1420_Apl.bin"
STOCK_PBL = ROOT / "amp_rollback_SWUP/AMP16bAPN/AMP16bAPPL/11/default/PA00003_1420_Pbl.bin"
STOCK_APL_SHA256 = "bd617442f93190860d161f4de9f97700f944237bf1f609271c67a4ca6d40ec29"
STOCK_Q_APL = ROOT / "amp_rollback_SWUP/AMP16qAPN/AMP16qAPPL/6/default/AD602_1420_Apl.bin"
STOCK_Q_PBL = ROOT / "amp_rollback_SWUP/AMP16qAPN/AMP16qAPPL/6/default/AD602_1420_Pbl.bin"
STOCK_Q_APL_SHA256 = "26fb9ad4550bcec04d748597dbc02fc64068d2e18e906831201ddd7b5484cb9f"
OUT_DIR = ROOT / "amp_upgrade_SWUP"
ROLLBACK_DIR = ROOT / "amp_rollback_SWUP"

# MHI2 stock metainfo2.txt 1024-bit RSA public modulus (e = 3, vulnerable to BB'06 Hensel).
DEFAULT_RSA_MODULUS = (
    "c0f389eec7b66c9dc736508ff88aeb1fb113942ead020814"
    "d08d29e868f14b2086bcd7ddccba7559f999e76d24619660"
    "bbe17434da59988087f2a99cd465b1ff423522b78cb0de46"
    "3a669613d356dfa9e86e0e2e0b6dab5de89131c5a0727aea"
    "b1767278ab101dcd9c3cfc1026705c1dab3bf53bf50afafb"
    "3f52da2ceb0bee57"
)

APL_BASE = 0x040000
SHARC_APL_OFF = 0x001014
SHARC_LEN = sharc_ex.SHARC_LENGTH  # 0x27764
# Alpine custom SHARC boot kernel (0x08C0D1..0x08C07A) accumulates all 32-bit SPI words
# from 0x0000 through the tag=0 FINAL_INIT 12-byte header into R15, negates it (-sum),
# and stores it to DM(0x0BDFFF). V850 sub_AD0AC (Flash 0x000AD0D4) checks == 0xE5BD746D;
# any mismatch triggers sub_DD2D4(1, 0x10) -> sub_DEB50 (I2C hardware shutdown of all Class-D ICs).
STOCK_SHARC_BOOT_CHECKSUM = 0xE5BD746D


def crc16_ccitt_false(data: bytes, init: int = 0xFFFF) -> int:
    crc = init
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return crc


def v850_jr32(pc: int, target: int) -> bytes:
    disp = (target - pc) & 0xFFFFFFFF
    w0 = 0x0780 | ((disp >> 16) & 0x3F)
    w1 = disp & 0xFFFE
    return struct.pack("<HH", w0, w1)


def v850_bcond(cond: int, pc: int, target: int) -> bytes:
    disp = target - pc
    assert -256 <= disp <= 254 and (disp & 1) == 0, f"bcond out of range: {disp}"
    d9 = disp & 0x1FF
    insn = (((d9 >> 4) & 0x1F) << 11) | 0x0580 | (((d9 >> 1) & 0x7) << 4) | (cond & 0xF)
    return struct.pack("<H", insn)


def patch_v850(buf: bytearray) -> None:
    # 1. SinkNr 0x32 channel descriptors: 0x13/0x14 (BCL/BCR) -> 0x0D/0x0F (TFL/TFR)
    assert buf[0x56F21:0x56F29] == bytes.fromhex("01 02 03 04 05 06 13 14")
    buf[0x56F27] = 0x0D
    buf[0x56F28] = 0x0F

    # 2. outer_api18_writer hook at Flash 0x000AA7DA (Apl 0x06A7DA) -> cave 0x000EE840 (Apl 0x0AE840)
    hook_off = 0x06A7DA
    hook_pc = APL_BASE + hook_off
    assert buf[hook_off : hook_off + 4] == bytes.fromhex("e0 d9 b7 25"), "Unexpected bytes at 0x06A7DA"

    cave1_off = 0x0AE840
    cave1_pc = APL_BASE + cave1_off
    assert buf[cave1_off : cave1_off + 112] == b"\xff" * 112, "Cave 0x0AE840 not empty"
    buf[hook_off : hook_off + 4] = v850_jr32(hook_pc, cave1_pc)

    # Cave 1 (0x000EE840):
    #   Only intercept Height pair_b[8..9] (odd r12 > 15, i.e. 17 & 19).
    #   pair_b[0..7] (r12 <= 15) stay on stock path so MMI Surround Level works normally.
    #   During source/bank transition mute (gp-0x4190 == 0xFF), stay on stock -100 dB mute
    #   so Height speakers never click/pop on input switch.
    #   andi 1, r12, r1       ; 0x0ecc 0x0001 -> only pair_b (odd r12)
    #   bz normal             ; cond=0x2
    #   cmp 15, r12           ; 0x626f -> r12 > 15 means pair_b[8..9] (17, 19)
    #   ble normal            ; cond=0x7 (pair_b[0..7] -> stock Surround Level!)
    #   ld.bu -0x4190[gp], r1 ; 84 0f 71 be -> transition state (0xFF = mute)
    #   addi -255, r1, r1     ; 0x0e01 0xff01 -> Z=1 iff state == 0xFF
    #   bz normal             ; cond=0x2 (preserve stock -100 dB transition mute)
    #   ld.bu -0x3D90[gp], r1 ; 84 0f 71 c2 -> matrix bank (0=2.0, 1=5.1, 2=5.1.2)
    #   cmp 1, r1             ; 0x0a61 -> Bank >= 1?
    #   blt normal            ; cond=0x6 (Stereo Bank 0 untouched)
    #   cmp 1, r27            ; 0xda61 -> Row 1 (MMI 3D Effect = Off)?
    #   bnz not_3d_off        ; cond=0xA
    #   movea -1000, r0, r11  ; 0x5e20 0xfc18 -> true mute 0.0f (-100 dB) for Height L/R
    #   jr 0x000AA822
    # not_3d_off:
    #   cmp 2, r1             ; 0x0a62 -> Bank 2 (5.1.2) only for discrete Height scaling
    #   bnz normal            ; cond=0xA (Bank 1 5.1 Low/Med/High/Bypass -> stock)
    #   cmp 2, r27            ; 0xda62 -> r27 <= 2 (Bypass=0 or Low=2; Off=1 handled above) -> 0.0 dB
    #   ble height_zero       ; cond=0x7
    #   addi -2, r27, r11     ; 0x5e1b 0xfffe -> 1 (Med), 2 (High)
    #   shl 1, r11            ; 0x5ac1 -> *2
    #   mov r11, r1           ; 0x080b -> r1 = *2
    #   shl 2, r1             ; 0x0ac2 -> r1 = *8
    #   add r1, r11           ; 0x59c1 -> r11 = *10
    #   mov r11, r1           ; 0x080b -> r1 = *10
    #   shl 1, r1             ; 0x0ac1 -> r1 = *20
    #   add r1, r11           ; 0x59c1 -> r11 = *30 (+3.0 dB Med, +6.0 dB High)
    #   jr 0x000AA822
    # height_zero:
    #   mov r0, r11           ; 0x5800 -> 0.0 dB (unity 1.0f)
    #   jr 0x000AA822
    # normal:
    #   cmp r0, r27           ; 0xd9e0
    #   bgt after1            ; cond=0xF
    #   jr 0x000AA822
    # after1:
    #   jr 0x000AA7DE
    c1 = bytearray()
    pc1 = lambda: cave1_pc + len(c1)
    c1 += struct.pack("<HH", 0x0ECC, 0x0001)  # andi 1, r12, r1
    bz1 = len(c1); c1 += b"\x00\x00"          # bz normal
    c1 += struct.pack("<H", 0x626F)           # cmp 15, r12
    ble_surr = len(c1); c1 += b"\x00\x00"     # ble normal (keep pair_b[0..7] stock!)
    c1 += bytes.fromhex("84 0f 71 be")        # ld.bu -0x4190[gp], r1 (transition state)
    c1 += struct.pack("<HH", 0x0E01, 0xFF01)  # addi -255, r1, r1 (Z=1 iff 0xFF mute)
    bz_mute = len(c1); c1 += b"\x00\x00"      # bz normal
    c1 += bytes.fromhex("84 0f 71 c2")        # ld.bu -0x3D90[gp], r1
    c1 += struct.pack("<H", 0x0A61)           # cmp 1, r1
    blt_bank = len(c1); c1 += b"\x00\x00"     # blt normal
    c1 += struct.pack("<H", 0xDA61)           # cmp 1, r27
    bnz_off = len(c1); c1 += b"\x00\x00"      # bnz not_3d_off
    c1 += struct.pack("<HH", 0x5E20, 0xFC18)  # movea -1000, r0, r11 (-100 dB = 0.0f)
    c1 += v850_jr32(pc1(), 0x000AA822)

    not_off_pc = pc1()
    c1[bnz_off : bnz_off + 2] = v850_bcond(0xA, cave1_pc + bnz_off, not_off_pc)
    c1 += struct.pack("<H", 0x0A62)           # cmp 2, r1
    bnz_b2 = len(c1); c1 += b"\x00\x00"       # bnz normal
    c1 += struct.pack("<H", 0xDA62)           # cmp 2, r27
    ble_hz = len(c1); c1 += b"\x00\x00"       # ble height_zero
    c1 += struct.pack("<HH", 0x5E1B, 0xFFFE)  # addi -2, r27, r11
    c1 += struct.pack("<H", 0x5AC1)           # shl 1, r11 (*2)
    c1 += struct.pack("<H", 0x080B)           # mov r11, r1
    c1 += struct.pack("<H", 0x0AC2)           # shl 2, r1 (*8)
    c1 += struct.pack("<H", 0x59C1)           # add r1, r11 (*10)
    c1 += struct.pack("<H", 0x080B)           # mov r11, r1
    c1 += struct.pack("<H", 0x0AC1)           # shl 1, r1 (*20)
    c1 += struct.pack("<H", 0x59C1)           # add r1, r11 (*30: +3 / +6 dB)
    c1 += v850_jr32(pc1(), 0x000AA822)

    hz_pc = pc1()
    c1[ble_hz : ble_hz + 2] = v850_bcond(0x7, cave1_pc + ble_hz, hz_pc)
    c1 += struct.pack("<H", 0x5800)           # mov r0, r11 (0.0 dB)
    c1 += v850_jr32(pc1(), 0x000AA822)

    norm1_pc = pc1()
    for pos, cond in ((bz1, 0x2), (ble_surr, 0x7), (bz_mute, 0x2), (blt_bank, 0x6), (bnz_b2, 0xA)):
        c1[pos : pos + 2] = v850_bcond(cond, cave1_pc + pos, norm1_pc)

    c1 += bytes.fromhex("e0 d9")              # cmp r0, r27
    bgt1 = len(c1); c1 += b"\x00\x00"
    c1 += v850_jr32(pc1(), 0x000AA822)
    after1_pc = pc1()
    c1[bgt1 : bgt1 + 2] = v850_bcond(0xF, cave1_pc + bgt1, after1_pc)
    c1 += v850_jr32(pc1(), 0x000AA7DE)
    assert len(c1) <= 112, f"Cave 1 overflow: {len(c1)}"
    buf[cave1_off : cave1_off + len(c1)] = c1

    # 3. Matrix writer hook at loc_A9138 (Flash 0x000A9138 / Apl 0x069138) -> cave 0x000EE8B0 (Apl 0x0AE8B0)
    mhook_off = 0x069138
    mhook_pc = APL_BASE + mhook_off
    assert buf[mhook_off : mhook_off + 4] == bytes.fromhex("20 0e 22 fc"), "Unexpected bytes at 0x069138"

    cave2_off = 0x0AE8B0
    cave2_pc = APL_BASE + cave2_off
    assert buf[cave2_off : cave2_off + 64] == b"\xff" * 64, "Cave 0x0AE8B0 not empty"
    buf[mhook_off : mhook_off + 4] = v850_jr32(mhook_pc, cave2_pc)

    # Cave 2 (0x000EE8B0):
    #   In sub_A91BC (loc_A9040..loc_A9150):
    #     r26 = input index  (0=L, 1=R, 2=C, 3=LFE, 4=Ls, 5=Rs, 6=Ch6/TFL, 7=Ch7/TFR)
    #     r13 = output index (0=BusL, 1=BusR, 2=BusC, 3=BusLFE, 4=BusLs, 5=BusRs, 6=Bus7, 7=Bus8)
    #     RAM read: matrix[r13*8 + r26], SHARC write: 0xC022A + r26*8 + r13
    #   Explicitly drive cell (out=6, in=6) -> DM(0x0C0260) from active bank (-0x3D90[gp]) so
    #   SHARC hook 0x133410 never depends on vehicle A07 dataset contents (e.g. Q5L 80D909510B):
    #     - Bank 0/1 (stereo / 5.1): force -1000 (-99 dB = 1.12e-5f < 0x3C000000) -> hook CLOSED
    #     - Bank 2   (8ch 5.1.2):    force 0     (  0 dB = 1.0f    >= 0x3C000000) -> hook OPEN
    #   (Safe on Bank 0/1 because Ch6 is unused; safe on Bank 2 because hook zeroes buf 36/37
    #    before C4AED runs.)
    #   ld.bu -0x3D90[gp], r1 ; 84 0f 71 c2 -> matrix bank (0=2.0, 1=5.1, 2=5.1.2)
    #   cmp 6, r13            ; 0x6a66 -> out == 6 (Bus7)?
    #   bnz not_gate          ; cond=0xA
    #   cmp 6, r26            ; 0xd266 -> in == 6 (Ch6/TFL)?
    #   bnz not_gate          ; cond=0xA
    #   cmp 2, r1             ; 0x0a62 -> Bank 2 (5.1.2)?
    #   bz gate_open          ; cond=0x2
    #   movea -1000, r0, r12  ; 0x6620 0xfc18 -> Bank 0/1: force DM(0x0C0260) < -42 dB (hook CLOSED)
    #   br mnorm              ; cond=0x5
    # gate_open:
    #   mov r0, r12           ; 0x6000 -> Bank 2: force DM(0x0C0260) = 0 dB = 1.0f (hook OPEN)
    #   br mnorm              ; cond=0x5
    # not_gate:
    #   cmp 1, r1             ; 0x0a61 -> Bank >= 1?
    #   blt mnorm             ; cond=0x6 (Stereo Bank 0 other 63 cells untouched)
    #   cmp 3, r13            ; 0x6a63 -> compare out vs 3 (BusLFE)
    #   bz mnorm              ; cond=0x2 (BusLFE stays 100% stock hardware 33-66 Hz bass management)
    #   bgt check_rear        ; cond=0xF (out >= 4: BusLs/BusRs/Bus7/Bus8)
    #   cmp r13, r26          ; 0xd1ed -> out <= 2 (BusL/BusR/BusC): in == out?
    #   bz mnorm              ; cond=0x2
    #   movea -1000, r0, r12  ; 0x6620 0xfc18 -> mute C->L/R and L/R->C crosstalk
    #   br mnorm              ; cond=0x5
    # check_rear:
    #   cmp 1, r26            ; 0xd261 -> in <= 1 (Front L/R)
    #   bgt mnorm             ; cond=0xF
    #   movea -1000, r0, r12  ; 0x6620 0xfc18 -> mute -3 dB L/R bleed into Ls/Rs/Effect
    # mnorm:
    #   movea -990, r0, r1    ; 20 0e 22 fc (restored from 0x000A9138)
    #   jr 0x000A913C
    c2 = bytearray()
    pc2 = lambda: cave2_pc + len(c2)
    c2 += bytes.fromhex("84 0f 71 c2")
    c2 += struct.pack("<H", 0x6A66)  # cmp 6, r13
    m_bnz_g1 = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<H", 0xD266)  # cmp 6, r26
    m_bnz_g2 = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<H", 0x0A62)  # cmp 2, r1
    m_bz_open = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<HH", 0x6620, 0xFC18)  # movea -1000, r0, r12
    m_br_gclose = len(c2); c2 += b"\x00\x00"

    gate_open_pc = pc2()
    c2[m_bz_open : m_bz_open + 2] = v850_bcond(0x2, cave2_pc + m_bz_open, gate_open_pc)
    c2 += struct.pack("<H", 0x6000)  # mov r0, r12 (0.0 dB)
    m_br_gopen = len(c2); c2 += b"\x00\x00"

    not_gate_pc = pc2()
    for pos in (m_bnz_g1, m_bnz_g2):
        c2[pos : pos + 2] = v850_bcond(0xA, cave2_pc + pos, not_gate_pc)
    c2 += struct.pack("<H", 0x0A61)  # cmp 1, r1
    m_blt_bank = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<H", 0x6A63)  # cmp 3, r13 (compare out vs BusLFE)
    m_bz_lfe = len(c2); c2 += b"\x00\x00"
    m_bgt_rear = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<H", 0xD1ED)  # cmp r13, r26 (in == out)
    m_bz_diag = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<HH", 0x6620, 0xFC18)  # movea -1000, r0, r12
    m_br_done = len(c2); c2 += b"\x00\x00"

    rear_pc = pc2()
    c2[m_bgt_rear : m_bgt_rear + 2] = v850_bcond(0xF, cave2_pc + m_bgt_rear, rear_pc)
    c2 += struct.pack("<H", 0xD261)  # cmp 1, r26 (in <= 1)
    m_bgt_in = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<HH", 0x6620, 0xFC18)  # movea -1000, r0, r12

    mnorm_pc = pc2()
    for pos, cond in (
        (m_br_gclose, 0x5),
        (m_br_gopen, 0x5),
        (m_blt_bank, 0x6),
        (m_bz_lfe, 0x2),
        (m_bz_diag, 0x2),
        (m_br_done, 0x5),
        (m_bgt_in, 0xF),
    ):
        c2[pos : pos + 2] = v850_bcond(cond, cave2_pc + pos, mnorm_pc)

    c2 += bytes.fromhex("20 0e 22 fc")
    c2 += v850_jr32(pc2(), 0x000A913C)
    assert len(c2) <= 64, f"Cave 2 overflow: {len(c2)}"
    buf[cave2_off : cave2_off + len(c2)] = c2

    # 4. Flatten C4AB7 loudness (0x000A8984 / Apl 0x068984): ld.h [r18], r17 -> mov r0, r17; nop
    c4_off = 0x068984
    assert buf[c4_off : c4_off + 4] == struct.pack("<HH", 0x8F32, 0x0000), "Unexpected bytes at 0x068984"
    buf[c4_off : c4_off + 4] = struct.pack("<HH", 0x8800, 0x0000)

    # 5. C4A54 input-delay alignment for discrete Height ch6/ch7 (+1719 samples = 1632 C4AF7 + 87 C4B0F):
    #    5a. Lower uniform max clamp at 0x000A9E3A (Apl 0x069E3A) from 9600 to 9170 samples so
    #        8*base + 2*1719 <= 76798 <= 76800 (SHARC 0x124517 ring sum limit DM(0xC4A61)).
    dclamp_off = 0x069E3A
    assert buf[dclamp_off : dclamp_off + 4] == struct.pack("<HH", 0x5E20, 9600), "Unexpected bytes at 0x069E3A"
    buf[dclamp_off : dclamp_off + 4] = struct.pack("<HH", 0x5E20, 9170)

    #    5b. Hook st.w r28, 0[r17] at 0x000A9E96 (Apl 0x069E96) -> cave 0x000EE8F0 (Apl 0x0AE8F0)
    dhook_off = 0x069E96
    dhook_pc = APL_BASE + dhook_off
    assert buf[dhook_off : dhook_off + 4] == bytes.fromhex("71 e7 01 00"), "Unexpected bytes at 0x069E96"

    cave3_off = 0x0AE8F0
    cave3_pc = APL_BASE + cave3_off
    assert buf[cave3_off : cave3_off + 32] == b"\xff" * 32, "Cave 0x0AE8F0 not empty"
    buf[dhook_off : dhook_off + 4] = v850_jr32(dhook_pc, cave3_pc)

    # Cave 3 (0x000EE8F0):
    #   r11 = channel index (0..7), r17 = &spi_buf[slot], r28 = base delay (0..9170), r1 = dead scratch.
    #   cmp 6, r11            ; 0x5A66 -> ch6..7 (TFL/TFR)?
    #   blt dnorm             ; cond=0x6 (ch0..5 -> untouched base delay r28)
    #   movea 1719, r28, r1   ; 0x0E3C 0x06B7 -> r1 = r28 + 1719 (aligns R276/R277 to FL/FR!)
    #   st.w r1, 0[r17]       ; 0x0F71 0x0001
    #   jr 0x000A9E9A
    # dnorm:
    #   st.w r28, 0[r17]      ; 0xE771 0x0001 (restored from 0x000A9E96)
    #   jr 0x000A9E9A
    c3 = bytearray()
    pc3 = lambda: cave3_pc + len(c3)
    c3 += struct.pack("<H", 0x5A66)              # cmp 6, r11
    d_blt = len(c3); c3 += b"\x00\x00"           # blt dnorm
    c3 += struct.pack("<HH", 0x0E3C, 1719)       # movea 1719, r28, r1
    c3 += struct.pack("<HH", 0x0F71, 0x0001)     # st.w r1, 0[r17]
    c3 += v850_jr32(pc3(), 0x000A9E9A)

    dnorm_pc = pc3()
    c3[d_blt : d_blt + 2] = v850_bcond(0x6, cave3_pc + d_blt, dnorm_pc)
    c3 += struct.pack("<HH", 0xE771, 0x0001)     # st.w r28, 0[r17]
    c3 += v850_jr32(pc3(), 0x000A9E9A)
    assert len(c3) <= 32, f"Cave 3 overflow: {len(c3)}"
    buf[cave3_off : cave3_off + len(c3)] = c3

    _verify_v850_caves(bytes(buf))
    print(
        f"[+] Patched & verified V850: Sink 0x32 -> 0x0D/0x0F, C4AB7 flat 0 dB, "
        f"pair_b cave ({len(c1)} B @ 0x{cave1_pc:06X}), "
        f"matrix cave ({len(c2)} B @ 0x{cave2_pc:06X}, Bus_LFE stock), "
        f"C4A54 delay cave ({len(c3)} B @ 0x{cave3_pc:06X}, +1719 samp ch6/ch7)"
    )


def _exec_v850_cave(
    buf: bytes,
    entry_pc: int,
    regs: dict[int, int],
    bank: int,
    exits: set[int],
    trans_state: int = 0x5A,
) -> tuple[int, dict[int, int]]:
    """Minimal exact V850 machine-code emulator for verifying Cave 1, Cave 2 & Cave 3 bytes."""
    r = {i: 0 for i in range(32)}
    for k, v in regs.items():
        r[k] = v & 0xFFFFFFFF
    pc = entry_pc
    z_flag = s_flag = ov_flag = False
    for _ in range(64):
        if pc in exits:
            return pc, r
        off = pc - APL_BASE
        hw = struct.unpack_from("<H", buf, off)[0]
        r[0] = 0
        if (hw & 0xFFC0) == 0x0780:  # JR disp22 (r2 == 0)
            w1 = struct.unpack_from("<H", buf, off + 2)[0]
            disp = ((hw & 0x3F) << 16) | (w1 & 0xFFFE)
            if disp & (1 << 21):
                disp -= 1 << 22
            pc = (pc + disp) & 0xFFFFFFFF
        elif (hw & 0x0780) == 0x0580:  # Bcond disp9
            cond = hw & 0xF
            d9 = (((hw >> 11) & 0x1F) << 4) | (((hw >> 4) & 0x7) << 1)
            if d9 & 0x100:
                d9 -= 0x200
            lt = s_flag != ov_flag
            take = {
                0x2: z_flag,              # bz
                0x5: True,                # br
                0x6: lt,                  # blt
                0x7: z_flag or lt,        # ble
                0xA: not z_flag,          # bnz
                0xF: (not z_flag) and (not lt),  # bgt
            }[cond]
            pc = (pc + (d9 if take else 2)) & 0xFFFFFFFF
        elif hw == 0x0F84 and struct.unpack_from("<H", buf, off + 2)[0] == 0xC271:  # ld.bu -0x3D90[gp], r1
            r[1] = bank & 0xFF
            pc += 4
        elif hw == 0x0F84 and struct.unpack_from("<H", buf, off + 2)[0] == 0xBE71:  # ld.bu -0x4190[gp], r1
            r[1] = trans_state & 0xFF
            pc += 4
        elif (hw & 0x07E0) == 0x0760:  # st.w reg2, disp16[reg1] (bit 0 of w1 == 1)
            w1 = struct.unpack_from("<H", buf, off + 2)[0]
            assert (w1 & 1) == 1, f"Expected st.w at 0x{pc:06X}"
            r2 = (hw >> 11) & 0x1F
            r1 = hw & 0x1F
            disp = (w1 & 0xFFFE) - (0x10000 if (w1 & 0x8000) else 0)
            r["st_addr"] = (r[r1] + disp) & 0xFFFFFFFF
            r["st_val"] = r[r2]
            pc += 4
        elif (hw & 0x07E0) in (0x0600, 0x0620, 0x06C0):  # addi / movea / andi
            w1 = struct.unpack_from("<H", buf, off + 2)[0]
            op = (hw >> 5) & 0x3F
            r2 = (hw >> 11) & 0x1F
            r1 = hw & 0x1F
            s16 = w1 - 0x10000 if (w1 & 0x8000) else w1
            if op == 0x36:  # andi
                val = (r[r1] & w1) & 0xFFFFFFFF
                r[r2] = val
                z_flag, s_flag, ov_flag = (val == 0), False, False
            elif op == 0x31:  # movea (no flags)
                r[r2] = (r[r1] + s16) & 0xFFFFFFFF
            elif op == 0x30:  # addi
                a = r[r1] - 0x100000000 if r[r1] & 0x80000000 else r[r1]
                res = a + s16
                val = res & 0xFFFFFFFF
                r[r2] = val
                z_flag = val == 0
                s_flag = bool(val & 0x80000000)
                ov_flag = res < -0x80000000 or res > 0x7FFFFFFF
            pc += 4
        else:
            op = (hw >> 5) & 0x3F
            r2 = (hw >> 11) & 0x1F
            r1 = hw & 0x1F
            s5 = r1 - 32 if (r1 & 16) else r1
            a = r[r2] - 0x100000000 if r[r2] & 0x80000000 else r[r2]
            if op == 0x13:  # cmp imm5, reg2 (reg2 - imm5)
                res = a - s5
                val = res & 0xFFFFFFFF
                z_flag, s_flag = (val == 0), bool(val & 0x80000000)
                ov_flag = res < -0x80000000 or res > 0x7FFFFFFF
            elif op == 0x0F:  # cmp reg1, reg2 (reg2 - reg1)
                b = r[r1] - 0x100000000 if r[r1] & 0x80000000 else r[r1]
                res = a - b
                val = res & 0xFFFFFFFF
                z_flag, s_flag = (val == 0), bool(val & 0x80000000)
                ov_flag = res < -0x80000000 or res > 0x7FFFFFFF
            elif op == 0x00:  # mov reg1, reg2
                r[r2] = r[r1]
            elif op == 0x0E:  # add reg1, reg2
                b = r[r1] - 0x100000000 if r[r1] & 0x80000000 else r[r1]
                res = a + b
                val = res & 0xFFFFFFFF
                r[r2] = val
                z_flag, s_flag = (val == 0), bool(val & 0x80000000)
                ov_flag = res < -0x80000000 or res > 0x7FFFFFFF
            elif op == 0x16:  # shl imm5, reg2
                val = (r[r2] << r1) & 0xFFFFFFFF
                r[r2] = val
                z_flag, s_flag, ov_flag = (val == 0), bool(val & 0x80000000), False
            else:
                raise AssertionError(f"Unsupported V850 opcode 0x{hw:04X} @ 0x{pc:06X}")
            pc += 2
    raise AssertionError(f"V850 cave @ 0x{entry_pc:06X} did not terminate")


def _verify_v850_caves(buf: bytes) -> None:
    """Exhaustively execute Cave 1 (3 banks x 5 rows x 20 slots) and Cave 2 (3 banks x 8x8 cells)."""
    def s32(v: int) -> int:
        return v - 0x100000000 if v & 0x80000000 else v

    # Cave 1 verification via hook site 0x000AA7DA (all 3 transition states x 3 banks x 5 rows x 20 slots)
    for trans_state in (0x5A, 0xAA, 0xFF):
        for bank in (0, 1, 2):
            for r27 in (0, 1, 2, 3, 4):
                for r12 in range(20):
                    init_r11 = -1000 if trans_state == 0xFF else 77
                    exit_pc, regs = _exec_v850_cave(
                        buf, 0x000AA7DA, {11: init_r11, 12: r12, 27: r27}, bank, {0x000AA7DE, 0x000AA822},
                        trans_state=trans_state,
                    )
                    r11 = s32(regs[11])
                    is_height_b = (r12 in (17, 19))
                    if not is_height_b or bank == 0 or trans_state == 0xFF:
                        assert r11 == init_r11, (
                            f"Cave1 mutated stock/mute path state={trans_state:#x} bank={bank} r27={r27} r12={r12}: {r11}"
                        )
                        assert exit_pc == (0x000AA7DE if r27 > 0 else 0x000AA822)
                    elif r27 == 1:
                        assert r11 == -1000 and exit_pc == 0x000AA822, f"Cave1 3D-Off failed: bank={bank} r12={r12}"
                    elif bank == 1:
                        assert r11 == init_r11 and exit_pc == (0x000AA7DE if r27 > 0 else 0x000AA822)
                    else:  # bank == 2, height pair_b, r27 != 1, not in mute transition
                        want = {0: 0, 2: 0, 3: 30, 4: 60}[r27]
                        assert r11 == want and exit_pc == 0x000AA822, (
                            f"Cave1 Bank2 Height failed: r27={r27} r12={r12} got {r11} want {want}"
                        )

    # Cave 2 verification via hook site 0x000A9138 (all 3 banks x 8 outputs x 8 inputs x 3 dataset sentinels)
    for init_r12 in (-1000, 0, 55):
        for bank in (0, 1, 2):
            for r13 in range(8):      # output bus: 0=L,1=R,2=C,3=LFE,4=Ls,5=Rs,6=Bus7,7=Bus8
                for r26 in range(8):  # input ch:   0=L,1=R,2=C,3=LFE,4=Ls,5=Rs,6=TFL,7=TFR
                    exit_pc, regs = _exec_v850_cave(
                        buf, 0x000A9138, {12: init_r12, 13: r13, 26: r26}, bank, {0x000A913C}
                    )
                    assert exit_pc == 0x000A913C and s32(regs[1]) == -990
                    r12 = s32(regs[12])
                    if r13 == 6 and r26 == 6:
                        want = 0 if bank == 2 else -1000  # DM(0x0C0260) explicit Bank 2 gate
                    elif bank == 0:
                        want = init_r12
                    elif r13 == 3:
                        want = init_r12  # Bus_LFE stays 100% stock hardware bass management!
                    elif r13 <= 2:
                        want = -1000 if (r26 != r13) else init_r12  # BusL/R/C diagonal only
                    else:
                        want = -1000 if (r26 <= 1) else init_r12    # BusLs/Rs/7/8 mute Front L/R bleed only
                    assert r12 == want, (
                        f"Cave2 mismatch init={init_r12} bank={bank} out={r13} in={r26}: got {r12} want {want}"
                    )

    # Cave 3 verification via hook site 0x000A9E96 (all 8 channels x representative base delays)
    for base_delay in (0, 1, 64, 1833, 9170):
        total_sum = 0
        for ch in range(8):
            target_ptr = 0xFFFF1000 + ch * 4
            exit_pc, regs = _exec_v850_cave(
                buf, 0x000A9E96, {11: ch, 17: target_ptr, 28: base_delay}, 2, {0x000A9E9A}
            )
            assert exit_pc == 0x000A9E9A
            assert regs[11] == ch and regs[17] == target_ptr and regs[28] == base_delay
            want_delay = base_delay + (1719 if ch >= 6 else 0)
            assert regs["st_addr"] == target_ptr and regs["st_val"] == want_delay, (
                f"Cave3 mismatch ch={ch} base={base_delay}: got {regs.get('st_val')} want {want_delay}"
            )
            total_sum += want_delay
        assert total_sum <= 76800, f"C4A54 8-ch delay sum overflow: {total_sum} > 76800"


def build_sharc_hook(hook_addr: int, ret_addr: int) -> list[int]:
    """Assemble SHARC VISA 16-bit words for discrete 5.1.2 copy/zero hook."""
    words: list[int] = []

    def emit(*w: int) -> None:
        words.extend(w)

    def rel24(target: int, from_addr: int) -> tuple[int, int]:
        disp = target - from_addr
        assert -0x800000 <= disp <= 0x7FFFFF, f"SHARC rel24 out of range: {disp}"
        off = disp & 0xFFFFFF
        # Bits 31:24 carry (DB)/(LA)/(CI) control flags and MUST remain 0x00 for plain JUMP.
        return (off >> 16) & 0xFF, off & 0xFFFF

    # Guard: if R13 <= 0, stock jumped 0x124E71 -> 0x124EA8 (skipping the 8-ch loop so I1 != base+13)
    emit(0xC22D)                  # R2 = PASS R13
    jle_idx = len(words)
    emit(0x0704, 0x0000, 0x0000)  # IF LE JUMP done

    # Only run in Bank 2 (5.1.2): DM(0xC0260) >= 0.0078125f (-42 dB; Bank 2 min is -7 dB, Bank 0/1 = 0.0f)
    emit(0x1001, 0x000C, 0x0260)  # R1 = DM(0xC0260)
    emit(0x0F02, 0x3C00, 0x0000)  # R2 = 0x3C000000 (0.0078125f)
    emit(0xCB12)                  # COMP(F1, F2)
    jlt_idx = len(words)
    emit(0x0702, 0x0000, 0x0000)  # IF LT JUMP done

    # Copy port 36 (I1-10) -> port 40 (I1-2) and zero port 36.
    # ADSP-214xx VISA rule: the last 4 instructions of any DO...UNTIL LCE loop MUST be 48-bit (3 words).
    emit(0x0F82, 0x0000)          # R2 = 0x0
    emit(0x1601, 0xFFFF, 0xFFF6)  # I1 = MODIFY(I1, -10) -> port 36
    emit(0x437E, 0x083F)          # I0 = DM(M5, I1)
    emit(0x1601, 0x0000, 0x0008)  # I1 = MODIFY(I1, +8)  -> port 40
    emit(0x437E, 0x093F)          # I2 = DM(M5, I1)
    emit(0x0D0D, 0x0000, 0x0009)  # LCNTR = R13, DO +9 UNTIL LCE
    emit(0x417E, 0x0080, 0x0000)  # R1 = DM(M5, I0)
    emit(0x51BE, 0x8100, 0x0000)  # DM(I0, M6) = R2
    emit(0x55BE, 0x8080, 0x0000)  # DM(I2, M6) = R1

    # Copy port 37 (I1-7) -> port 41 (I1+1) and zero port 37.
    emit(0x1601, 0xFFFF, 0xFFF9)  # I1 = MODIFY(I1, -7)  -> port 37
    emit(0x437E, 0x083F)          # I0 = DM(M5, I1)
    emit(0x1601, 0x0000, 0x0008)  # I1 = MODIFY(I1, +8)  -> port 41
    emit(0x437E, 0x093F)          # I2 = DM(M5, I1)
    emit(0x0D0D, 0x0000, 0x0009)  # LCNTR = R13, DO +9 UNTIL LCE
    emit(0x417E, 0x0080, 0x0000)  # R1 = DM(M5, I0)
    emit(0x51BE, 0x8100, 0x0000)  # DM(I0, M6) = R2
    emit(0x55BE, 0x8080, 0x0000)  # DM(I2, M6) = R1

    done_addr = hook_addr + len(words)
    for idx in (jle_idx, jlt_idx):
        hi, lo = rel24(done_addr, hook_addr + idx)
        words[idx + 1] = hi
        words[idx + 2] = lo

    emit(0x9A08, 0x0105)          # R2 = DM(+5, I5)
    emit(0xC222)                  # R2 = PASS R2
    jmp_addr = hook_addr + len(words)
    hi, lo = rel24(ret_addr, jmp_addr)
    emit(0x073E, hi, lo)          # JUMP 0x124EAB
    return words


def _sharc_boot_checksum(stream: bytes) -> int:
    """Exact simulation of Alpine ADSP-21489 boot kernel DM(0x0BDFFF) checksum (0x08C0D1..0x08C07A)."""
    r15 = sum(struct.unpack_from("<384I", stream, 0)) & 0xFFFFFFFF
    pos = sharc_ex.BOOT_KERNEL_SIZE  # 0x600
    while True:
        tag, cnt, addr = struct.unpack_from("<3I", stream, pos)
        r15 = (r15 + tag + cnt + addr) & 0xFFFFFFFF
        pos += 12
        if tag == 0:
            break
        if tag in (1, 2):
            continue
        if tag == 3:
            n32 = (cnt + 1) // 2
        elif tag == 4:
            n32 = cnt
        elif tag == 5:
            n32 = ((cnt + 1) // 2) * 3
        elif tag == 6:
            n32 = cnt * 2
        else:
            raise ValueError(f"Unsupported SHARC boot tag {tag} at {pos - 12:#x}")
        r15 = (r15 + sum(struct.unpack_from(f"<{n32}I", stream, pos))) & 0xFFFFFFFF
        pos += n32 * 4
    return ((~r15) + 1) & 0xFFFFFFFF


def _block0_phys_span(b: sharc_ex.Block) -> tuple[int, int] | None:
    """Project an ADSP-21489 Block 0 SRAM LDR block onto physical bytes [0x00000..0x30000)."""
    if b.tag in (2, 5) and 0x08C000 <= b.address < 0x094000:
        start = (b.address - 0x08C000) * 6
        return start, start + b.count * 6
    if b.tag in (1, 4) and 0x092000 <= b.address < 0x09E000:
        start = (b.address - 0x092000) * 4
        return start, start + b.count * 4
    if b.tag in (1, 3) and 0x124000 <= b.address < 0x13C000:
        start = (b.address - 0x124000) * 2
        return start, start + b.count * 2
    return None


def _verify_sharc_stream(
    orig_decoded: bytes,
    new_decoded: bytes,
    hook_addr: int,
    hook_len: int,
    pad_addr: int,
) -> None:
    """Self-verify patched SHARC LDR: physical Block 0 SRAM non-overlap across ALL tags (1..5),
    lossless block merge, schedule reorder, Symphoria LCNTR=3, valid rel24 jumps, 48-bit DO loops."""
    def load_maps(stream: bytes) -> tuple[dict[int, int], dict[int, int], bytearray, bytearray]:
        pm: dict[int, int] = {}
        dm: dict[int, int] = {}
        phys_used = bytearray(0x30000)
        phys_bytes = bytearray(0x30000)
        for b in sharc_ex.parse_blocks(stream):
            span = _block0_phys_span(b)
            if span is not None:
                s, e = span
                assert 0 <= s <= e <= 0x30000, f"Block 0 out of bounds: {b} -> {s:#x}..{e:#x}"
                # Ensure no two blocks in the same stream alias the same physical SRAM bytes.
                for off in range(s, e):
                    assert phys_used[off] == 0, f"Physical Block 0 SRAM overlap at byte {off:#x} (block {b})"
                    phys_used[off] = 1
                if b.tag in (3, 4, 5):
                    raw = stream[b.offset + 12 : b.offset + 12 + (e - s)]
                    phys_bytes[s:e] = raw
                elif b.tag in (1, 2):
                    phys_bytes[s:e] = b"\x00" * (e - s)
            if b.tag == 3:
                for idx, w in enumerate(struct.unpack_from(f"<{b.count}H", stream, b.offset + 12)):
                    pm[b.address + idx] = w
            elif b.tag == 1 and b.address >= 0x100000:
                for idx in range(b.count):
                    pm[b.address + idx] = 0
            elif b.tag == 1 and b.address < 0x100000:
                for idx in range(b.count):
                    dm[b.address + idx] = 0
            elif b.tag == 4:
                for idx, w in enumerate(struct.unpack_from(f"<{b.count}I", stream, b.offset + 12)):
                    dm[b.address + idx] = w
        return pm, dm, phys_used, phys_bytes

    orig_pm, orig_dm, orig_phys_used, orig_phys_bytes = load_maps(orig_decoded)
    new_pm, new_dm, new_phys_used, new_phys_bytes = load_maps(new_decoded)

    # 1. Verify physical Block 0 SRAM: every stock byte (including tag=5 INIT_L48 blk[2]
    #    @ NW 0x091090..0x091156 -> phys 0x1E360..0x1E804 and tag=1 ZERO_L32 blk[3]) is preserved
    #    byte-for-byte outside our 2 patched instruction sites (0x124E32 and 0x124EA8..0x124EAA).
    patched_phys: set[int] = set()
    for sw_addr in (0x124E32, 0x124EA8, 0x124EA9, 0x124EAA):
        po = (sw_addr - 0x124000) * 2
        patched_phys.add(po)
        patched_phys.add(po + 1)
    for off in range(0x30000):
        if orig_phys_used[off]:
            assert new_phys_used[off], f"Stock Block 0 byte {off:#x} dropped"
            if off not in patched_phys:
                assert new_phys_bytes[off] == orig_phys_bytes[off], (
                    f"Stock Block 0 byte {off:#x} corrupted: {new_phys_bytes[off]:#x} != {orig_phys_bytes[off]:#x}"
                )

    # Verify hook & pad sit strictly in previously-free Block 0 SRAM.
    hook_phys_s = (hook_addr - 0x124000) * 2
    hook_phys_e = hook_phys_s + hook_len * 2
    assert all(orig_phys_used[o] == 0 for o in range(hook_phys_s, hook_phys_e)), (
        f"SHARC hook @ {hook_addr:#x} overlaps stock Block 0 SRAM!"
    )
    pad_phys_s = (pad_addr - 0x124000) * 2
    assert orig_phys_used[pad_phys_s] == 0, f"SHARC pad @ {pad_addr:#x} overlaps stock Block 0 SRAM!"

    # 2. Verify lossless PM merge & Symphoria LCNTR=3 & DM schedule/port edits
    for addr, val in orig_pm.items():
        if addr in (0x124E32, 0x124EA8, 0x124EA9, 0x124EAA):
            continue
        assert new_pm.get(addr) == val, f"PM mismatch at {addr:#x}: {new_pm.get(addr):#x} != {val:#x}"

    n_lc, desc_lc, tgt_lc = visa.decode(new_pm, 0x124E31)
    assert n_lc == 3 and desc_lc == "LCNTR=3, DO 0x124e60 UNTIL LCE" and tgt_lc == 0x124E60, (
        f"Bad Symphoria LCNTR patch: {(n_lc, desc_lc, tgt_lc)}"
    )

    assert [new_dm[0xC579F + k] for k in range(3)] == [0x0C4AE3, 0x0C4AE8, 0x0C4AD9], (
        f"Bad SHARC schedule order: {[hex(new_dm[0xC579F + k]) for k in range(3)]}"
    )
    assert new_dm[0x0C57E4] == 0x5D555555, (
        f"Bad SHARC boot-mode bitmask DM[0x0C57E4]: {new_dm[0x0C57E4]:#010x} != 0x5D555555"
    )
    # Simulate 0x129219 across all 79 schedule slots and verify exact per-descriptor boot-flag equivalence.
    def _boot_flags_by_desc(dm_map: dict[int, int]) -> dict[int, int]:
        out: dict[int, int] = {}
        for slot in range(79):
            desc = dm_map[0x0C5794 + slot]
            flag = (dm_map[0x0C57E4 + (slot // 16)] >> (2 * (slot % 16))) & 3
            out[desc] = flag
        return out
    orig_flags = _boot_flags_by_desc(orig_dm)
    new_flags = _boot_flags_by_desc(new_dm)
    assert new_flags == orig_flags and new_flags[0x0C4AD9] == 3, (
        f"SHARC 0x129219 boot-mode flag mismatch for first_b: orig={orig_flags.get(0x0C4AD9)} new={new_flags.get(0x0C4AD9)}"
    )
    assert [new_dm[0xC5448 + k] for k in range(5)] == [24, 23, 22, 36, 37], (
        f"Bad first_b input ports: {[new_dm[0xC5448 + k] for k in range(5)]}"
    )
    assert new_dm.get(0x0C0260) == 0, f"DM(0x0C0260) must boot fail-closed (0.0f), got {new_dm.get(0x0C0260):#x}"
    assert [new_dm.get(0xE000C + k, 0) for k in range(8)] == [0, 0, 0, 0, 0, 0, 1719, 1719], (
        f"Bad C4A54 boot target delays: {[new_dm.get(0xE000C + k, 0) for k in range(8)]}"
    )
    for addr, val in orig_dm.items():
        if addr in (0x0C0260, 0xC579F, 0xC57A0, 0xC57A1, 0xC57E4, 0xC544B, 0xC544C, 0xE0012, 0xE0013):
            continue
        assert new_dm.get(addr) == val, f"DM mismatch at {addr:#x}: {new_dm.get(addr)} != {val}"

    # 3. Verify trampoline at 0x124EA8 (plain JUMP hook_addr, no DB/LA/CI flags)
    assert (new_pm[0x124EA9] >> 8) == 0, f"0x124EA8 JUMP has flag bits set: {new_pm[0x124EA9]:#06x}"
    n, desc, tgt = visa.decode(new_pm, 0x124EA8)
    assert n == 3 and desc == f"JUMP {hook_addr:#x}" and tgt == hook_addr, f"Bad trampoline: {(n, desc, tgt)}"

    # 4. Disassemble and validate every instruction in the hook
    pc = hook_addr
    end = hook_addr + hook_len
    decoded_insns: list[tuple[int, int, str, int | None]] = []
    while pc < end:
        n, desc, tgt = visa.decode(new_pm, pc)
        if (new_pm[pc] >> 8) == 7:
            assert (new_pm[pc + 1] >> 8) == 0, f"JUMP at {pc:#x} has flag bits set: {new_pm[pc+1]:#06x}"
            assert "(DB)" not in desc, f"Unexpected (DB) at {pc:#x}: {desc}"
        decoded_insns.append((pc, n, desc, tgt))
        pc += n
    assert pc == end, f"Hook end misaligned: {pc:#x} != {end:#x}"

    # 5. Enforce ADSP-214xx VISA rule: last 4 instructions (here all 3) of every DO loop must be 48-bit
    by_pc = {addr: (n, desc, tgt) for addr, n, desc, tgt in decoded_insns}
    for addr, n, desc, tgt in decoded_insns:
        if (new_pm[addr] >> 8) in (0x0C, 0x0D):
            assert tgt is not None and addr + n <= tgt < end
            p2 = addr + n
            body_sizes: list[int] = []
            while p2 <= tgt:
                bn, _, _ = by_pc[p2]
                body_sizes.append(bn)
                p2 += bn
            assert p2 == tgt + by_pc[tgt][0], f"DO target {tgt:#x} misaligned"
            for sz in body_sizes[-4:]:
                assert sz == 3, f"ADSP-214xx VISA violation in DO loop @ {addr:#x}: non-48-bit trailing insn ({sz}w)"

    # 6. Verify final instruction returns cleanly to 0x124EAB
    last_pc, _, last_desc, last_tgt = decoded_insns[-1]
    assert last_desc == "JUMP 0x124eab" and last_tgt == 0x124EAB, (
        f"Bad hook return at {last_pc:#x}: {last_desc}"
    )

    # 7. Verify SHARC boot kernel 32-bit checksum DM(0x0BDFFF) matches V850 sub_AD0AC (0xE5BD746D)
    orig_ck = _sharc_boot_checksum(orig_decoded)
    new_ck = _sharc_boot_checksum(new_decoded)
    assert orig_ck == STOCK_SHARC_BOOT_CHECKSUM, f"Unexpected stock SHARC boot checksum: {orig_ck:#010x}"
    assert new_ck == STOCK_SHARC_BOOT_CHECKSUM, (
        f"Patched SHARC boot checksum mismatch: {new_ck:#010x} != {STOCK_SHARC_BOOT_CHECKSUM:#010x}"
    )


def patch_sharc(buf: bytearray) -> None:
    raw_sharc = bytes(buf[SHARC_APL_OFF : SHARC_APL_OFF + SHARC_LEN])
    orig_decoded = sharc_ex.bit_reverse_bytes(raw_sharc)
    decoded = bytearray(orig_decoded)
    blocks = sharc_ex.parse_blocks(bytes(decoded))

    # 0. Boot DM(0x0C0260) (C4AED matrix[in=6][out=6], used as SHARC hook 0x133410 Bank 2 gate)
    #    fail-closed at 0.0f (instead of stock 1.0f identity) so stock Symphoria 3D stays intact
    #    even before V850 Cave 2 sends the first matrix upload.
    patched_gate_init = False
    for b in blocks:
        if b.tag == 4 and b.address <= 0x0C0260 < b.address + b.count:
            off = b.offset + 12 + (0x0C0260 - b.address) * 4
            assert struct.unpack_from("<I", decoded, off)[0] == 0x3F800000
            struct.pack_into("<I", decoded, off, 0x00000000)
            patched_gate_init = True
            break
    assert patched_gate_init

    # 1. Reorder SHARC graph schedule DM[0xC579F..0xC57A1] so deinterleave nodes [12] (0xC4AE3)
    #    and [13] (0xC4AE8: port 45 -> 36/37 TFL/TFR) execute BEFORE node [11] (0xC4AD9 first_b),
    #    and move the parallel 2-bit boot-mode flag=3 bit in DM[0x0C57E4] from slot 11 to slot 13
    #    (0x55D55555 -> 0x5D555555) so 0x129219 still boots first_b in bypass (0x124D64) until
    #    V850 uploads the vehicle's B01 dataset and sends Event 44 (0x20001).
    patched_sched = False
    patched_mode_mask = False
    for b in blocks:
        if b.tag == 4 and b.address <= 0x0C579F and 0x0C57A1 < b.address + b.count:
            off = b.offset + 12 + (0x0C579F - b.address) * 4
            assert struct.unpack_from("<3I", decoded, off) == (0x0C4AD9, 0x0C4AE3, 0x0C4AE8)
            struct.pack_into("<3I", decoded, off, 0x0C4AE3, 0x0C4AE8, 0x0C4AD9)
            patched_sched = True
        if b.tag == 4 and b.address <= 0x0C57E4 < b.address + b.count:
            off = b.offset + 12 + (0x0C57E4 - b.address) * 4
            assert struct.unpack_from("<I", decoded, off)[0] == 0x55D55555
            struct.pack_into("<I", decoded, off, 0x5D555555)
            patched_mode_mask = True
    assert patched_sched and patched_mode_mask

    # 2. Wire first_b inputs [3..4] to post-EQ TFL/TFR ports [36, 37] so the hook can copy
    #    36->40 and 37->41 and zero 36/37 before the 8x8 matrix (node [14]).
    patched_ports = False
    for b in blocks:
        if b.tag == 4 and b.address <= 0x0C5448 < b.address + b.count:
            off = b.offset + 12 + (0x0C5448 - b.address) * 4
            assert struct.unpack_from("<5I", decoded, off) == (24, 23, 22, 97, 97)
            struct.pack_into("<2I", decoded, off + 12, 36, 37)
            patched_ports = True
            break
    assert patched_ports

    # 3. Restrict first_b's Symphoria 5-ch FFT copy loop at 0x124E31 from LCNTR=5 to LCNTR=3
    #    so TFL/TFR never leak into Symphoria's surround/front outputs when 3D Effect != Off
    #    (stock ports [3..4] were silent port 97; I1 = I4 + 5 is already latched at 0x124E29).
    patched_lcntr = False
    for b in blocks:
        if b.tag == 3 and b.address <= 0x124E31 and 0x124E33 < b.address + b.count:
            off = b.offset + 12 + (0x124E31 - b.address) * 2
            assert struct.unpack_from("<3H", decoded, off) == (0x0C00, 0x0500, 0x002F)
            struct.pack_into("<3H", decoded, off, 0x0C00, 0x0300, 0x002F)
            patched_lcntr = True
            break
    assert patched_lcntr

    # 4. Place hook & pad strictly inside the verified free Block 0 SRAM gap SW 0x133402..0x1380FC
    #    (39,412 B free after live 48-bit blk[2] @ NW 0x091090..0x091156 = SW 0x1331B0..0x133402).
    hook_addr = 0x133410
    pad_addr = 0x133480
    patched_jump = False
    for b in blocks:
        if b.tag == 3 and b.address <= 0x124EA8 < b.address + b.count:
            off = b.offset + 12 + (0x124EA8 - b.address) * 2
            assert struct.unpack_from("<3H", decoded, off) == (0x9A08, 0x0105, 0xC222)
            raw_disp = hook_addr - 0x124EA8
            assert -0x800000 <= raw_disp <= 0x7FFFFF
            disp = raw_disp & 0xFFFFFF
            struct.pack_into("<3H", decoded, off, 0x073E, (disp >> 16) & 0xFF, disp & 0xFFFF)
            patched_jump = True
            break
    assert patched_jump

    def get_l16_words(b: sharc_ex.Block) -> list[int]:
        raw_p = decoded[b.offset + 12 : b.offset + 12 + b.payload_size]
        return list(struct.unpack_from(f"<{b.count}H", raw_p, 0))

    def make_l16_block(addr: int, words: list[int]) -> bytes:
        hdr = struct.pack("<III", 3, len(words), addr)
        pad = [0] if (len(words) % 2) else []
        payload = struct.pack(f"<{len(words) + len(pad)}H", *(words + pad))
        return hdr + payload

    def merge_range(start_idx: int, end_idx: int) -> bytes:
        base_addr = blocks[start_idx].address
        merged: list[int] = []
        for idx in range(start_idx, end_idx + 1):
            b = blocks[idx]
            assert b.address == base_addr + len(merged)
            if b.tag == 1:
                merged.extend([0] * b.count)
            elif b.tag == 3:
                merged.extend(get_l16_words(b))
            else:
                raise ValueError(f"Unexpected tag {b.tag} in merge")
        return make_l16_block(base_addr, merged)

    hook_words = build_sharc_hook(hook_addr, 0x124EAB)
    assert hook_addr + len(hook_words) <= pad_addr, "Hook overlaps pad block"

    out = bytearray(decoded[: sharc_ex.BOOT_KERNEL_SIZE])
    i = 0
    while i < len(blocks):
        if i == 462:
            out += merge_range(462, 480)
            i = 481
        elif i == 490:
            # Split ZERO_L32 0x0E0000 (count 45) so C4A54 target delays DM(0xE0012..0xE0013)
            # initialize to [1719, 1719] (ch6/ch7 TFL/TFR) right from DSP boot!
            b = blocks[i]
            assert b.tag == 1 and b.address == 0x0E0000 and b.count == 45, f"Unexpected blk[490]: {b}"
            out += struct.pack("<III", 1, 18, 0x0E0000)           # 0xE0000..0xE0011 = 0
            out += struct.pack("<IIIII", 4, 2, 0x0E0012, 1719, 1719)  # 0xE0012..0xE0013 = 1719
            out += struct.pack("<III", 1, 25, 0x0E0014)           # 0xE0014..0xE002C = 0
            i = 491
        elif i == 547:
            out += merge_range(547, 550)
            i = 551
        elif i == 552:
            # Lossless PM merge freeing +52 B to cover the 32 B blk[490] split + >=16 B pad slack.
            out += merge_range(552, 558)
            i = 559
        elif blocks[i].tag == 0:
            out += make_l16_block(hook_addr, hook_words)
            cur_len = len(out) + 12 + sharc_ex.FINAL_IVT_SIZE
            diff = SHARC_LEN - cur_len
            assert diff >= 0 and diff % 4 == 0, f"Unexpected size diff {diff}"
            assert diff >= 16, f"Need >=16 B slack for SHARC boot checksum compensation word (got {diff} B)"
            pad_words = (diff - 12) // 2
            assert pad_words >= 2 and pad_addr + pad_words <= 0x1380FC, "Pad block overlaps blk[3] ZERO_L32"
            # Place 32-bit two's-complement checksum compensation word at start of unexecuted pad block
            # (SW 0x133480..0x133481) so Alpine boot kernel DM(0x0BDFFF) stays == 0xE5BD746D.
            pad_payload_off = len(out) + 12
            out += make_l16_block(pad_addr, [0x0000, 0x0000] + [0x0001] * (pad_words - 2))
            out += decoded[blocks[i].offset :]
            cur_ck = _sharc_boot_checksum(bytes(out))
            # _sharc_boot_checksum returns (-sum) & 0xFFFFFFFF; adding comp to sum subtracts comp from ck.
            comp_u32 = (cur_ck - STOCK_SHARC_BOOT_CHECKSUM) & 0xFFFFFFFF
            struct.pack_into("<I", out, pad_payload_off, comp_u32)
            break
        else:
            b = blocks[i]
            out += decoded[b.offset : b.offset + 12 + b.payload_size]
            i += 1

    assert len(out) == SHARC_LEN, f"SHARC len {len(out):#x} != {SHARC_LEN:#x}"
    _verify_sharc_stream(orig_decoded, bytes(out), hook_addr, len(hook_words), pad_addr)
    buf[SHARC_APL_OFF : SHARC_APL_OFF + SHARC_LEN] = sharc_ex.bit_reverse_bytes(bytes(out))
    print(
        f"[+] Patched & verified SHARC SPI stream ({SHARC_LEN} B): "
        f"schedule [12,13,11] + LCNTR=3 + port_ids [36, 37] + hook ({len(hook_words)}w @ 0x{hook_addr:06X})"
    )


# ---------------- Self-contained BB'06 metainfo2.txt signer ----------------

def _icbrt(n: int) -> int:
    if n == 0:
        return 0
    x = 1 << ((n.bit_length() + 2) // 3)
    while True:
        x1 = (2 * x + n // (x * x)) // 3
        if x1 >= x:
            break
        x = x1
    while x * x * x > n:
        x -= 1
    while (x + 1) ** 3 <= n:
        x += 1
    return x


def _digest_info_sha1(data: bytes) -> bytes:
    return b"\x30\x21\x30\x09\x06\x05\x2b\x0e\x03\x02\x1a\x05\x00\x04\x14" + hashlib.sha1(data).digest()


def _bb06_sign_e3(data: bytes) -> bytes:
    """BB'06 Hensel cube-root signature: s^3 = 00 01 FF [garbage] 00 DigestInfo [opt trail]."""
    di = _digest_info_sha1(data)
    k = 128

    def _hensel(low_bytes: bytes) -> bytes | None:
        L = len(low_bytes)
        D = int.from_bytes(low_bytes, "big")
        if (D & 1) == 0:
            return None
        bits = L * 8
        x, mod = 1, 2
        while mod.bit_length() <= bits:
            next_mod = mod * 2
            if (x * x * x) % next_mod != D % next_mod:
                x += mod
            mod = next_mod
        s_low = x % (1 << bits)
        step = 1 << bits
        target_mid = int.from_bytes(b"\x00\x01\xff\x80" + b"\x00" * (k - 4), "big")
        k_est = (_icbrt(target_mid) - s_low) // step
        for delta in range(-8, 32):
            k_try = k_est + delta
            if k_try < 0:
                continue
            s_try = s_low + k_try * step
            cube = s_try ** 3
            if cube.bit_length() > k * 8:
                break
            cb = cube.to_bytes(k, "big")
            if cb[0] == 0x00 and cb[1] == 0x01 and cb[2] == 0xFF and cb[k - L :] == low_bytes:
                return s_try.to_bytes(k, "big")
        return None

    res = _hensel(b"\x00" + di)
    if res is not None:
        return res
    for trail in (b"\x01", b"\x03", b"\x05", b"\x07", b"\x09", b"\x0b"):
        res = _hensel(b"\x00" + di + trail)
        if res is not None:
            return res
    raise RuntimeError("BB'06 Hensel search failed to find valid cube root")


def _sign_and_verify_metainfo(base_body_crlf: bytes, pkg_dir: Path) -> bytes:
    """Compute pure-CRLF MetafileChecksum + BB'06 signature so BOTH MIBRoot_RCC checks pass.

    Unlike Meta_signer_v2.1.py (which appended bare LF bytes AFTER computing MetafileChecksum,
    causing MIBRoot_RCC error 6), we add CRLF salt BEFORE computing MetafileChecksum so the
    final bytes before [Signature] have an odd SHA-1 last byte AND exact MetafileChecksum match.
    """
    assert b"\r\n" in base_body_crlf and base_body_crlf.startswith(b"[common]\r\n")
    assert b"\n" not in base_body_crlf.replace(b"\r\n", b""), "base body contains bare LF"

    body_bytes: bytes | None = None
    declared_meta_cs = ""
    for salt in range(64):
        no_meta = base_body_crlf + (b"\r\n" * salt)
        meta_cs = hashlib.sha1(no_meta).hexdigest()
        candidate = (
            b"[common]\r\n"
            + f'MetafileChecksum = "{meta_cs}"\r\n'.encode("ascii")
            + no_meta[len(b"[common]\r\n") :]
        )
        if hashlib.sha1(candidate).digest()[-1] & 1:
            body_bytes = candidate
            declared_meta_cs = meta_cs
            break
    assert body_bytes is not None, "Failed to find odd-SHA1 CRLF salt"

    sig_raw = _bb06_sign_e3(body_bytes)
    sig_blocks = [sig_raw[i * 16 : (i + 1) * 16].hex() for i in range(8)]
    sig_section = b"[Signature]\r\n" + b"".join(
        f'signature{i} = "{blk}"\r\n'.encode("ascii") for i, blk in enumerate(sig_blocks, 1)
    )
    final_bytes = body_bytes + sig_section
    _verify_metainfo2(final_bytes, declared_meta_cs, pkg_dir)
    return final_bytes


def _verify_metainfo2(final_bytes: bytes, expected_meta_cs: str, pkg_dir: Path) -> None:
    """Verify final metainfo2.txt byte-for-byte against MIBRoot_RCC's actual checks."""
    # 1. Pure CRLF (zero bare LF bytes)
    assert b"\n" not in final_bytes.replace(b"\r\n", b""), "metainfo2.txt contains bare LF!"

    # 2. Exact MetafileChecksum (MIBRoot_RCC 0x5A5424..0x5A5864 hashes every byte before [Signature]
    #    except the MetafileChecksum line itself).
    sig_pos = final_bytes.index(b"[Signature]\r\n")
    pre_sig = final_bytes[:sig_pos]
    lines = pre_sig.splitlines(keepends=True)
    meta_lines = [l for l in lines if l.startswith(b"MetafileChecksum")]
    assert len(meta_lines) == 1
    no_meta = b"".join(l for l in lines if not l.startswith(b"MetafileChecksum"))
    actual_meta_cs = hashlib.sha1(no_meta).hexdigest()
    assert actual_meta_cs == expected_meta_cs, f"MetafileChecksum mismatch: {actual_meta_cs} != {expected_meta_cs}"
    assert f'MetafileChecksum = "{actual_meta_cs}"\r\n'.encode("ascii") == meta_lines[0]

    # 3. Verify BB'06 RSA e=3 signature against stock modulus
    sig_text = final_bytes[sig_pos:].decode("ascii")
    sig_hex = "".join(
        m.group(1)
        for line in sig_text.splitlines()
        if (m := re.match(r'^signature\d+\s*=\s*"([0-9a-fA-F]{32})"$', line.strip()))
    )
    assert len(sig_hex) == 256
    n = int(DEFAULT_RSA_MODULUS, 16)
    s = int(sig_hex, 16)
    cb = pow(s, 3, n).to_bytes(128, "big")
    assert cb[:3] == b"\x00\x01\xff", "BB'06 prefix mismatch"
    assert (b"\x00" + _digest_info_sha1(pre_sig)) in cb, "BB'06 DigestInfo missing from s^3 mod n"

    # 4. Verify per-device scriptPost checksum matches file on disk for both AMP devices,
    #    and ensure [common] FinalScript is omitted (it would run even when AMP is N/A).
    script_path = pkg_dir / "common/tools/0/default/finalScript.sh"
    script_sha1 = hashlib.sha1(script_path.read_bytes()).hexdigest()
    assert b"FinalScript" not in pre_sig, "FinalScript must not be present in metainfo2.txt"
    assert pre_sig.count(f'scriptPostChecksum = "{script_sha1}"'.encode("ascii")) == 2


def _device_section(
    dev: str,
    appl_group: str,
    main_slot: int,
    link_slots: list[int],
    desc: str,
    post_script_name: str,
    post_script_cs: str,
    apl_name: str,
    apl_bytes: bytes,
    pbl_name: str,
    pbl_bytes: bytes,
) -> str:
    """Format an AMP device block with per-device scriptPost and primary/linked app+bootloader entries."""
    cs0 = hashlib.sha1(apl_bytes[:0x80000]).hexdigest()
    cs1 = hashlib.sha1(apl_bytes[0x80000:]).hexdigest()
    pbl_cs = hashlib.sha1(pbl_bytes).hexdigest()
    lines = [
        f"[{dev}]",
        'VendorInfo = "Alpine Electronics"',
        f'DeviceDescription = "{desc}"',
        'DeviceRelease = "0420"',
        'scriptPost = "./common/tools/0/default/finalScript.sh"',
        f'scriptPostChecksum = "{post_script_cs}"',
        'scriptPostMaxTime = "20"',
        f'scriptPostName = "{post_script_name}"',
        f"[{dev}\\{appl_group}\\{main_slot}\\default\\application]",
        f'FileName = "{apl_name}"',
        f'FileSize = "{len(apl_bytes)}"',
        f'CheckSum = "{cs0}"',
        f'CheckSum1 = "{cs1}"',
        'Version = "420"',
        'AppName = "AMP Application"',
        'checkUpdate = "true"',
        "",
    ]
    for slot in link_slots:
        lines.extend([
            f"[{dev}\\{appl_group}\\{slot}\\default\\application]",
            f'Link = "[{dev}\\{appl_group}\\{main_slot}\\default\\application]"',
            'checkUpdate = "true"',
            "",
        ])
    lines.extend([
        f"[{dev}\\{appl_group}\\{main_slot}\\default\\bootloader]",
        f'FileName = "{pbl_name}"',
        f'FileSize = "{len(pbl_bytes)}"',
        f'CheckSum = "{pbl_cs}"',
        'Version = "420"',
        'AppName = "AMP Bootloader"',
        "",
    ])
    for slot in link_slots:
        lines.extend([
            f"[{dev}\\{appl_group}\\{slot}\\default\\bootloader]",
            f'Link = "[{dev}\\{appl_group}\\{main_slot}\\default\\bootloader]"',
            "",
        ])
    return "\r\n".join(lines) + "\r\n"


def build_metainfo(
    pkg_dir: Path,
    release: str,
    desc: str,
    post_script_name: str,
    b_apl_bytes: bytes,
    b_pbl_bytes: bytes,
    q_apl_bytes: bytes,
    q_pbl_bytes: bytes,
) -> bytes:
    final_script = pkg_dir / "common/tools/0/default/finalScript.sh"
    final_cs = hashlib.sha1(final_script.read_bytes()).hexdigest()
    body = (
        "[common]\r\n"
        f'release = "{release}"\r\n'
        'MUVersion = "1316"\r\n'
        'vendor = "HARMAN (HAD)"\r\n'
        'variant = "FM?-*-*-*-*"\r\n'
        'variant2 = "QC2-*-*-*-*"\r\n'
        'region = "USA"\r\n'
        'region2 = "Europe"\r\n'
        'region3 = "RoW"\r\n'
        'region4 = "Japan"\r\n'
        'region5 = "China"\r\n'
        'region6 = "Taiwan"\r\n'
        'ExclusiveUpdate = "AMP16bAPN,AMP16qAPN"\r\n'
        'MaxParallelDevices = "1"\r\n'
        'EnableUserDefinedSWDLMode = "true"\r\n'
        'skipCheckVariant = "true"\r\n'
        'skipCheckRegion = "true"\r\n'
        'skipSaveMuVersion = "true"\r\n'
        'skipSaveTrainName = "true"\r\n'
        "\r\n"
        + _device_section(
            "AMP16bAPN", "AMP16bAPPL", 11, [10],
            desc, post_script_name, final_cs,
            "PA00003_1420_Apl.bin", b_apl_bytes,
            "PA00003_1420_Pbl.bin", b_pbl_bytes,
        )
        + _device_section(
            "AMP16qAPN", "AMP16qAPPL", 6, [2, 3, 4, 5],
            desc, post_script_name, final_cs,
            "AD602_1420_Apl.bin", q_apl_bytes,
            "AD602_1420_Pbl.bin", q_pbl_bytes,
        )
    ).encode("ascii")
    return _sign_and_verify_metainfo(body, pkg_dir)


def _build_amp_variant(
    stock_apl: Path,
    expected_sha256: str,
    stock_pbl: Path,
    out_dir: Path,
) -> tuple[bytes, bytes, bytes]:
    """Patch one J525 Apl.bin variant, recalculate its CRC-16, and copy its Pbl.bin."""
    raw = stock_apl.read_bytes()
    assert hashlib.sha256(raw).hexdigest() == expected_sha256, f"{stock_apl.name} SHA-256 mismatch"
    pbl_bytes = stock_pbl.read_bytes()
    buf = bytearray(raw)

    patch_v850(buf)
    patch_sharc(buf)

    new_crc = crc16_ccitt_false(bytes(buf[:-4]))
    struct.pack_into(">H", buf, len(buf) - 4, new_crc)
    print(f"[+] {stock_apl.name}: V850 Apl CRC-16/CCITT-FALSE @ +0xBFFFC = 0x{new_crc:04X}")

    out_dir.mkdir(parents=True, exist_ok=True)
    out_apl = out_dir / stock_apl.name
    out_apl.write_bytes(bytes(buf))
    print(f"[+] Wrote {out_apl}")

    out_pbl = out_dir / stock_pbl.name
    out_pbl.write_bytes(pbl_bytes)
    print(f"[+] Wrote {out_pbl} ({len(pbl_bytes)} B)")
    return raw, bytes(buf), pbl_bytes


def main() -> int:
    b_stock_apl, b_apl, b_pbl = _build_amp_variant(
        STOCK_APL,
        STOCK_APL_SHA256,
        STOCK_PBL,
        OUT_DIR / "AMP16bAPN/AMP16bAPPL/11/default",
    )
    q_stock_apl, q_apl, q_pbl = _build_amp_variant(
        STOCK_Q_APL,
        STOCK_Q_APL_SHA256,
        STOCK_Q_PBL,
        OUT_DIR / "AMP16qAPN/AMP16qAPPL/6/default",
    )

    upgrade_meta = build_metainfo(
        OUT_DIR,
        "BO_512_AMP_UPGRADE",
        "Premium Audio Amplifier (5.1.2)",
        "amp_512_post",
        b_apl, b_pbl, q_apl, q_pbl,
    )
    out_meta = OUT_DIR / "metainfo2.txt"
    out_meta.write_bytes(upgrade_meta)
    print(f"[+] Wrote & verified {out_meta} ({len(upgrade_meta)} B)")

    rollback_meta = build_metainfo(
        ROLLBACK_DIR,
        "BO_512_AMP_ROLLBACK",
        "Premium Audio Amplifier (Stock 0420)",
        "amp_512_rollback_post",
        b_stock_apl, b_pbl, q_stock_apl, q_pbl,
    )
    rb_meta = ROLLBACK_DIR / "metainfo2.txt"
    rb_meta.write_bytes(rollback_meta)
    print(f"[+] Wrote & verified {rb_meta} ({len(rollback_meta)} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
