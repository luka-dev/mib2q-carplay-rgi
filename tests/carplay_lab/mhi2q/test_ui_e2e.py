"""Offline unit tests for the headless MU1316 UI E2E harness."""
import unittest

from tests.carplay_lab.mhi2q.ui_e2e import (
    frame_diff_ratio,
    parse_hook_bus_log,
    scan_serial_log,
)


class UiE2eHelpersTest(unittest.TestCase):
    def test_frame_diff_ratio(self):
        black = bytes(1024 * 480 * 3)
        white = bytes([255]) * (1024 * 480 * 3)
        self.assertEqual(frame_diff_ratio(black, black), 0.0)
        self.assertEqual(frame_diff_ratio(black, white), 1.0)
        half = black[:len(black) // 2] + white[len(black) // 2:]
        self.assertAlmostEqual(frame_diff_ratio(black, half), 0.5, places=3)

    def test_serial_log_scanner_clean(self):
        log = (
            "MHI2Q_J9_PATCH_PASS\n"
            "MHI2Q_DIO_PRELOAD_PASS\n"
            "java.lang.NoClassDefFoundError: de.mib.swdiagnosis.ecall.EcallDiagnosis\n"
            "java.lang.NoClassDefFoundError: de.mib.swdiagnosis.wirelesscharging.WirelessChargingDiag\n"
            "Lastmode application is active!\n"
            "[DSIStub] KP: updateEncoder2(kbd=0,enc=16,inc=1) ROTARY-TURN\n"
        )
        self.assertEqual(scan_serial_log(log), [])

    def test_serial_log_scanner_catches_linkage_and_npe(self):
        log = (
            "MHI2Q_J9_PATCH_PASS\n"
            "java.lang.NoSuchMethodError: de.audi.app.tone.SoundControl.foo()V\n"
            "java.lang.NullPointerException\n"
            "    at com.luka.carplay.tone.SoundControlUi.onClick(SoundControlUi.java:42)\n"
        )
        hits = scan_serial_log(log)
        self.assertEqual(len(hits), 2)
        self.assertIn("NoSuchMethodError", hits[0])
        self.assertIn("SoundControlUi", hits[1])

    def test_parse_hook_bus_log_v2_trims(self):
        log = (
            "[HOOK] 00:06:42.511 [INF] [BUS] connector thread started pid=123 -> 127.0.0.1:19810\n"
            "[HOOK] 00:06:42.535 [INF] [BUS] bus initialised FORKSAFE owner-pid=123 on 127.0.0.1:19810\n"
            "[HOOK] 00:06:42.678 [WRN] [UPMIX] upmix level normal (from CarplayBus)\n"
            "[HOOK] 00:06:42.694 [WRN] [UPMIX] spatial audio on (from CarplayBus)\n"
            "[HOOK] 00:06:42.718 [WRN] [UPMIX] audio height cfg h20=0 h51=0 hbm=1 c20=0 r20=0 c51=0 r51=0 c512=3 r512=-3 (from CarplayBus)\n"
            "[DSIStub] KP: updateEncoder2(kbd=0,enc=16,inc=1) ROTARY-TURN\n"
        )
        parsed = parse_hook_bus_log(log)
        self.assertTrue(parsed["bus_started"])
        self.assertEqual(parsed["upmix_cmds"], ["normal"])
        self.assertEqual(parsed["spatial_cmds"], ["on"])
        self.assertTrue(parsed["has_v2_trims"])
        self.assertEqual(parsed["keypanel_events"], 1)

    def test_parse_hook_bus_log_legacy_2byte_flagged_as_non_v2(self):
        log = (
            "[HOOK] 00:06:42.535 [INF] [BUS] bus initialised FORKSAFE owner-pid=123 on 127.0.0.1:19810\n"
            "[HOOK] 00:06:42.718 [WRN] [UPMIX] audio height cfg h20=0 h51=0 (from CarplayBus)\n"
        )
        parsed = parse_hook_bus_log(log)
        self.assertTrue(parsed["bus_started"])
        self.assertFalse(parsed["has_v2_trims"])


if __name__ == "__main__":
    unittest.main()
