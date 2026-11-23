from contextlib import nullcontext
import subprocess
import unittest
from unittest.mock import Mock, patch

from . import usb4, wired
from .usb4 import NcmRelay, iap_input_endpoint, ncm_data_interface, ncm_endpoints
from ..legacy_ios.ncm_link import encode_ntb
from .wired import evidence


class WiredEvidenceTest(unittest.TestCase):
    def test_late_snapshot_requires_a_complete_dio_listing_started_after_hmi(self):
        start = "MHI2Q_IAP_DIO_BEGIN\n"
        end = "MHI2Q_IAP_DIO_END\n"
        hmi = "HMI STARTUP FINISHED\n"
        pid = "  184341 n/apps/dio_manager \n"
        fd = "\t4  123 rw   0 /dev/otg-cinemo\n"
        early = start + pid + fd + end
        trace = early + start + pid + hmi + fd + end
        self.assertTrue(wired.dio_otg_snapshot(trace, False))
        for partial in ("", start + pid, start + fd + end):
            self.assertIsNone(wired.dio_otg_snapshot(trace + partial, True))
        self.assertFalse(wired.dio_otg_snapshot(trace + start + pid + "trace: /dev/otg-cinemo\n" + end, True))
        self.assertTrue(wired.dio_otg_snapshot(trace + early, True))

    def test_central_screen_requires_its_mode_and_its_framebuffer_pipeline(self):
        mode = "[wfd] wfdSetPortMode port 4 -> 1024x480"
        binding = "[wfd] bind pipeline 2 -> port 4"
        self.assertTrue(evidence(mode + "\n" + binding, "")["main_display_configured"])
        for trace in (mode, binding, mode + "\n[wfd] bind pipeline 2 -> port 1"):
            self.assertFalse(evidence(trace, "")["main_display_configured"])

    def test_multicast_self_reply_and_duplicate_sequences(self):
        peer = "fe80::1234"
        output = ("16 bytes from fe80::abcd%ecm0, icmp_seq=0 hlim=64 time=0 ms\n"
                  "16 bytes from fe80::1234%ecm0, icmp_seq=1 hlim=64 time=1 ms\n"
                  "16 bytes from fe80::1234%ecm0, icmp_seq=1 hlim=64 time=1 ms")
        self.assertEqual(evidence(output, peer)["unique_peer_replies"], 1)

    def test_both_usb_ids_must_belong_to_one_guest_device(self):
        rows = "Device Address : 1\nVendor : 0x05ac\nDevice Address : 2\nProduct : 0x12a8\n"
        def observed(text):
            return evidence("MHI2Q_USB_LIST_BEGIN\n" + text + "MHI2Q_USB_LIST_END", "")["iphone_on_guest_usb"]
        self.assertFalse(observed(rows))
        self.assertTrue(observed(rows + "Device Address : 3\nVendor : 0x05ac\nProduct : 0x12a8\n"))

    def test_transient_registry_error_requires_the_same_endpoint(self):
        failed = subprocess.CalledProcessError(1, ["ioreg"])
        endpoint = {"interface": "en9", "interface_registry_id": 12}
        with patch.object(wired.ethernet, "discovery", side_effect=[failed, endpoint]), patch.object(wired.time, "sleep"):
            wired.verify_endpoint({"udid": "test"}, endpoint)
        with patch.object(wired.ethernet, "discovery", return_value=dict(endpoint, interface_registry_id=13)):
            with self.assertRaisesRegex(RuntimeError, "interface changed"):
                wired.verify_endpoint({"udid": "test"}, endpoint)

class Usb4DescriptorTest(unittest.TestCase):
    def test_active_ncm_data_interface(self):
        control = bytes.fromhex("0904010001020d0005")
        idle = bytes.fromhex("09040200000a000107")
        active = bytes.fromhex("09040201020a000107")
        self.assertEqual(ncm_data_interface(control + idle + active), 2)
        for invalid in (control + idle, active, control + active[:-1], b"\x00\x04"):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                ncm_data_interface(invalid)

    def test_data_pipes_belong_to_the_active_interface(self):
        vendor = bytes.fromhex("0904000002fff0000407058102000200")
        control = bytes.fromhex("0904010001020d0005")
        active = bytes.fromhex("09040201020a0001070705840200020007050502000200")
        self.assertEqual(ncm_endpoints(vendor + control + active, 2),
                         {"control": 1, "in": 4, "in_packet": 512, "out": 5, "out_packet": 512})
        with self.assertRaises(ValueError):
            ncm_endpoints(vendor + control + active[:-7], 2)

    def test_bulk_retry_and_zero_length_packet(self):
        caps = dict(input_size=16384, output_size=16384, divisor=4, remainder=0,
                    alignment=4, in_packet=512, out_packet=512, **{"in": 4, "out": 5})
        frame = b"q" * 480
        block = encode_ntb(frame, 0)
        self.assertEqual(len(block), 512)
        capture = Mock()
        capture.receive.side_effect = [(0, frame), None]
        relay = NcmRelay(None, caps, capture)
        relay.token = Mock(side_effect=[block, None, None, b"", None, b"", b""])
        relay.pump()
        self.assertEqual(relay.sent_frames, 0)
        capture.send.assert_not_called()
        relay.pump()
        capture.send.assert_called_once_with(frame)
        self.assertIsInstance(capture.send.call_args.args[0], bytes)
        self.assertEqual(relay.sent_frames, 1)
        writes = [c.args[0] for c in relay.token.call_args_list if c.args[0].startswith("out")]
        self.assertEqual(writes, [f"out 1 5 {block.hex()}", f"out 1 5 {block.hex()}", "out 1 5 "])

    def test_native_ping_requires_the_correct_interface(self):
        line = "16 bytes from fe80::42%ecm0, icmp_seq=1"
        self.assertEqual(evidence(line, "fe80::42", "carplay0")["unique_peer_replies"], 0)

    def test_iap_detection_uses_only_the_vendor_bulk_input(self):
        iap = bytes.fromhex("0904000002fff000040705810200020007050202000200")
        ncm = bytes.fromhex("09040201020a00010707058402000200")
        self.assertEqual(iap_input_endpoint(ncm + iap), (1, 512))
        for bad in (ncm, iap + iap, iap[:-1]):
            with self.subTest(config=bad), self.assertRaises(ValueError):
                iap_input_endpoint(bad)

    def test_iap_probe_requires_a_detection_packet_before_deadline(self):
        config = bytes.fromhex("0904000002fff000040705810200020007050202000200")
        for packets, detected, size in ((["nak", "ack 00"], False, 1),
                                         (["nak", "ack ff550200ee10"], True, 6)):
            replies = iter(packets)
            def execute(command, **kwargs):
                if command == "qom-get":
                    return next(replies)
                self.assertEqual((command, kwargs["value"]), ("qom-set", "in 1 1 512"))
            with self.subTest(packets=packets), patch.object(usb4, "qmp_connection", return_value=nullcontext(execute)), \
                    patch.object(usb4.time, "monotonic", side_effect=[0, 1, 2]), patch.object(usb4.time, "sleep"):
                result = usb4.observe_iap_detection(None, config, 2)
            self.assertEqual(result, dict(in_endpoint=1, in_bytes=size, nak_count=1, detection_seen=detected))
