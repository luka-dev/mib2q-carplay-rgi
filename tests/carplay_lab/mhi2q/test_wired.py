import subprocess
import unittest
from unittest.mock import patch

from . import wired
from .wired import evidence


class WiredEvidenceTest(unittest.TestCase):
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
