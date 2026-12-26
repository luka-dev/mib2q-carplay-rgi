"""Unit tests for deploy/binpatch/stock_guard.py (incl. #241 legacy Wi-Fi driver)."""
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
STOCK_GUARD_PATH = ROOT / 'deploy' / 'binpatch' / 'stock_guard.py'
WIFI_RUNTIME = ROOT / 'deploy' / 'wifi' / 'runtime'


def load_stock_guard():
    spec = importlib.util.spec_from_file_location('stock_guard', STOCK_GUARD_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class StockGuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sg = load_stock_guard()
        cls.stock_wifi = (WIFI_RUNTIME / 'stock.so').read_bytes()
        cls.legacy_wifi = (WIFI_RUNTIME / 'driver.so').read_bytes()
        cls.manifest = json.loads((WIFI_RUNTIME / 'manifest.json').read_text())

    def _check(self, name, stock_bytes, live_bytes):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / name
            p.write_bytes(live_bytes)
            Path(str(p) + '.carplay-stock').write_bytes(stock_bytes)
            return self.sg.compatible(str(p))

    def test_legacy_wifi_constants_match_shipped_manifest(self):
        self.assertEqual(len(self.stock_wifi), self.sg.LEGACY_WIFI_STOCK_SIZE)
        self.assertEqual(len(self.legacy_wifi), self.sg.LEGACY_WIFI_DRIVER_SIZE)
        self.assertEqual(
            hashlib.sha256(self.stock_wifi).hexdigest(),
            self.sg.LEGACY_WIFI_STOCK_SHA256,
        )
        self.assertEqual(
            hashlib.sha256(self.legacy_wifi).hexdigest(),
            self.sg.LEGACY_WIFI_DRIVER_SHA256,
        )
        self.assertEqual(self.manifest['stock_sha256'], self.sg.LEGACY_WIFI_STOCK_SHA256)
        self.assertEqual(self.manifest['target_sha256'], self.sg.LEGACY_WIFI_DRIVER_SHA256)
        self.assertNotIn(b'MWLX', self.legacy_wifi)
        self.assertNotIn(b'MWLX', self.stock_wifi)

    def test_wifi_stock_mwlx_and_legacy_driver_upgrade(self):
        name = 'devnp-mrvl_wlan-sdiorm.so'
        # Untouched stock + matching backup
        self.assertTrue(self._check(name, self.stock_wifi, self.stock_wifi))
        # Current MWLX patched driver over stock backup
        self.assertTrue(self._check(name, self.stock_wifi, self.stock_wifi + b'MWLX'))
        # Issue #241: legacy pre-MWLX static driver.so over matching stock.so backup
        self.assertTrue(self._check(name, self.stock_wifi, self.legacy_wifi))

    def test_wifi_negative_cases_rejected(self):
        name = 'devnp-mrvl_wlan-sdiorm.so'
        # Newer firmware stock driver (no MWLX, not legacy driver.so) over stale backup
        self.assertFalse(self._check(name, self.stock_wifi, self.stock_wifi + b'NEWFW'))
        # Legacy driver.so over mismatched/different stock backup (e.g. CN or corrupted)
        wrong_stock = bytearray(self.stock_wifi)
        wrong_stock[-1] ^= 0xFF
        self.assertFalse(self._check(name, bytes(wrong_stock), self.legacy_wifi))
        # Legacy driver.so over shorter backup (CN 418329B)
        self.assertFalse(self._check(name, self.stock_wifi[:-32], self.legacy_wifi))
        # Legacy driver.so accidentally saved as .carplay-stock (even if live == stock or MWLX)
        self.assertFalse(self._check(name, self.legacy_wifi, self.legacy_wifi))
        self.assertFalse(self._check(name, self.legacy_wifi, self.legacy_wifi + b'MWLX'))
        # Current MWLX driver accidentally saved as .carplay-stock
        mwlx = self.stock_wifi + b'MWLX'
        self.assertFalse(self._check(name, mwlx, mwlx))
        # Mutated legacy driver (1 byte flipped) must not pass
        bad_legacy = bytearray(self.legacy_wifi)
        bad_legacy[-1] ^= 0x01
        self.assertFalse(self._check(name, self.stock_wifi, bytes(bad_legacy)))
        # Non-ELF rejected
        self.assertFalse(self._check(name, b'not-elf', self.legacy_wifi))

    def test_btstack_and_si_and_unknown_path(self):
        elf = b'\x7fELFstock-body'
        # btstack
        self.assertTrue(self._check('btstack', elf, elf))
        self.assertTrue(self._check('btstack', elf, elf + b'BTGX'))
        self.assertFalse(self._check('btstack', elf + b'BTGX', elf + b'BTGX'))
        self.assertFalse(self._check('btstack', elf, elf + b'OTHER'))
        # smartphone_integrator: current, wired re-arm; reject stage2 as stock or live
        cur_si = b'\x7fELFsi-startup:/si-wireless/smartphone_integrator'
        old_si = b'\x7fELFsi-startup:/si-wireless-stage2/smartphone_integrator'
        self.assertTrue(self._check('smartphone_integrator', elf, cur_si))
        self.assertFalse(self._check('smartphone_integrator', elf, old_si))
        self.assertFalse(self._check('smartphone_integrator', cur_si, cur_si))
        self.assertFalse(self._check('smartphone_integrator', old_si, old_si))
        wired_stock = b'\x7fELFprefix\x00\x30\xa0\xe3suffix'
        wired_live = b'\x7fELFprefix\x2e\x33\x09\xe0suffix'
        self.assertTrue(self._check('smartphone_integrator', wired_stock, wired_live))
        self.assertFalse(self._check('smartphone_integrator', wired_stock, wired_live + b'X'))
        # Unknown path fails closed
        self.assertFalse(self._check('unknown_binary', elf, elf))

    def test_symlinks_and_missing_files_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            real_stock = Path(tmp) / 'real_stock'
            real_live = Path(tmp) / 'real_live'
            real_stock.write_bytes(self.stock_wifi)
            real_live.write_bytes(self.legacy_wifi)
            # Symlinked live or backup must be rejected
            p = Path(tmp) / 'devnp-mrvl_wlan-sdiorm.so'
            p.symlink_to(real_live)
            Path(str(p) + '.carplay-stock').write_bytes(self.stock_wifi)
            self.assertFalse(self.sg.compatible(str(p)))
            p.unlink()
            p.write_bytes(self.legacy_wifi)
            Path(str(p) + '.carplay-stock').unlink()
            Path(str(p) + '.carplay-stock').symlink_to(real_stock)
            self.assertFalse(self.sg.compatible(str(p)))
            # Dangling symlink backup rejected without crashing
            Path(str(p) + '.carplay-stock').unlink()
            Path(str(p) + '.carplay-stock').symlink_to(Path(tmp) / 'missing_target')
            self.assertFalse(self.sg.compatible(str(p)))
            # Missing live file rejected without crashing
            p.unlink()
            Path(str(p) + '.carplay-stock').unlink()
            Path(str(p) + '.carplay-stock').write_bytes(self.stock_wifi)
            self.assertFalse(self.sg.compatible(str(p)))

    def test_micropython_uhashlib_fallback_compat(self):
        # Force real ImportError fallback path to uhashlib / ubinascii at module import time.
        import binascii as real_binascii
        import builtins
        import types

        class MicroHash:
            def __init__(self):
                self._h = hashlib.sha256()

            def update(self, data):
                self._h.update(data)

            def digest(self):
                return self._h.digest()

        fake_uhashlib = types.ModuleType('uhashlib')
        fake_uhashlib.sha256 = MicroHash
        fake_ubinascii = types.ModuleType('ubinascii')
        fake_ubinascii.hexlify = real_binascii.hexlify

        real_import = builtins.__import__

        def fake_import(name, *args, **kwargs):
            if name in ('hashlib', 'binascii'):
                raise ImportError('simulated MicroPython')
            return real_import(name, *args, **kwargs)

        sys.modules['uhashlib'] = fake_uhashlib
        sys.modules['ubinascii'] = fake_ubinascii
        builtins.__import__ = fake_import
        try:
            mp_sg = load_stock_guard()
            self.assertEqual(
                mp_sg._sha256_bytes(self.legacy_wifi),
                mp_sg.LEGACY_WIFI_DRIVER_SHA256,
            )
        finally:
            builtins.__import__ = real_import
            sys.modules.pop('uhashlib', None)
            sys.modules.pop('ubinascii', None)


if __name__ == '__main__':
    unittest.main()
