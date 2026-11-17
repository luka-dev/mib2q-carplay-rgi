#!/usr/bin/env python3
"""Compatibility command for the single SCNSPLT1 net (conv2048s).
The retired SVOCNET1 exporter is archived with the experimental results.
See splitnet_blob.py for the current format and parity checks.
"""

from splitnet_blob import *

if __name__ == "__main__":
    import runpy

    runpy.run_module("splitnet_blob", run_name="__main__")
