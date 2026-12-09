#!/usr/bin/env python3
"""Build the ultimate discrete 5.1.2 J525 (8W0035465 / AMP16bAPN) firmware & SWUP.

Reads the verified stock PA00003_1420_Apl.bin from amp_rollback_SWUP/, applies:
  1. V850 SinkNr 0x32 MOST channel labels: 0x13/0x14 (BCL/BCR) -> 0x0D/0x0F (TFL/TFR)
  2. V850 outer_api18_writer hook (0x000AA7DA -> cave 0x000EE840):
     - Bank 2 (SinkNr 0x32, 5.1.2): force pair_b[8:10] = 0.0 dB (1.0f) so discrete Height
       plays regardless of MMI 3D Effect setting.
     - Bank 1 & 2 (5.1 & 5.1.2) when MMI 3D Effect = Off (pair_b[8] == -99): mute
       pair_b[0..7] (-100 dB) so 3D Effect = Off is true 3D-off without Symphoria bleed.
  3. V850 matrix writer hook (loc_A9138 @ 0x000A9138 -> cave 0x000EE8A0):
     - Bank 1 & 2 (5.1 & 5.1.2): mute -3 dB Front L/R bleed into rear/effect buses
       (busLs, busRs, bus6, bus7; r26 >= 4, r13 <= 1 -> -100 dB). Stereo Bank 0 untouched.
  4. SHARC SPI stream (Apl +0x01014, exact length 0x27764):
     - first_b port_ids [3..4]: [97, 97] -> [36, 37] (TopFrontL/R)
     - Hook 0x124EA8 -> 0x1331B0: when DM(0xC0260) >= 0.5f (Bank 2), copy port 36 -> port 40
       (Height L) and port 37 -> port 41 (Height R), and zero ports 36/37 to prevent C-pillar bleed.
  5. Recalculate V850 CRC-16/CCITT-FALSE at +0xBFFFC.
  6. Emit amp_upgrade_SWUP/AMP16bAPN/AMP16bAPPL/11/default/PA00003_1420_Apl.bin
     and BB'06-signed amp_upgrade_SWUP/metainfo2.txt (Version = 421).
"""

from __future__ import annotations

import hashlib
import importlib.util
import struct
import sys
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import extract_amp_sharc_app as sharc_ex  # noqa: E402

STOCK_APL = ROOT / "amp_rollback_SWUP/AMP16bAPN/AMP16bAPPL/11/default/PA00003_1420_Apl.bin"
STOCK_APL_SHA256 = "bd617442f93190860d161f4de9f97700f944237bf1f609271c67a4ca6d40ec29"
OUT_DIR = ROOT / "amp_upgrade_SWUP"
SIGNER_PATH = Path("/home/luka/.local/state/herdr-core/default/files/t1jn/Meta_signer_v2.1.py")

APL_BASE = 0x040000
SHARC_APL_OFF = 0x001014
SHARC_LEN = sharc_ex.SHARC_LENGTH  # 0x27764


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
    assert buf[cave1_off : cave1_off + 96] == b"\xff" * 96, "Cave 0x0AE840 not empty"
    buf[hook_off : hook_off + 4] = v850_jr32(hook_pc, cave1_pc)

    # Cave 1 (0x000EE840):
    #   andi 1, r12, r1       ; 0x0ecc 0x0001 -> only pair_b (odd r12)
    #   bz normal
    #   ld.bu -0x3D90[gp], r1 ; 84 0f 71 c2 -> matrix bank (0=2.0, 1=5.1, 2=5.1.2)
    #   cmp 1, r1             ; 0x0a61 -> Bank >= 1?
    #   blt normal            ; cond=0x6
    #   cmp 15, r12           ; 0x626f -> r12 > 15 means pair_b[8..9] (17, 19)
    #   ble check_true_3d_off ; cond=0x7
    #   cmp 2, r1             ; 0x0a62 -> Bank 2 only for discrete Height 0 dB
    #   bnz normal            ; cond=0xA
    #   mov r0, r11           ; 0x5800 -> force 0.0 dB
    #   jr 0x000AA822
    # check_true_3d_off:
    #   ld.b 17[r6], r15      ; 0x7f06 0x0011 -> active row pair_b[8]
    #   movea -99, r0, r1     ; 0x0e20 0xff9d -> Row 1 (MMI 3D Effect = Off)
    #   cmp r1, r15           ; 0x79e1
    #   bnz normal            ; cond=0xA
    #   movea -1000, r0, r11  ; 0x5e20 0xfc18 -> mute pair_b[0..7] (-100 dB)
    #   jr 0x000AA822
    # normal:
    #   cmp r0, r27           ; 0xd9e0
    #   bgt +6                ; cond=0xF
    #   jr 0x000AA822
    #   jr 0x000AA7DE
    c1 = bytearray()
    pc1 = lambda: cave1_pc + len(c1)
    c1 += struct.pack("<HH", 0x0ECC, 0x0001)
    bz1 = len(c1); c1 += b"\x00\x00"
    c1 += bytes.fromhex("84 0f 71 c2")
    c1 += struct.pack("<H", 0x0A61)  # cmp 1, r1
    blt1 = len(c1); c1 += b"\x00\x00"
    c1 += struct.pack("<H", 0x626F)  # cmp 15, r12
    ble_3d = len(c1); c1 += b"\x00\x00"
    c1 += struct.pack("<H", 0x0A62)  # cmp 2, r1
    bnz1 = len(c1); c1 += b"\x00\x00"
    c1 += struct.pack("<H", 0x5800)  # mov r0, r11
    c1 += v850_jr32(pc1(), 0x000AA822)

    chk3d_pc = pc1()
    c1[ble_3d : ble_3d + 2] = v850_bcond(0x7, cave1_pc + ble_3d, chk3d_pc)
    c1 += struct.pack("<HH", 0x7F06, 0x0011)  # ld.b 17[r6], r15
    c1 += struct.pack("<HH", 0x0E20, 0xFF9D)  # movea -99, r0, r1
    c1 += struct.pack("<H", 0x79E1)           # cmp r1, r15
    bnz2 = len(c1); c1 += b"\x00\x00"
    c1 += struct.pack("<HH", 0x5E20, 0xFC18)  # movea -1000, r0, r11
    c1 += v850_jr32(pc1(), 0x000AA822)

    norm1_pc = pc1()
    for pos, cond in ((bz1, 0x2), (blt1, 0x6), (bnz1, 0xA), (bnz2, 0xA)):
        c1[pos : pos + 2] = v850_bcond(cond, cave1_pc + pos, norm1_pc)

    c1 += bytes.fromhex("e0 d9")  # cmp r0, r27
    bgt1 = len(c1); c1 += b"\x00\x00"
    c1 += v850_jr32(pc1(), 0x000AA822)
    after1_pc = pc1()
    c1[bgt1 : bgt1 + 2] = v850_bcond(0xF, cave1_pc + bgt1, after1_pc)
    c1 += v850_jr32(pc1(), 0x000AA7DE)
    buf[cave1_off : cave1_off + len(c1)] = c1

    # 3. Matrix writer hook at loc_A9138 (Flash 0x000A9138 / Apl 0x069138) -> cave 0x000EE8A0 (Apl 0x0AE8A0)
    mhook_off = 0x069138
    mhook_pc = APL_BASE + mhook_off
    assert buf[mhook_off : mhook_off + 4] == bytes.fromhex("20 0e 22 fc"), "Unexpected bytes at 0x069138"

    cave2_off = 0x0AE8A0
    cave2_pc = APL_BASE + cave2_off
    assert buf[cave2_off : cave2_off + 48] == b"\xff" * 48, "Cave 0x0AE8A0 not empty"
    buf[mhook_off : mhook_off + 4] = v850_jr32(mhook_pc, cave2_pc)

    # Cave 2 (0x000EE8A0):
    #   cmp 4, r26            ; 0xd264 -> out >= 4 (busLs/busRs/bus6/bus7)
    #   blt mnorm             ; cond=0x6
    #   cmp 1, r13            ; 0x6a61 -> in <= 1 (Front L / Front R)
    #   bgt mnorm             ; cond=0xF
    #   ld.bu -0x3D90[gp], r1 ; 84 0f 71 c2 -> Bank 1 (5.1) or Bank 2 (5.1.2)
    #   cmp 1, r1             ; 0x0a61
    #   blt mnorm             ; cond=0x6
    #   movea -1000, r0, r12  ; 0x6620 0xfc18 -> mute -3 dB L/R bleed
    # mnorm:
    #   movea -990, r0, r1    ; 20 0e 22 fc (restored from 0x000A9138)
    #   jr 0x000A913C
    c2 = bytearray()
    pc2 = lambda: cave2_pc + len(c2)
    c2 += struct.pack("<H", 0xD264)  # cmp 4, r26
    m_blt1 = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<H", 0x6A61)  # cmp 1, r13
    m_bgt1 = len(c2); c2 += b"\x00\x00"
    c2 += bytes.fromhex("84 0f 71 c2")
    c2 += struct.pack("<H", 0x0A61)  # cmp 1, r1
    m_blt2 = len(c2); c2 += b"\x00\x00"
    c2 += struct.pack("<HH", 0x6620, 0xFC18)  # movea -1000, r0, r12

    mnorm_pc = pc2()
    for pos, cond in ((m_blt1, 0x6), (m_bgt1, 0xF), (m_blt2, 0x6)):
        c2[pos : pos + 2] = v850_bcond(cond, cave2_pc + pos, mnorm_pc)

    c2 += bytes.fromhex("20 0e 22 fc")
    c2 += v850_jr32(pc2(), 0x000A913C)
    buf[cave2_off : cave2_off + len(c2)] = c2

    print(
        f"[+] Patched V850: Sink 0x32 -> 0x0D/0x0F, "
        f"pair_b cave ({len(c1)} B @ 0x{cave1_pc:06X}), "
        f"matrix cave ({len(c2)} B @ 0x{cave2_pc:06X})"
    )


def build_sharc_hook(hook_addr: int, ret_addr: int) -> list[int]:
    """Assemble SHARC VISA 16-bit words for discrete 5.1.2 copy/zero hook."""
    words: list[int] = []

    def emit(*w: int) -> None:
        words.extend(w)

    def rel32(target: int, from_addr: int) -> tuple[int, int]:
        off = (target - from_addr) & 0xFFFFFFFF
        return (off >> 16) & 0xFFFF, off & 0xFFFF

    emit(0x1001, 0x000C, 0x0260)  # R1 = DM(0xC0260)
    emit(0x0F02, 0x3F00, 0x0000)  # R2 = 0x3F000000 (0.5f)
    emit(0xC312)                  # COMP(R1, R2)
    jlt_idx = len(words)
    emit(0x0702, 0x0000, 0x0000)  # IF LT JUMP done

    # Copy port 36 (I1-10) -> port 40 (I1-2) and zero port 36
    emit(0x0F82, 0x0000)          # R2 = 0x0
    emit(0x1601, 0xFFFF, 0xFFF6)  # I1 = MODIFY(I1, -10) -> port 36
    emit(0x437E, 0x083F)          # I0 = DM(M5, I1)
    emit(0x1601, 0x0000, 0x0008)  # I1 = MODIFY(I1, +8)  -> port 40
    emit(0x437E, 0x093F)          # I2 = DM(M5, I1)
    emit(0x0D0D, 0x0000, 0x0005)  # LCNTR = R13, DO +5 UNTIL LCE
    emit(0x9151)                  # R1 = DM(I0, M5)
    emit(0x91B2)                  # DM(I0, M6) = R2
    emit(0x95B1)                  # DM(I2, M6) = R1

    # Copy port 37 (I1-7) -> port 41 (I1+1) and zero port 37
    emit(0x1601, 0xFFFF, 0xFFF9)  # I1 = MODIFY(I1, -7)  -> port 37
    emit(0x437E, 0x083F)          # I0 = DM(M5, I1)
    emit(0x1601, 0x0000, 0x0008)  # I1 = MODIFY(I1, +8)  -> port 41
    emit(0x437E, 0x093F)          # I2 = DM(M5, I1)
    emit(0x0D0D, 0x0000, 0x0005)  # LCNTR = R13, DO +5 UNTIL LCE
    emit(0x9151)                  # R1 = DM(I0, M5)
    emit(0x91B2)                  # DM(I0, M6) = R2
    emit(0x95B1)                  # DM(I2, M6) = R1

    done_addr = hook_addr + len(words)
    hi, lo = rel32(done_addr, hook_addr + jlt_idx)
    words[jlt_idx + 1] = hi
    words[jlt_idx + 2] = lo

    emit(0x9A08, 0x0105)          # R2 = DM(+5, I5)
    emit(0xC222)                  # R2 = PASS R2
    jmp_addr = hook_addr + len(words)
    hi, lo = rel32(ret_addr, jmp_addr)
    emit(0x073E, hi, lo)          # JUMP 0x124EAB
    return words


def patch_sharc(buf: bytearray) -> None:
    raw_sharc = bytes(buf[SHARC_APL_OFF : SHARC_APL_OFF + SHARC_LEN])
    decoded = bytearray(sharc_ex.bit_reverse_bytes(raw_sharc))
    blocks = sharc_ex.parse_blocks(bytes(decoded))

    patched_ports = False
    for b in blocks:
        if b.tag == 4 and b.address <= 0x0C5448 < b.address + b.count:
            off = b.offset + 12 + (0x0C5448 - b.address) * 4
            assert struct.unpack_from("<5I", decoded, off) == (24, 23, 22, 97, 97)
            struct.pack_into("<2I", decoded, off + 12, 36, 37)
            patched_ports = True
            break
    assert patched_ports

    hook_addr = 0x1331B0
    patched_jump = False
    for b in blocks:
        if b.tag == 3 and b.address <= 0x124EA8 < b.address + b.count:
            off = b.offset + 12 + (0x124EA8 - b.address) * 2
            assert struct.unpack_from("<3H", decoded, off) == (0x9A08, 0x0105, 0xC222)
            disp = (hook_addr - 0x124EA8) & 0xFFFFFFFF
            struct.pack_into("<3H", decoded, off, 0x073E, (disp >> 16) & 0xFFFF, disp & 0xFFFF)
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

    last_l16_idx = next(i for i, b in enumerate(blocks) if b.tag == 3 and b.address == 0x1316B1)
    assert blocks[last_l16_idx].address + blocks[last_l16_idx].count == 0x1331AF

    out = bytearray(decoded[: sharc_ex.BOOT_KERNEL_SIZE])
    i = 0
    while i < len(blocks):
        if i == 462:
            out += merge_range(462, 473)
            i = 474
        elif i == 547:
            out += merge_range(547, 550)
            i = 551
        elif i == last_l16_idx:
            base_words = get_l16_words(blocks[i])
            base_words.append(0x0001)
            base_words.extend(build_sharc_hook(hook_addr, 0x124EAB))
            out += make_l16_block(blocks[i].address, base_words)
            i += 1
        elif blocks[i].tag == 0:
            cur_len = len(out) + 12 + sharc_ex.FINAL_IVT_SIZE
            diff = SHARC_LEN - cur_len
            assert diff >= 0 and diff % 4 == 0, f"Unexpected size diff {diff}"
            if diff > 0:
                assert diff >= 12
                out += make_l16_block(0x133200, [0x0001] * ((diff - 12) // 2))
            out += decoded[blocks[i].offset :]
            break
        else:
            b = blocks[i]
            out += decoded[b.offset : b.offset + 12 + b.payload_size]
            i += 1

    assert len(out) == SHARC_LEN, f"SHARC len {len(out):#x} != {SHARC_LEN:#x}"
    sharc_ex.parse_blocks(bytes(out))
    buf[SHARC_APL_OFF : SHARC_APL_OFF + SHARC_LEN] = sharc_ex.bit_reverse_bytes(bytes(out))
    print(f"[+] Patched SHARC SPI stream ({SHARC_LEN} B): port_ids [36, 37] + hook @ 0x{hook_addr:06X}")


def sign_metainfo(apl_bytes: bytes) -> bytes:
    for m in ("tkinter", "tkinter.filedialog", "tkinter.messagebox", "tkinter.scrolledtext"):
        sys.modules[m] = types.ModuleType(m)
    sys.modules["tkinter"].Tk = object
    spec = importlib.util.spec_from_file_location("ms", str(SIGNER_PATH))
    ms = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ms)

    cs0 = hashlib.sha1(apl_bytes[:0x80000]).hexdigest()
    cs1 = hashlib.sha1(apl_bytes[0x80000:]).hexdigest()
    final_script = OUT_DIR / "common/tools/0/default/finalScript.sh"
    final_cs = hashlib.sha1(final_script.read_bytes()).hexdigest()
    text = (
        "[common]\r\n"
        'release = "MHI2Q_US_AUG22_P5087"\r\n'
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
        'ExclusiveUpdate = "AMP16bAPN"\r\n'
        'FinalScript = "./common/tools/0/default/finalScript.sh"\r\n'
        f'FinalScriptChecksum = "{final_cs}"\r\n'
        'FinalScriptMaxTime = "20"\r\n'
        'FinalScriptName = "Final Script"\r\n'
        'skipCheckVariant = "true"\r\n'
        'skipCheckRegion = "true"\r\n'
        'skipSaveMuVersion = "true"\r\n'
        'skipSaveTrainName = "true"\r\n'
        "\r\n"
        "[AMP16bAPN]\r\n"
        'VendorInfo = "Alpine Electronics"\r\n'
        'DeviceDescription = "Premium Audio Amplifier (5.1.2)"\r\n'
        'DeviceRelease = "0421"\r\n'
        "[AMP16bAPN\\AMP16bAPPL\\11\\default\\application]\r\n"
        'FileName = "PA00003_1420_Apl.bin"\r\n'
        f'FileSize = "{len(apl_bytes)}"\r\n'
        f'CheckSum = "{cs0}"\r\n'
        f'CheckSum1 = "{cs1}"\r\n'
        'Version = "421"\r\n'
        'AppName = "AMP Application"\r\n'
        "\r\n"
        "[AMP16bAPN\\AMP16bAPPL\\10\\default\\application]\r\n"
        'Link = "[AMP16bAPN\\AMP16bAPPL\\11\\default\\application]"\r\n'
        "\r\n"
        "[Signature]\r\n"
        'signature1 = "00000000000000000000000000000000"\r\n'
    )
    signed = ms.update_metainfo_in_place(text, ms.DEFAULT_RSA_MODULUS, log_fn=print)
    assert signed is not None
    return signed


def main() -> int:
    raw = STOCK_APL.read_bytes()
    assert hashlib.sha256(raw).hexdigest() == STOCK_APL_SHA256, "Stock Apl.bin SHA-256 mismatch"
    buf = bytearray(raw)

    patch_v850(buf)
    patch_sharc(buf)

    new_crc = crc16_ccitt_false(bytes(buf[:-4]))
    struct.pack_into(">H", buf, len(buf) - 4, new_crc)
    print(f"[+] Recalculated V850 Apl CRC-16/CCITT-FALSE @ +0xBFFFC: 0x{new_crc:04X}")

    out_apl = OUT_DIR / "AMP16bAPN/AMP16bAPPL/11/default/PA00003_1420_Apl.bin"
    out_apl.parent.mkdir(parents=True, exist_ok=True)
    out_apl.write_bytes(bytes(buf))
    print(f"[+] Wrote {out_apl}")

    signed_meta = sign_metainfo(bytes(buf))
    out_meta = OUT_DIR / "metainfo2.txt"
    out_meta.write_bytes(signed_meta)
    print(f"[+] Wrote {out_meta} ({len(signed_meta)} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
