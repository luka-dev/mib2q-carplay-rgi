import subprocess
import unittest

from .engine_build import BINARY


@unittest.skipUnless(BINARY.is_file(), "build the MU1316 engine with lab.sh build")
class MachineTest(unittest.TestCase):
    def test_usb_profiles_share_the_graphics_and_keypad_devices(self):
        for machine, controller, other, usb4 in (
            ("virt", "sysbus-ohci", "platform-ehci-usb", False),
            ("virt,mhi2q-ehci=on", "platform-ehci-usb", "sysbus-ohci", False),
            ("virt,mhi2q-ehci=on,mhi2q-usb4=on", "platform-ehci-usb", "sysbus-ohci", True),
        ):
            with self.subTest(machine=machine):
                result = subprocess.run(
                    [BINARY, "-M", machine, "-S", "-display", "none", "-nodefaults",
                     "-chardev", "null,id=keypad", "-monitor", "stdio"],
                    input="info qtree\nquit\n", capture_output=True, text=True,
                    timeout=15, check=True,
                )
                for device in (controller, "virt-gpu", "virt-keypad"):
                    self.assertIn(f"dev: {device},", result.stdout)
                self.assertNotIn(f"dev: {other},", result.stdout)
                self.assertEqual("dev: mhi2q-hsusb," in result.stdout, usb4)
