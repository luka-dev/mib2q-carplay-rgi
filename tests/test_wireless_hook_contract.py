#!/usr/bin/env python3
"""Exercise real wireless/altScreen callbacks with host CF/key/ARM-pointer fixtures."""
from pathlib import Path
import os
import platform
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
# Strict C99 hides the Darwin declarations used by the socket and loader fixtures.
HOST_DEFINES = ["-D_DARWIN_C_SOURCE"] if platform.system() == "Darwin" else []

class WirelessHookContract(unittest.TestCase):
    def test_iap_channel_parser(self):
        with tempfile.TemporaryDirectory(prefix="iap-channel-") as directory:
            binary = Path(directory) / "iap_channel_test"
            command = [os.environ.get("CC", "cc"), "-std=c99", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                       "-DCP_IAP_CHANNEL_PARSER_ONLY=1", "-DENABLE_LOGGING=0",
                       "-fsanitize=address,undefined",
                       "hook/wireless/iap_channel.c", "tests/iap_channel_test.c",
                       "-o", str(binary)]
            subprocess.run(command, cwd=ROOT, check=True)
            subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=20)

    def test_iap_channel_runtime(self):
        with tempfile.TemporaryDirectory(prefix="iap-runtime-") as directory:
            binary = Path(directory) / "iap_channel_runtime_test"
            command = [os.environ.get("CC", "cc"), "-std=c99", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                       *HOST_DEFINES, "-pthread", "-DENABLE_LOGGING=0", "-DCP_IAP_DAEMON_PORT=57394u",
                       "-DCP_IAP_CHANNEL_TEST_SESS_CTRL=1", "-DIAP_DISABLE_BT_HOLD_MS=600u",
                       "-fsanitize=address,undefined",
                       "hook/wireless/iap_channel.c", "tests/iap_channel_runtime_test.c",
                       "-ldl", "-rdynamic", "-o", str(binary)]
            subprocess.run(command, cwd=ROOT, check=True)
            subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=20)

    def test_mainhigh_control_engine(self):
        with tempfile.TemporaryDirectory(prefix="mainhigh-ctrl-") as directory:
            binary = Path(directory) / "mainhigh_control_test"
            command = [os.environ.get("CC", "cc"), "-std=c99", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                       *HOST_DEFINES, "-pthread", "-fsanitize=address,undefined",
                       "hook/wireless/mainhigh_control.c", "tests/mainhigh_control_test.c",
                       "-o", str(binary)]
            subprocess.run(command, cwd=ROOT, check=True)
            subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=20)

    def test_callbacks(self):
        self.check_callbacks(False)

    def test_qemu_paired111_callbacks(self):
        self.check_callbacks(True)

    def test_production_paired111_callbacks(self):
        self.check_callbacks(True, False)

    def check_callbacks(self, paired_alt, capture=True):
        with tempfile.TemporaryDirectory(prefix="wireless-contract-") as directory:
            binary = Path(directory) / "contract"
            compiler = os.environ.get("CC", "clang" if platform.system() != "Darwin" else "cc")
            flags = [*HOST_DEFINES, "-Wl,-dead_strip"] if platform.system() == "Darwin" else [
                "-fuse-ld=lld", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-fsanitize-address-globals-dead-stripping", "-ldl"]
            command = [compiler, "-O1", "-g", "-pthread",
                       "-DENABLE_LOGGING=0", "-fsanitize=address,undefined",
                       "tests/wireless_owner_setup_test.c", "tests/wireless_media_contract_test.c",
                       "tests/wireless_altscreen_policy_test.c", "hook/altscreen/altscreen_av.c",
                       "hook/wireless/mainhigh_control.c", "hook/wireless/iap_channel.c",
                       *flags, "-o", str(binary)]
            if paired_alt:
                command.insert(1,"-DCARPLAY_WIRELESS_ALT=1")
                if capture: command.insert(1,"-DCARPLAY_WIRELESS_ALT_QEMU=1")
            subprocess.run(command, cwd=ROOT, check=True)
            for suite in ("media", "altscreen", "owner"):
                with self.subTest(suite=suite):
                    subprocess.run([str(binary), suite], cwd=ROOT, check=True, timeout=20)

if __name__ == "__main__":
    unittest.main()
