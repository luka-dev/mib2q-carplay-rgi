"""Test the installer on a fresh SI and a launcher with a stock backup."""
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('wireless_install', ROOT / 'deploy/binpatch/wireless_install.py')
wi = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(wi)
GEN_SPEC = importlib.util.spec_from_file_location('generate_si_profiles', ROOT / 'wireless/si/generate_si_profiles.py')
generator = importlib.util.module_from_spec(GEN_SPEC)
GEN_SPEC.loader.exec_module(generator)
P1404 = 'MHI2Q_CN_AUG22_P1404'
VARIANT = 'si/libsi_adapter.cn.so'
DEFAULT = 'si/libsi_adapter.so'


class ProfileGenerationTest(unittest.TestCase):
    def test_conflicting_identity_is_rejected_even_with_distinct_stock_hashes(self):
        alternate = dict(wi.SI_PROFILES[P1404], stock_sha256='0' * 64, dispatch_off=0x18)
        with self.assertRaisesRegex(ValueError, 'ambiguous'):
            generator.render({P1404: wi.SI_PROFILES[P1404], 'MHI2Q_CN_AUG22_P9999': alternate})

    def test_reject_unusable_layouts_before_install(self):
        for field, bad in [('stock_sha256', ''), ('controller_ptr', 0),
                           ('listener_vtable', 0x1bf421), ('dispatch_off', 0x11),
                           ('dispatch_off', 0x1000), ('job_slots', 7), ('wait_seconds', 0)]:
            with self.subTest(field=field, bad=bad), self.assertRaises(ValueError):
                generator.render({P1404: dict(wi.SI_PROFILES[P1404], **{field: bad})})


class AdapterSelectionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.stage = Path(tmp.name)
        self.si = self.stage / 'smartphone_integrator'
        self.stock = self.stage / 'smartphone_integrator.carplay-stock'
        self.si.write_bytes(b'fixture SI')
        # Exercise the actual hash and source selection without shipping firmware.
        digest = hashlib.sha256(self.si.read_bytes()).hexdigest()
        profiles = patch.dict(wi.SI_PROFILES[P1404], stock_sha256=digest)
        profiles.start()
        self.addCleanup(profiles.stop)

    def test_train_and_source_must_both_match(self):
        self.assertEqual(wi.select_si_adapter(P1404, str(self.si)), VARIANT)
        for train in ('MHI2Q_CN_AUG22_K1004', 'MHI2Q_CN_AUG22_P1002', P1404 + '0',
                      'MHI2Q_CN_AUG22_P9999', 'MHI2Q_US_AUG22_P1404',
                      'MHI2Q_ER_AUG22_P5092', 'MHI2Q_JP_AUG22_P1017', ''):
            self.assertEqual(wi.select_si_adapter(train, str(self.si)), DEFAULT, train)
        self.stock.write_bytes(b'not this SI')
        self.assertEqual(wi.select_si_adapter(P1404, str(self.si)), DEFAULT)
        self.stock.write_bytes(self.si.read_bytes())
        self.si.write_bytes(b'launcher')
        self.assertEqual(wi.select_si_adapter(P1404, str(self.si)), VARIANT)
        self.stock.unlink()
        self.assertEqual(wi.select_si_adapter(P1404, str(self.si)), DEFAULT)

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
