import unittest
from . import lab, provision


class ProvisionTest(unittest.TestCase):
    def test_host_library_is_checked_before_using_existing_guest(self):
        settings = lab.profile()
        machine = {"name": settings["machine"], "libraryRoot": "/different-library"}
        with self.assertRaisesRegex(ValueError, "libraryRoot"):
            provision.check_profile(machine, settings)
