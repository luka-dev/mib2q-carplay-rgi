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
        wired_stock = (
            b'\x7fELFprefix'
            + self.sg.SI_REARM_PRE + self.sg.SI_REARM_OLD + self.sg.SI_REARM_POST
            + b'suffix'
        )
        wired_live = (
            b'\x7fELFprefix'
            + self.sg.SI_REARM_PRE + self.sg.SI_REARM_NEW + self.sg.SI_REARM_POST
            + b'suffix'
        )
        self.assertTrue(self._check('smartphone_integrator', wired_stock, wired_live))
        self.assertFalse(self._check('smartphone_integrator', wired_stock, wired_live + b'X'))
        # Real MU1316 stock + current wired SI (re-arm + Cleanup-only onJob_switchPort fallback)
        real_si_stock = (
            ROOT / 'deploy' / 'experimental' / 'usb_replug_recovery'
            / 'bundle_mu1316_p5087' / 'stock' / 'smartphone_integrator'
        ).read_bytes()
        real_si_legacy = (
            ROOT / 'deploy' / 'experimental' / 'usb_replug_recovery'
            / 'bundle_mu1316_p5087' / 'payload' / 'smartphone_integrator'
        ).read_bytes()
        real_si_full = (
            ROOT / 'deploy' / 'smartphone_integrator' / 'smartphone_integrator'
        ).read_bytes()
        self.assertTrue(self._check('smartphone_integrator', real_si_stock, real_si_legacy))
        self.assertTrue(self._check('smartphone_integrator', real_si_stock, real_si_full))
        # Poisoned backups (legacy or full saved as .carplay-stock) must be rejected even if live==stock or launcher
        self.assertFalse(self._check('smartphone_integrator', real_si_legacy, real_si_legacy))
        self.assertFalse(self._check('smartphone_integrator', real_si_legacy, real_si_full))
        self.assertFalse(self._check('smartphone_integrator', real_si_legacy, cur_si))
        self.assertFalse(self._check('smartphone_integrator', real_si_full, real_si_full))
        self.assertFalse(self._check('smartphone_integrator', real_si_full, cur_si))
        mut_si = bytearray(real_si_full)
        mut_si[-1] ^= 0x01
        self.assertFalse(self._check('smartphone_integrator', real_si_stock, bytes(mut_si)))
        # Half-patched (fallback without re-arm) rejected
        rearm_pos = real_si_stock.index(self.sg.SI_REARM_PRE + self.sg.SI_REARM_OLD + self.sg.SI_REARM_POST) + 16
        half_si = bytearray(real_si_full)
        half_si[rearm_pos:rearm_pos + 4] = self.sg.SI_REARM_OLD
        self.assertFalse(self._check('smartphone_integrator', real_si_stock, bytes(half_si)))
        # Lone/torn patched words inside multi-word sites must be rejected even when live==stock
        sp_at = real_si_stock.index(self.sg.SI_SWITCHPORT_ANCHOR)
        for torn_off, torn_word in (
            (rearm_pos - 28, self.sg.SI_REARM_FLAG_NEW[:4]),
            (rearm_pos - 24, self.sg.SI_REARM_FLAG_NEW[4:8]),
            (rearm_pos - 20, self.sg.SI_REARM_FLAG_NEW[8:12]),
            (sp_at + self.sg.SI_SWITCHPORT_SETUP_REL + 0, self.sg.SI_SWITCHPORT_SETUP_NEW[0:4]),
            (sp_at + self.sg.SI_SWITCHPORT_SETUP_REL + 4, self.sg.SI_SWITCHPORT_SETUP_NEW[4:8]),
            (sp_at + self.sg.SI_SWITCHPORT_SETUP_REL + 8, self.sg.SI_SWITCHPORT_SETUP_NEW[8:12]),
            (sp_at + self.sg.SI_SWITCHPORT_SETUP_REL + 12, self.sg.SI_SWITCHPORT_SETUP_NEW[12:16]),
            (sp_at + 0x110, self.sg.SI_SWITCHPORT_SITES[2][2][:4]),
            (sp_at + 0x114, self.sg.SI_SWITCHPORT_SITES[2][2][4:]),
            (sp_at + 0x288, self.sg.SI_SWITCHPORT_SITES[8][2][:4]),
            (sp_at + 0x28c, self.sg.SI_SWITCHPORT_SITES[8][2][4:]),
        ):
            torn = bytearray(real_si_stock)
            torn[torn_off:torn_off + 4] = torn_word
            self.assertFalse(self._check('smartphone_integrator', bytes(torn), bytes(torn)))
            self.assertFalse(self._check('smartphone_integrator', bytes(torn), cur_si))
        # Untested pure-stock MHI2Q variants (same anchor, shifted branch or different setup reg)
        # must NOT false-positive as already patched!
        sim_shifted = bytearray(real_si_stock)
        sim_shifted[sp_at + 0x15c:sp_at + 0x160] = b'\xc3\xff\xff\xea'
        self.assertFalse(self.sg._si_has_our_patch(bytes(sim_shifted)))
        self.assertTrue(self._check('smartphone_integrator', bytes(sim_shifted), bytes(sim_shifted)))
        sim_reg = bytearray(real_si_stock)
        sim_reg[sp_at + self.sg.SI_SWITCHPORT_SETUP_REL:sp_at + self.sg.SI_SWITCHPORT_SETUP_REL + 4] = b'\x0c\x22\x9f\xe5'
        self.assertFalse(self.sg._si_has_our_patch(bytes(sim_reg)))
        self.assertTrue(self._check('smartphone_integrator', bytes(sim_reg), bytes(sim_reg)))
        # Unknown path fails closed
        self.assertFalse(self._check('unknown_binary', elf, elf))

    def test_si_site_tables_in_sync_across_all_three_scripts(self):
        def load(rel_path, mod_name):
            spec = importlib.util.spec_from_file_location(mod_name, ROOT / rel_path)
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            return mod

        bp = load('deploy/binpatch/binpatch.py', 'binpatch_sync')
        wp = load('deploy/binpatch/si_wireless_patcher.py', 'si_wp_sync')
        sg = self.sg
        bp_pre, bp_old, bp_new, bp_post = bp.PATCHES['smartphone_integrator'][0]
        self.assertEqual((bp_pre, bp_old, bp_new, bp_post), (wp.REARM_PRE, wp.REARM_OLD, wp.REARM_NEW, wp.REARM_POST))
        self.assertEqual((bp_pre, bp_old, bp_new, bp_post), (sg.SI_REARM_PRE, sg.SI_REARM_OLD, sg.SI_REARM_NEW, sg.SI_REARM_POST))
        self.assertEqual(bp.SI_REARM_FLAG_GUARD, wp.REARM_FLAG_GUARD)
        self.assertEqual(bp.SI_REARM_FLAG_GUARD, sg.SI_REARM_FLAG_GUARD)
        self.assertEqual(bp.SI_REARM_FLAG_OLD_TAIL, wp.REARM_FLAG_OLD_TAIL)
        self.assertEqual(bp.SI_REARM_FLAG_OLD_TAIL, sg.SI_REARM_FLAG_OLD_TAIL)
        self.assertEqual(bp.SI_REARM_FLAG_NEW, wp.REARM_FLAG_NEW)
        self.assertEqual(bp.SI_REARM_FLAG_NEW, sg.SI_REARM_FLAG_NEW)
        self.assertEqual(bp.SI_SWITCHPORT_ANCHOR, wp.SWITCHPORT_ANCHOR)
        self.assertEqual(bp.SI_SWITCHPORT_ANCHOR, sg.SI_SWITCHPORT_ANCHOR)
        self.assertEqual(bp.SI_SWITCHPORT_GUARDS, wp.SWITCHPORT_GUARDS)
        self.assertEqual(bp.SI_SWITCHPORT_BLS, wp.SWITCHPORT_BLS)
        self.assertEqual(bp.SI_STOP_GUARDS, wp.SI_STOP_GUARDS)
        self.assertEqual(bp.SI_OPENER_GUARDS, wp.SI_OPENER_GUARDS)
        self.assertEqual(bp.SI_SWITCHPORT_SETUP_REL, wp.SWITCHPORT_SETUP_REL)
        self.assertEqual(bp.SI_SWITCHPORT_SETUP_REL, sg.SI_SWITCHPORT_SETUP_REL)
        self.assertEqual(bp.SI_SWITCHPORT_SETUP_OLD_TAIL, wp.SWITCHPORT_SETUP_OLD_TAIL)
        self.assertEqual(bp.SI_SWITCHPORT_SETUP_OLD_TAIL, sg.SI_SWITCHPORT_SETUP_OLD_TAIL)
        self.assertEqual(bp.SI_SWITCHPORT_SETUP_NEW, wp.SWITCHPORT_SETUP_NEW)
        self.assertEqual(bp.SI_SWITCHPORT_SETUP_NEW, sg.SI_SWITCHPORT_SETUP_NEW)
        self.assertEqual(bp.SI_SWITCHPORT_SITES, wp.SWITCHPORT_SITES)
        self.assertEqual(bp.SI_SWITCHPORT_SITES, sg.SI_SWITCHPORT_SITES)

    def test_si_preflight_and_make_stock_recovery(self):
        real_si_stock = (
            ROOT / 'deploy' / 'experimental' / 'usb_replug_recovery'
            / 'bundle_mu1316_p5087' / 'stock' / 'smartphone_integrator'
        ).read_bytes()
        real_si_legacy = (
            ROOT / 'deploy' / 'experimental' / 'usb_replug_recovery'
            / 'bundle_mu1316_p5087' / 'payload' / 'smartphone_integrator'
        ).read_bytes()
        real_si_full = (
            ROOT / 'deploy' / 'smartphone_integrator' / 'smartphone_integrator'
        ).read_bytes()
        cur_si = b'\x7fELFsi-startup:/si-wireless/smartphone_integrator'

        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'smartphone_integrator'
            out = Path(tmp) / 'out_stock'
            # 1. Pure stock -> copy
            p.write_bytes(real_si_stock)
            self.assertTrue(self.sg.preflight_si(str(p)))
            self.assertTrue(self.sg.make_si_stock(str(p), str(out)))
            self.assertEqual(out.read_bytes(), real_si_stock)
            out.unlink()
            # 2. Legacy 4-byte SI with .usb-replug-stock -> adopt verified bundle backup
            p.write_bytes(real_si_legacy)
            Path(str(p) + '.usb-replug-stock').write_bytes(real_si_stock)
            self.assertTrue(self.sg.preflight_si(str(p)))
            self.assertTrue(self.sg.make_si_stock(str(p), str(out)))
            self.assertEqual(out.read_bytes(), real_si_stock)
            out.unlink()
            Path(str(p) + '.usb-replug-stock').unlink()
            # 3. Legacy 4-byte SI without .usb-replug-stock -> lossless reconstruction
            self.assertTrue(self.sg.preflight_si(str(p)))
            self.assertTrue(self.sg.make_si_stock(str(p), str(out)))
            self.assertEqual(out.read_bytes(), real_si_stock)
            out.unlink()
            # 4. Full SI with matching .usb-replug-stock -> adopt
            p.write_bytes(real_si_full)
            Path(str(p) + '.usb-replug-stock').write_bytes(real_si_stock)
            self.assertTrue(self.sg.preflight_si(str(p)))
            self.assertTrue(self.sg.make_si_stock(str(p), str(out)))
            self.assertEqual(out.read_bytes(), real_si_stock)
            out.unlink()
            Path(str(p) + '.usb-replug-stock').unlink()
            # 5. Full SI without any backup -> fail closed
            self.assertFalse(self.sg.preflight_si(str(p)))
            self.assertFalse(self.sg.make_si_stock(str(p), str(out)))
            self.assertFalse(out.exists())
            # 6. Wireless launcher without .carplay-stock (even if .usb-replug-stock exists) -> fail closed
            p.write_bytes(cur_si)
            Path(str(p) + '.usb-replug-stock').write_bytes(real_si_stock)
            self.assertFalse(self.sg.preflight_si(str(p)))
            self.assertFalse(self.sg.make_si_stock(str(p), str(out)))
            self.assertFalse(out.exists())
            Path(str(p) + '.usb-replug-stock').unlink()
            # 7. Legacy 4-byte .carplay-stock (created by older HEAD wireless installer) -> detect & repair
            bak = Path(str(p) + '.carplay-stock')
            bak.write_bytes(real_si_legacy)
            p.write_bytes(cur_si)
            self.assertTrue(self.sg.is_legacy_si_stock(str(p)))
            self.assertTrue(self.sg.repair_legacy_si_stock(str(p), str(out)))
            self.assertEqual(out.read_bytes(), real_si_stock)
            out.unlink()
            # Legacy backup with SWDL-replaced live binary (different train) must NOT repair
            # and must NOT delete a pre-existing output file.
            other_live = bytearray(real_si_stock)
            other_live[-1] ^= 0xFF
            p.write_bytes(bytes(other_live))
            out.write_bytes(b'KEEP_EXISTING')
            self.assertFalse(self.sg.is_legacy_si_stock(str(p)))
            self.assertFalse(self.sg.repair_legacy_si_stock(str(p), str(out)))
            self.assertEqual(out.read_bytes(), b'KEEP_EXISTING')
            out.unlink()
            # Full SI saved as .carplay-stock must NOT be treated as legacy-repairable
            bak.write_bytes(real_si_full)
            p.write_bytes(cur_si)
            self.assertFalse(self.sg.is_legacy_si_stock(str(p)))
            self.assertFalse(self.sg.repair_legacy_si_stock(str(p), str(out)))
            self.assertFalse(out.exists())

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
