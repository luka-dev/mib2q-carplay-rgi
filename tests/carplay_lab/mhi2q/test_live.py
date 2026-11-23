"""Unit tests for the live dual-screen mirror, labctl framing, keypad codes, and audio headers."""
import struct
import unittest

from tests.carplay_lab.mhi2q import live_viewer as lv


class LiveViewerProtocolTests(unittest.TestCase):
    def test_parse_live_header_validates_magic_and_fields(self):
        raw = struct.pack("<11I", lv.LIVE_MAGIC, 1, 42, 1024, 480, 1, 99, 1440, 542, 1440, 542)
        parsed = lv.parse_live_header(raw)
        self.assertEqual(parsed, {
            "main_seq": 42, "main_w": 1024, "main_h": 480, "scanout_active": True,
            "alt_seq": 99, "alt_w": 1440, "alt_h": 542, "alt_coded_w": 1440, "alt_coded_h": 542,
        })
        self.assertIsNone(lv.parse_live_header(b"\x00" * 44))
        self.assertIsNone(lv.parse_live_header(raw[:16]))

    def test_touch_packet_clamps_and_frames_little_endian_coords(self):
        pkt = lv.encode_touch_packet(True, 512, 240)
        magic, kind, length = struct.unpack_from(">BBH", pkt, 0)
        down, x, y = struct.unpack_from("<BHH", pkt, 4)
        self.assertEqual((magic, kind, length), (0xA5, 1, 5))
        self.assertEqual((down, x, y), (1, 512, 240))
        clamped = lv.encode_touch_packet(False, 9999, -5)
        self.assertEqual(struct.unpack_from("<BHH", clamped, 4), (0, 1023, 0))
        knob = lv.encode_knob_packet(buttons=1, dx=-1, dy=1, wheel=-2)
        self.assertEqual(struct.unpack_from(">BBH", knob, 0), (0xA5, 3, 4))
        self.assertEqual(struct.unpack_from("<Bbbb", knob, 4), (1, -1, 1, -2))

    def test_bus_packets_match_carplay_bus_protocol(self):
        z = lv.encode_alt_zoom(-2)
        self.assertEqual(struct.unpack_from(">BBHHB", z, 0), (0xA5, 2, 4, lv.CMD_ALT_ZOOM, lv.BUS_FLAG_BINARY))
        self.assertEqual(struct.unpack_from("<b", z, 7), (-2,))

        zone = lv.encode_alt_zone(1, 300)
        self.assertEqual(struct.unpack_from(">BBHHB", zone, 0), (0xA5, 2, 6, lv.CMD_ALT_ZONE, lv.BUS_FLAG_BINARY))
        self.assertEqual(struct.unpack_from("<BH", zone, 7), (1, 300))

        self.assertEqual(lv.encode_alt_rgi(True)[-1:], b"\x01")
        self.assertEqual(lv.encode_upmix(2)[-1:], b"\x02")
        self.assertEqual(lv.encode_spatial(False)[-1:], b"\x00")
        with self.assertRaises(ValueError):
            lv.encode_alt_zone(9)

    def test_audio_header_roundtrip(self):
        hdr = struct.pack("<IIHHI", lv.AUDIO_MAGIC, 48000, 2, 16, 4096)
        self.assertEqual(lv.parse_audio_header(hdr), (48000, 2, 16, 4096))
        self.assertIsNone(lv.parse_audio_header(struct.pack("<IIHHI", 0, 48000, 2, 16, 4096)))
        self.assertIsNone(lv.parse_audio_header(struct.pack("<IIHHI", lv.AUDIO_MAGIC, 48000, 2, 16, 999999)))

    def test_dsistub_keypanel_codes_match_guest_table(self):
        self.assertEqual(lv.KEYPANEL["WHEEL_CW"], 250)
        self.assertEqual(lv.KEYPANEL["WHEEL_CCW"], 251)
        self.assertEqual(lv.KEYPANEL["MENU"], 249)
        self.assertEqual(lv.KEYPANEL["PUSH_HMI"], 248)
        self.assertEqual(lv.KEYPANEL["JOY_PUSH"], 100)
        self.assertEqual(lv.KEYPANEL["RETURN"], 15)


if __name__ == "__main__":
    unittest.main()
