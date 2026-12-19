#!/usr/bin/env python3
"""Host-side regression tests for the DTB/pack-boot shell entry points."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
BUILD_SH = ROOT / "build.sh"


class BuildShellTests(unittest.TestCase):
    def test_dtb_make_tracks_includes_and_flags(self) -> None:
        dtc = ROOT / "out/core/scripts/dtc/dtc"
        if not (dtc.is_file() or shutil.which("dtc")) or not shutil.which("cc"):
            self.skipTest("requires dtc and cc")
        with tempfile.TemporaryDirectory() as tmp:
            name = "kona-v2.1-19805.dtb"
            out = Path(tmp) / name
            out.write_bytes(b"old build without dependencies")
            source = shutil.copytree(ROOT / "devicetree", Path(tmp) / "devicetree")
            command = ["make", "-s", "-C", str(source), f"SRCTREE={ROOT}", f"OUT_DIR={tmp}", name]
            subprocess.run(command, check=True)
            original = out.read_bytes()
            self.assertEqual(original[:4], bytes.fromhex("d00dfeed"))
            stamp = out.stat().st_mtime_ns
            subprocess.run(command, check=True)
            self.assertEqual(out.stat().st_mtime_ns, stamp)
            with (source / "qcom/kona.dtsi").open("a") as stream:
                stream.write("\n/ { test-shared-include; };\n")
            subprocess.run(command, check=True)
            self.assertIn(b"test-shared-include", out.read_bytes())
            original = out.read_bytes()
            subprocess.run(command + ["EXTRA_CPPFLAGS=-DSM8250_ENABLE_PSCI_CPUIDLE"], check=True)
            self.assertNotEqual(out.read_bytes(), original)



if __name__ == "__main__":
    unittest.main()
