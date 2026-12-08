"""Test the installer on a fresh SI and a launcher with a stock backup."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'deploy/binpatch'))
import si_wireless_patcher as si
import wireless_install as wi

P1404 = 'MHI2Q_CN_AUG22_P1404'
VARIANT = 'si/libsi_adapter.cn.so'
DEFAULT = 'si/libsi_adapter.so'
STOCK = ROOT / 'deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087/stock/smartphone_integrator'


class AdapterSelectionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.stage = Path(tmp.name)
        self.si = self.stage / 'smartphone_integrator'
        self.stock = self.stage / 'smartphone_integrator.carplay-stock'

    def test_only_valid_cn_trains_select_the_cn_adapter(self):
        for train in (P1404, 'MHI2Q_CN_AUG22_K1004', 'MHI2Q_CN_AUG22_P1002', 'MHI2Q_CN_AUG22_P9999'):
            self.assertEqual(wi.select_si_adapter(train), VARIANT, train)
        for train in (P1404 + '0', P1404[:-1], P1404 + '_1', 'MHI2Q_CN_XXX_P1404'):
            self.assertIsNone(wi.select_si_adapter(train), train)
        for train in ('MHI2Q_US_AUG22_P1404', 'MHI2Q_US_AUG22_CN',
                      'MHI2Q_ER_AUG22_P5092', 'MHI2Q_JP_AUG22_P1017', ''):
            self.assertEqual(wi.select_si_adapter(train), DEFAULT, train)

    def test_cn_uses_original_on_reinstall_and_tracks_native_slot(self):
        # Use a real P5087 ELF as a layout fixture, without assuming a CN train
        # has the same offset. Move the dispatch method together with its call.
        raw = bytearray(STOCK.read_bytes())
        self.si.write_bytes(b'launcher')
        self.stock.write_bytes(raw)
        rc, result = si.check_si(str(self.si), cn=True)
        self.assertEqual((rc, result['dispatch_off'], result['job_slots']), (0, '0x18', 5))
        info, _ = si.resolve_si(raw)
        vt = si.v2f([info['rw']], 0x1c1220)
        struct.pack_into('<I', raw, 0x28de4, 0xe5933014)
        raw[vt+20:vt+28] = raw[vt+24:vt+28] + raw[vt+20:vt+24]
        self.stock.write_bytes(raw)
        rc, result = si.check_si(str(self.si), cn=True)
        self.assertEqual((rc, result['dispatch_off'], result['listener_vtable']), (0, '0x14', '0x1c1220'))

    def test_unsupported_cn_layout_never_writes_a_patch(self):
        raw = STOCK.read_bytes()
        info, _ = si.resolve_si(raw)
        vt = si.v2f([info['rw']], 0x1c1220)
        job = si.v2f([info['rw']], info['addrs']['job_vtable'])
        _, _, _, sections = si.parse_elf32(raw)
        ds = sections['.dynsym']
        size_field = next(p+8 for p in range(ds[4], ds[4]+ds[5], ds[9])
                          if struct.unpack_from('<I', raw, p+4)[0] == info['addrs']['job_vtable']-8)
        out = self.stage / 'patched'
        for desc, pos, value in [('wrong slot', 0x28de4, 0xe5933010),
                                 ('wrong call', 0x28de8, 0xe12fff34),
                                 ('bad offset-to-top', vt-8, 0),
                                 ('invalid primary table', job-8, 4),
                                 ('truncated symbol', size_field, 24),
                                 ('oversize symbol', size_field, 36),
                                 ('invalid job method', job+16, 0),
                                 ('duplicate listener', vt+112, raw[vt-8:vt+28])]:
            with self.subTest(desc=desc):
                data = bytearray(raw)
                if isinstance(value, int):
                    value = struct.pack('<I', value)
                data[pos:pos+len(value)] = value
                self.si.write_bytes(data)
                self.assertEqual(si.check_si(str(self.si), cn=True)[0], 4)
                self.assertEqual(si.apply_si_stage2(self.si, out, cn=True)[0], 4)
                self.assertFalse(out.exists())
                self.assertEqual(si.check_si(str(self.si))[0], 0)

    def test_truncated_elf_skips_wireless(self):
        raw = STOCK.read_bytes()
        for truncated in (raw[:128], raw[:-512]):
            self.si.write_bytes(truncated)
            self.assertEqual(si.check_si(str(self.si), cn=True)[0], 4)

    def test_launcher_without_stock_backup_skips_wireless(self):
        self.si.write_bytes(b'launcher')
        self.assertEqual(si.check_si(str(self.si), cn=True)[0], 4)

    def test_unselected_variant_cannot_block_the_default(self):
        (self.stage / 'si').mkdir()
        files = {}
        for name in (DEFAULT, VARIANT, 'si_startup'):
            path = self.stage / name
            path.write_bytes(name.encode())
            files[name] = hashlib.sha256(path.read_bytes()).hexdigest()
        manifest = self.stage / 'manifest.json'
        manifest.write_text(json.dumps({'files': files}))
        base = str(self.stage)
        wi.verify_stage(base, VARIANT)
        (self.stage / VARIANT).write_bytes(b'corrupt')
        wi.verify_stage(base, DEFAULT)
        with self.assertRaises(ValueError):
            wi.verify_stage(base, VARIANT)
        with self.assertRaises(ValueError):
            wi.verify_stage(base)
        (self.stage / VARIANT).unlink()
        wi.verify_stage(base, DEFAULT)
        del files[VARIANT]
        manifest.write_text(json.dumps({'files': files}))
        with self.assertRaises(ValueError):
            wi.verify_stage(base, VARIANT)
        (self.stage / 'si_startup').write_bytes(b'corrupt')
        with self.assertRaises(ValueError):
            wi.verify_stage(base, DEFAULT)


if __name__ == '__main__':
    unittest.main()
