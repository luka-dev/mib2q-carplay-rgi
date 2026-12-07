"""Installer-side detection of the stock AirPlay 210.81 receiver layout.

The table check and the profile format always run. The detection cases need
unpacked firmware, which is never committed; they skip without it. Point
CARPLAY_FIRMWARE_HU at the folder holding the unpacked head-unit images.
"""
import importlib.util
import os
import re
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SPEC = importlib.util.spec_from_file_location('wireless_install', ROOT / 'deploy/binpatch/wireless_install.py')
wi = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(wi)

HU = Path(os.environ.get('CARPLAY_FIRMWARE_HU', ROOT / '../../Firmwares/HU'))
LIB = 'extracted/app/eso/lib/libairplay.so'
US = HU / 'MHI2Q_US_AUG22_P5087_MU1316' / LIB
K1004 = HU / 'MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG' / LIB
P1404 = HU / 'MU1404-MHI2Q_CN_AUG22_P1404-AW7-MON01.10.2000060446' / LIB
FIXTURE = ROOT / 'tests/fixtures/airplay210_cn_k1004.profile'


def header_table():
    text = (ROOT / 'hook/wireless/stock210_fingerprint.h').read_text()
    rows = []
    for match in re.finditer(r'\{\s*(0x[0-9a-f]+),\s*\{([^}]*)\}\s*\}', text):
        rows.append((int(match.group(1), 16), bytes(int(x, 16) for x in match.group(2).split(',')).hex()))
    return rows


class TableTest(unittest.TestCase):
    def test_python_table_matches_the_hook_fingerprints(self):
        self.assertEqual([(ref, prologue) for ref, _, prologue in wi.AIRPLAY_210_FUNCS], header_table())
        self.assertEqual(wi.AIRPLAY_210_FUNCS[0][1], 'HTTPServerCreate')
        self.assertIsNone(wi.AIRPLAY_210_FUNCS[1][1])

    def test_profile_text_matches_the_hook_fixture(self):
        addresses, callsite, digest = [], None, None
        for line in FIXTURE.read_text().splitlines():
            if line.startswith('fp='):
                addresses.append(int(line[3:], 16))
            elif line.startswith('callsite_srcvers='):
                callsite = int(line.split('=')[1], 16)
            elif line.startswith('sha256='):
                digest = line[7:]
        self.assertEqual(wi.format_profile(addresses, callsite, digest), FIXTURE.read_text())

    def test_non_elf_and_missing_files_skip(self):
        with tempfile.TemporaryDirectory() as tmp:
            junk = Path(tmp) / 'libairplay.so'
            junk.write_bytes(b'not an elf' * 100)
            profile = Path(tmp) / 'profile'
            code, info = wi.check_airplay(str(junk), str(profile))
            self.assertEqual((code, info['status']), (4, 'skipped'))
            self.assertFalse(profile.exists())
            self.assertEqual(wi.check_airplay(str(Path(tmp) / 'absent'))[0], 4)


@unittest.skipUnless(US.is_file(), 'no unpacked US P5087 firmware')
class ReferenceLayoutTest(unittest.TestCase):
    def setUp(self):
        self.data = US.read_bytes()
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def check(self, data):
        lib = Path(self.tmp.name) / 'libairplay.so'
        profile = Path(self.tmp.name) / 'profile'
        if profile.exists():
            profile.unlink()
        lib.write_bytes(data)
        code, info = wi.check_airplay(str(lib), str(profile))
        return code, info, profile

    def test_reference_layout_is_found_at_the_pinned_addresses(self):
        code, info, profile = self.check(self.data)
        self.assertEqual((code, info['layout']), (0, 'reference'))
        lines = profile.read_text().splitlines()
        self.assertEqual(lines[0], wi.AIRPLAY_PROFILE_MAGIC)
        self.assertEqual([int(x[3:], 16) for x in lines if x.startswith('fp=')],
                         [ref for ref, _, _ in wi.AIRPLAY_210_FUNCS])
        self.assertEqual(lines[-1], 'callsite_srcvers=0x211cc')

    def test_decoder_queue_patch_does_not_change_the_result(self):
        patched = bytearray(self.data)
        patched[0x8c694] = patched[0x8c6f4] = 2
        self.assertEqual(self.check(bytes(patched))[1]['layout'], 'reference')

    def test_every_changed_prologue_skips(self):
        for ref, name, _ in wi.AIRPLAY_210_FUNCS:
            changed = bytearray(self.data)
            changed[ref + 5] ^= 0x10
            code, info, profile = self.check(bytes(changed))
            self.assertEqual(code, 4, name or hex(ref))
            self.assertFalse(profile.exists())

    def test_changed_call_site_skips(self):
        for offset in (-8, 0, 4):
            changed = bytearray(self.data)
            changed[wi.AIRPLAY_210_REF_CALLSITE + offset] ^= 1
            self.assertEqual(self.check(bytes(changed))[0], 4)
        not_a_call = bytearray(self.data)
        not_a_call[wi.AIRPLAY_210_REF_CALLSITE - 1] = 0xea
        self.assertEqual(self.check(bytes(not_a_call))[0], 4)

    def test_duplicated_internal_signature_skips(self):
        # A second copy of an internal prologue inside the text segment makes it ambiguous.
        ref = wi.AIRPLAY_210_FUNCS[1][0]
        changed = bytearray(self.data)
        spare = 0x8c694 & ~0xf
        changed[spare:spare + 16] = self.data[ref:ref + 16]
        code, info, _ = self.check(bytes(changed))
        self.assertEqual(code, 4)
        self.assertIn('2 matches', info['reason'])


class ChinaLayoutTest(unittest.TestCase):
    EXPECTED = {
        'K1004': (K1004, 0x6bd4c, 0x30280, 0x210d4),
        'P1404': (P1404, 0x6bd34, 0x30268, 0x210bc),
    }

    def test_cn_receivers_are_detected(self):
        ran = 0
        for name, (path, create, request, callsite) in self.EXPECTED.items():
            if not path.is_file():
                continue
            ran += 1
            with tempfile.TemporaryDirectory() as tmp:
                profile = Path(tmp) / 'profile'
                code, info = wi.check_airplay(str(path), str(profile))
                self.assertEqual((code, info['layout']), (0, 'detected'), name)
                self.assertEqual((int(info['create'], 16), int(info['request'], 16),
                                  int(info['callsite_srcvers'], 16)), (create, request, callsite), name)
                if name == 'K1004':
                    self.assertEqual(profile.read_text(), FIXTURE.read_text())
        if not ran:
            self.skipTest('no unpacked CN firmware')

    def test_other_platforms_skip(self):
        ran = 0
        for rel in ('MH2p_US_AUG35_P2873/extracted/app/eso/lib/libairplay.so',
                    'MHI2_US_AUG22_K3347_MU1439/extracted/app70/eso/lib/libairplay.so'):
            path = HU / rel
            if path.is_file():
                ran += 1
                self.assertEqual(wi.check_airplay(str(path))[0], 4, rel)
        if not ran:
            self.skipTest('no other unpacked firmware')


if __name__ == '__main__':
    unittest.main()
