#!/usr/bin/env python3
"""Check that the issue forms offer exactly the firmware trains the installer recognises."""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parent.parent
INSTALLER = ROOT / "install_MoreIncredibleBash/mod/custom.sh"
FORMS = ROOT / ".github/ISSUE_TEMPLATE"


class FirmwareLists(unittest.TestCase):
    def test_forms_match_installer(self):
        body = re.search(r"^train_verified\(\) \{\n(.*?)^\}", INSTALLER.read_text(), re.M | re.S)
        self.assertIsNotNone(body, "train_verified() not found in the installer")
        trains = sorted(re.findall(r"MHI2Q_\w+", body[1]))
        self.assertTrue(trains)
        for name in ("bug_report.yml", "compatibility_report.yml"):
            with self.subTest(form=name):
                options = re.findall(r"^\s+- (MHI2Q_\w+)$", (FORMS / name).read_text(), re.M)
                self.assertEqual(sorted(options), trains)


if __name__ == "__main__":
    unittest.main()
