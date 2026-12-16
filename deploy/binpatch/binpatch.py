# binpatch.py - patch a stock firmware binary of THIS unit by signature, not by offset.
# Runs under M.I.B.'s MicroPython on the head unit and under CPython on a host.
#
#   micropython binpatch.py <name> <stock file> <out file>
#
# Each patch site is found by the stock bytes with their surrounding code (context before
# and after).  Every site must match exactly once, so a build whose code differs is left
# alone instead of being patched in the wrong place.  The code around a site is the same
# across trains even where the offsets move (MU1316 P5087, MU1329 P5092, MU1003 K1004).
# Exit 0: <out> written with every site patched.  3: <stock> already carries the patch,
# nothing written.  1: a site did not match exactly once, or I/O failed; nothing written.
# Copyright (c) 2026 LuKa (@LuKa_dev)
import sys
import struct
try:
    import binascii
except ImportError:
    import ubinascii as binascii


def h(s):
    return binascii.unhexlify(s.replace(' ', ''))


# name -> [(context before, stock bytes, patched bytes, context after)]
PATCHES = {
    # SI error re-arm (docs/connect-and-usb/USB_REPLUG_RECOVERY.md): the CarPlay device-error
    # path passes the real direction instead of 0, so a failed session re-arms on replug.
    # MOV R3, #0  ->  AND R3, R9, LR, LSR #6
    'smartphone_integrator': [
        (h('30 15 d6 e5 53 ce 86 e2 31 25 d6 e5 d8 00 84 e2'), h('00 30 a0 e3'),
         h('2e 33 09 e0'), h('08 c0 8c e2 04 e0 8d e5 08 b0 8d e5 00 c0 8d e5')),
    ],
    # mcd detector-thread CPU coalescing (mcd/README.md): the PATH_MEDIA_PROCMGR
    # directory-watch loop blocked on sigwaitinfo(signal 58), so every PATHSPACE pulse
    # fanned out to all 13 detector threads and each rescanned the tree at once. Replace
    # the blocking wait with a 200 ms poll delay - the pulse stays pending harmlessly and
    # scans cap at ~5 Hz/thread.  ADD R0,SP,#0x218 -> MOV R0,#200 ; BL sigwaitinfo -> BL delay.
    'mcd': [
        (h('22 1e 8d e2 21 2e 8d e2 00 30 a0 e3 2a ff ff eb'),
         h('86 0f 8d e2 00 10 a0 e3 73 eb ff eb'),
         h('c8 00 a0 e3 00 10 a0 e3 f7 eb ff eb'),
         h('c4 ff ff ea 7d eb ff eb 00 40 90 e5 10 02 9d e5')),
    ],
    # deva-ctrl-qc.so (docs/stock-patches/deva-ctrl-qc.so.md): 6-channel PCM geometry on
    # mpl5_dio_ent + DMA/CSD helpers + 48 kHz nav (ann3_dio_ann) + 24 kHz voice/calls
    # (ann4_dio_voice, tel2_dio_phone). Matches identically on P5087, P5092, and K1004.
    'deva': [
        (h('0c1091e5801087e5401095e5932123e0'),
         h('b421d3e1'),
         h('9de100ea'),
         h('b428c7e1bc22d3e11c3093e5b628c7e1')),
        (h('1c209de53010a0e30a30a0e3912525e0'),
         h('1c2095e5'),
         h('bee300eb'),
         h('a03086e5930203e0942086e50300a0e1')),
        (h('2f622f716e785f'),
         h('61702f414d53532f6d756c74696d656469612f617564696f2f716e785f617564696f2f7372632f68617264776172652f646576612f6374726c2f71632f646576615f7372665f6d697865725f726f757465'),
         h('0007102de9b421d3e11c1093e51c0195e5000050e30700000a10c090e500005ce30400000a0c20a0e194c090e500005ce30000000a0c10a0e1b428c7e1bc22d3e1b628c7e16c1087e50710bde8521effea'),
         h('722e630025735b25733a25645d3a2044')),
        (h('776172652f646576612f6374726c2f71'),
         h('632f646576615f7372665f706c6174666f726d2e63'),
         h('001c2095e5101096e5060051e3122ba0031eff2fe1'),
         h('0025735b25733a25645d3a2044455641')),
        (h('b30200000c0000008000000080bb000080bb0000'),
         h('0200000002000000001800000018000000f000'),
         h('0600000006000000004800000048000000d002'),
         h('000a00000018000000b3020000040000008000000080bb0000')),
        (h('b30200000400000000100000c05d0000c05d000001000000010000000003000000030000001e00000a00000010000000b302000004000000'),
         h('08000000803e0000803e000001000000010000000002000000020000001400000a00000010000000b30200000400000008000000803e0000803e0000010000000100000000020000000200000014'),
         h('8000000080bb000080bb000001000000010000000006000000060000003c00000a00000010000000b30200000400000000100000c05d0000c05d000001000000010000000003000000030000001e'),
         h('00000a00000010000000b30200000400000008000000803e0000')),
        (h('08000000803e0000803e000001000000010000000002000000020000001400000a00000010000000b3020000040000008000000080bb000080bb000001000000010000000006000000060000003c00000a00000010000000b302000004000000'),
         h('08000000803e0000803e0000010000000100000000020000000200000014'),
         h('00100000c05d0000c05d000001000000010000000003000000030000001e'),
         h('00000a00000010000000b30200000400000008000000803e0000')),
    ],
    # deva-ctrl-qc.so (5.1.2): 8-channel PCM geometry on mpl5_dio_ent (0x6000 frag, 0x3c000 buf),
    # dynamic [r5, #0x84] channel count in session_csd_setup_playback, and 8ch map {1,2,3,6,8,9,12,14}.
    'deva_512': [
        (h('0c1091e5801087e5401095e5932123e0'),
         h('b421d3e1'),
         h('9de100ea'),
         h('b428c7e1bc22d3e11c3093e5b628c7e1')),
        (h('1c209de53010a0e30a30a0e3912525e0'),
         h('1c2095e5'),
         h('bee300eb'),
         h('a03086e5930203e0942086e50300a0e1')),
        (h('002092e540008de5'),
         h('b414cde1'),
         h('44108de5'),
         h('010052e3030093e8')),
        (h('030093e838008de5'),
         h('bc13cde1'),
         h('3c108de5'),
         h('1400009aec389fe5')),
        (h('0000a0e3b8e8d5e1'),
         h('0630a0e3'),
         h('b438d5e1'),
         h('bac8d5e140708de2')),
        (h('0720a0e1540095e5'),
         h('0610a0e3'),
         h('b418d5e1'),
         h('0572feeb006050e2')),
        (h('020053e31c00009a'),
         h('0610a0e3'),
         h('b418d5e1'),
         h('38208de26071feeb')),
        (h('2f622f716e785f'),
         h('61702f414d53532f6d756c74696d656469612f617564696f2f716e785f617564696f2f7372632f68617264776172652f646576612f6374726c2f71632f646576615f7372665f6d697865725f726f757465'),
         h('0007102de9b421d3e11c1093e51c0195e5000050e30700000a10c090e500005ce30400000a0c20a0e194c090e500005ce30000000a0c10a0e1b428c7e1bc22d3e1b628c7e16c1087e50710bde8521effea'),
         h('722e630025735b25733a25645d3a2044')),
        (h('776172652f646576612f6374726c2f71'),
         h('632f646576615f7372665f706c6174666f726d2e63'),
         h('001c2095e5101096e5080051e3182ba0031eff2fe1'),
         h('0025735b25733a25645d3a2044455641')),
        (h('01020306080900000102030608090000'),
         h('01020306080900000102030608090000'),
         h('0102030608090c0e0102030608090c0e'),
         h('')),
        (h('b30200000c0000008000000080bb000080bb0000'),
         h('0200000002000000001800000018000000f000'),
         h('0800000008000000006000000060000000c003'),
         h('000a00000018000000b3020000040000008000000080bb0000')),
        (h('b30200000400000000100000c05d0000c05d000001000000010000000003000000030000001e00000a00000010000000b302000004000000'),
         h('08000000803e0000803e000001000000010000000002000000020000001400000a00000010000000b30200000400000008000000803e0000803e0000010000000100000000020000000200000014'),
         h('8000000080bb000080bb000001000000010000000006000000060000003c00000a00000010000000b30200000400000000100000c05d0000c05d000001000000010000000003000000030000001e'),
         h('00000a00000010000000b30200000400000008000000803e0000')),
        (h('08000000803e0000803e000001000000010000000002000000020000001400000a00000010000000b3020000040000008000000080bb000080bb000001000000010000000006000000060000003c00000a00000010000000b302000004000000'),
         h('08000000803e0000803e0000010000000100000000020000000200000014'),
         h('00100000c05d0000c05d000001000000010000000003000000030000001e'),
         h('00000a00000010000000b30200000400000008000000803e0000')),
    ],
    # Speaker_cal.acdb: expand dev 78 AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG from 6 to 8 slots (20, 23).
    'acdb_512': [
        (h('1c00000001000000'),
         h('06001800000000000200050008000b000e001100ffffffff'),
         h('08001800000000000200050008000b000e00110014001700'),
         h('')),
    ],
    # libdm_modMain.so:
    #   Site 0 (CGLRenderer::drawDisplayable, BlendMode==1): stock calls
    #   glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_DST_ALPHA),
    #   which computes outA = dstA^2 and zeroes HMI alpha over a transparent cursor
    #   layer (displayable 97 in dc[78] = {16, 97, 59}), breaking dark translucent
    #   HMI popups over hardware video 59.  Patch alpha factors to (GL_ONE,
    #   GL_ONE_MINUS_SRC_ALPHA) so outA = srcA + dstA * (1 - srcA) (exact SRC_OVER).
    #   MOV R2, #0 ; MOV R3, #772  ->  MOV R2, #1 ; MOVW R3, #771
    #
    #   Sites 1 & 2 (CDisplayable::CDisplayable(int const&) C1 & C2, handled by
    #   patch_displaymanager below): redirect config lookup for our RGI maneuver
    #   displayable 98 to stock KDK displayable 20 so DisplayManager blits row
    #   y=180 (x=0..99, 100x1 px) to LVDS2 (1000, 540).  Un-peeling the first
    #   iteration of the m_displayableConfigs RB-tree loop frees 3 instructions
    #   in place with zero PLT/cave dependencies:
    #   LDR R3,[R4,#4] ; CMP R2,R3 ; BGE +0x18  ->  CMP R2,#98 ; MOVEQ R2,#20 ; B +0x14
    'displaymanager': [
        (h('b4 30 9d e5 01 00 53 e3 a3 ff ff 1a 03 00 a0 e1 03 13 00 e3'),
         h('00 20 a0 e3 c1 3f a0 e3'),
         h('01 20 a0 e3 03 33 00 e3'),
         h('')),
    ],

}

DM_KDK_ANNOT_SITE = (
    h('06 30 99 e7 00 40 93 e5 00 00 54 e3 0e 00 00 0a ec 20 9d e5'),
    h('04 30 94 e5 03 00 52 e1 06 00 00 aa'),
    h('62 00 52 e3 14 20 a0 03 03 00 00 ea'),
    h('18 30 94 e5 00 00 53 e3 07 00 00 0a 03 40 a0 e1'
      '04 30 94 e5 03 00 52 e1 f8 ff ff ba 48 00 00 da'
      '1c 30 94 e5 00 00 53 e3 f7 ff ff 1a'),
)

# The two ARM call sites take the same arguments on all inspected libraries.
# Locate them by the instructions after each call, then resolve the BL operands
# through the library's own PLT. Linker displacements vary between CN builds.
RENDER_TAIL = h('00 00 50 e3 0c 00 85 e5 20 00 00 0a 07 10 a0 e1')
FEED_TAIL = h('00 00 50 e3 00 50 a0 13 20 00 00 0a 05 00 a0 e1')


def decoder_calls_match(data, calls):
    """Verify named callees in a QNX ARM ELF32 with the 12-byte ARM PLT."""
    if len(data) < 52 or data[:6] != b'\x7fELF\x01\x01' or data[16:20] != h('03 00 28 00'):
        return False
    table = struct.unpack_from('<I', data, 32)[0]
    size, count, strings_index = struct.unpack_from('<HHH', data, 46)
    if size != 40 or strings_index >= count or table + size * count > len(data):
        return False

    def section(index):
        return struct.unpack_from('<10I', data, table + size * index)

    strings = section(strings_index)
    if strings[4] + strings[5] > len(data):
        return False
    names = data[strings[4]:strings[4] + strings[5]]
    sections = {}
    for i in range(count):
        sec = section(i)
        end = names.find(b'\0', sec[0])
        if end < 0:
            return False
        name = names[sec[0]:end]
        if name in (b'.text', b'.plt', b'.rel.plt', b'.dynsym', b'.dynstr'):
            if name in sections or sec[4] + sec[5] > len(data):
                return False
            sections[name] = sec
    if len(sections) != 5:
        return False
    text, plt, rel, sym, strings = (sections[n] for n in
                                    (b'.text', b'.plt', b'.rel.plt', b'.dynsym', b'.dynstr'))
    if rel[9] != 8 or sym[9] != 16 or sym[5] % 16:
        return False
    if (rel[6] >= count or section(rel[6]) != sym or
            sym[6] >= count or section(sym[6]) != strings):
        return False

    def symbol_named(symbol, name):
        start = struct.unpack_from('<I', data, sym[4] + symbol)[0]
        pos = strings[4] + start
        return (start + len(name) + 1 <= strings[5] and
                data[pos:pos + len(name) + 1] == name + b'\0')

    # Both queue calls must belong to the exported video initializer, even
    # when the linker moves it or the compiler changes the distance between them.
    first_call = text[3] + calls[0][0] - text[4]
    last_call = text[3] + calls[-1][0] - text[4]
    for symbol in range(0, sym[5], 16):
        addr, length, info = struct.unpack_from('<IIB', data, sym[4] + symbol + 4)
        if ((info & 15) == 2 and addr <= first_call and last_call + 4 <= addr + length
                and symbol_named(symbol, b'_ZN3dio12OmxVideoImpl10initializeERPFvvE')):
            break
    else:
        return False
    for offset, name in calls:
        if offset < text[4] or offset + 4 > text[4] + text[5] or offset % 4:
            return False
        word = struct.unpack_from('<I', data, offset)[0]
        if word >> 24 != 0xeb:  # unconditional ARM BL
            return False
        imm = word & 0xffffff
        if imm & 0x800000:
            imm -= 0x1000000
        target = text[3] + offset - text[4] + 8 + 4 * imm
        entry = target - plt[3] - 20  # skip the resolver stub
        if entry < 0 or entry % 12 or target + 12 > plt[3] + plt[5]:
            return False
        reloc = entry // 12 * 8
        if reloc + 8 > rel[5]:
            return False
        info = struct.unpack_from('<I', data, rel[4] + reloc + 4)[0]
        symbol = (info >> 8) * 16
        if info & 0xff != 22 or symbol + 16 > sym[5]:  # R_ARM_JUMP_SLOT
            return False
        if not symbol_named(symbol, name):
            return False
    return True


def patch_decoder(data):
    render_tail = find_once(data, RENDER_TAIL)
    feed_tail = find_once(data, FEED_TAIL)
    present, feed = render_tail - 8, feed_tail - 12
    if present < 16 or feed <= present:
        return None, 1
    if (data[present - 16:present - 4] != h('03 30 84 e0 0c c0 84 e0 00 c0 8d e5') or
            data[present + 1:present + 4] != h('00 a0 e3') or
            data[feed - 8:feed] != h('c0 10 9f e5 07 00 a0 e1') or
            data[feed + 1:feed + 8] != h('30 a0 e3 01 10 84 e0')):
        return None, 1
    calls = ((present - 4, b'LogPrintF'),
             (present + 4, b'_ZN3dio13CScreenRender6createEj'),
             (render_tail + len(RENDER_TAIL), b'_ZN3dio16COMXVideoDecoder6createERNS_13CScreenRenderERPFvvE'),
             (feed - 16, b'atoi'),
             (feed + 8, b'_ZN3dio16COMXVideoDecoder4initEPKcij'))
    if not decoder_calls_match(data, calls):
        return None, 1
    if data[feed - 12:feed - 8] not in (h('01 20 80 e2'), h('00 20 a0 e1')):
        return None, 1
    depth = data[present]
    if depth != data[feed] or depth not in (2, 4, 16):
        return None, 1
    if depth == 2:
        return None, 3
    return [(present, b'\x02'), (feed, b'\x02')], 0


def find_all(data, needle):
    """Offsets of all occurrences of needle (capped at 3 since callers need <= 2)."""
    offs, pos = [], 0
    while len(offs) < 3:
        at = data.find(needle, pos)
        if at < 0:
            break
        offs.append(at)
        pos = at + 1
    return offs


def patch_displaymanager(data):
    """Patch libdm_modMain.so: BlendMode==1 SRC_OVER + CDisplayable(98)->config(20)."""
    edits, rc_blend = patch(data, PATCHES['displaymanager'], 'displaymanager')
    if rc_blend == 1:
        return None, 1
    blend_done = (rc_blend == 3)
    if blend_done:
        edits = []

    pre, old, new, post = DM_KDK_ANNOT_SITE
    old_offs = find_all(data, pre + old + post)
    new_offs = find_all(data, pre + new + post)
    if len(old_offs) + len(new_offs) != 2:
        return None, 1
    all_offs = sorted(old_offs + new_offs)
    if (all_offs[0] & 3) != 0 or (all_offs[1] & 3) != 0:
        return None, 1
    if all_offs[1] - all_offs[0] >= 0x1000:
        return None, 1

    if len(new_offs) == 2:
        if blend_done:
            return None, 3
        return None, 1  # half patched (annot without blend): refuse
    if len(old_offs) != 2:
        return None, 1  # half patched (only 1 of C1/C2): refuse

    # Both stock -> fresh (blend_done=False, 3 sites) or upgrade from
    # legacy 4-byte SRC_OVER patch (blend_done=True, 2 sites).
    for at in old_offs:
        edits.append((at + len(pre), new))
    return sorted(edits), 0


def find_once(data, needle):
    """Offset of the only occurrence of needle, or -1 for none or several."""
    first = data.find(needle)
    if first < 0 or data.find(needle, first + 1) >= 0:
        return -1
    return first


def patch(data, sites, target=None):
    """(sorted [(offset, bytes)], 0) | (None, 3) already patched | (None, 1) no unique match."""
    edits, done = [], 0
    matched_offs = []
    done_idxs = set()
    alt_idxs = set()
    deva_6ch_alts = None
    if target == 'deva_512':
        deva_6ch_alts = {
            8: PATCHES['deva'][3][2],
            10: PATCHES['deva'][4][2],
        }
    for idx, (pre, old, new, post) in enumerate(sites):
        if len(old) != len(new):
            return None, 1
        at = find_once(data, pre + old + post)
        if at >= 0:
            off = at + len(pre)
            edits.append((off, new))
            matched_offs.append(off)
            continue
        if deva_6ch_alts and idx in deva_6ch_alts:
            alt = deva_6ch_alts[idx]
            at_alt = find_once(data, pre + alt + post)
            if at_alt >= 0:
                off = at_alt + len(pre)
                edits.append((off, new))
                matched_offs.append(off)
                alt_idxs.add(idx)
                continue
        at2 = find_once(data, pre + new + post)
        if at2 >= 0:
            done += 1
            done_idxs.add(idx)
            matched_offs.append(at2 + len(pre))
        else:
            return None, 1
    if done == len(sites):
        return None, 3
    if done or alt_idxs:
        ok_deva_upgrade = (len(sites) == 7 and done == 5 and len(edits) == 2)
        ok_deva512_from_6ch = (
            target == 'deva_512'
            and alt_idxs == {8, 10}
            and (done_idxs == {0, 1, 7} or done_idxs == {0, 1, 7, 11, 12})
        )
        if not (ok_deva_upgrade or ok_deva512_from_6ch):
            return None, 1          # half patched: not ours to finish
    if target == 'deva_512':
        # Verify hardcoded ARM B/BL branch targets into the two .rodata string caves
        # (site 0 -> cave7+1 = +0x3867c, site 1 -> cave8+1 = +0x38f00) and 4-byte alignment.
        at0, at1, cave7, cave8 = matched_offs[0], matched_offs[1], matched_offs[7], matched_offs[8]
        if ((at0 & 3) != 0 or (at1 & 3) != 0
                or ((cave7 + 1) & 3) != 0 or ((cave8 + 1) & 3) != 0
                or (cave7 + 1) - at0 != 0x3867C
                or (cave8 + 1) - at1 != 0x38F00):
            return None, 1
    return sorted(edits), 0


def main(argv):
    if len(argv) != 4 or (argv[1] != 'airplay_decoder' and argv[1] not in PATCHES):
        print('usage: binpatch.py <airplay_decoder|%s> <stock file> <out file>' % '|'.join(PATCHES))
        return 1
    try:
        with open(argv[2], 'rb') as f:
            data = f.read()
    except OSError as e:
        print('binpatch: cannot read %s: %s' % (argv[2], e))
        return 1
    if argv[1] == 'airplay_decoder':
        edits, rc = patch_decoder(data)
    elif argv[1] == 'displaymanager':
        edits, rc = patch_displaymanager(data)
    else:
        edits, rc = patch(data, PATCHES[argv[1]], argv[1])
    if rc == 3:
        print('binpatch: %s already patched' % argv[2])
    elif rc:
        print('binpatch: %s does not match the %s patch sites - left unchanged' % (argv[2], argv[1]))
    else:
        try:
            # no second copy of the file: M.I.B.'s micropython heap is smaller than an 800 KB SI
            view, pos = memoryview(data), 0
            with open(argv[3], 'wb') as f:
                for at, new in edits:
                    f.write(view[pos:at]); f.write(new); pos = at + len(new)
                f.write(view[pos:])
        except OSError as e:
            print('binpatch: cannot write %s: %s' % (argv[3], e))
            return 1
        print('binpatch: %s patched (%d site(s))' % (argv[1], len(edits)))
    return rc


if __name__ == '__main__':
    sys.exit(main(sys.argv))
