"""Host tests for the shared scheduler payload in exported vendor bundles."""
import tempfile
import unittest
from pathlib import Path

from export_kernel_bundle import BundleError, PERF_TARGET, QCOM_POST_BOOT, scheduler_payload


class SchedulerBundleTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.stock = self.root / QCOM_POST_BOOT
        self.stock.parent.mkdir()
        self.stock.write_text("#!/vendor/bin/sh\n# license\necho stock\n")
        self.perf = self.root / PERF_TARGET
        self.perf.parent.mkdir(parents=True)
        self.perf.write_text('<ResourceConfigs><PerfResources><Config Node="stock"/>'
                             '</PerfResources></ResourceConfigs>')

    def test_stock_and_reexport(self):
        payload = scheduler_payload(self.root)
        self.assertEqual(len(payload), 8)
        self.assertTrue(payload[QCOM_POST_BOOT].endswith(b"echo stock\n"))
        self.assertIn(b'Node="stock"', payload[PERF_TARGET])
        for rel, data in payload.items():
            path = self.root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        self.assertEqual(payload, scheduler_payload(self.root))

    def test_missing_and_redirected_stock(self):
        self.stock.unlink()
        with self.assertRaisesRegex(BundleError, "missing"):
            scheduler_payload(self.root)
        self.stock.symlink_to(self.perf)
        with self.assertRaisesRegex(BundleError, "symlink"):
            scheduler_payload(self.root)

    def test_partial_guard(self):
        self.stock.write_text("#!/vendor/bin/sh\n# SM8250_MULTIKERNEL_GUARD\n")
        with self.assertRaisesRegex(BundleError, "guard"):
            scheduler_payload(self.root)

    def test_invalid_perf(self):
        for xml in ("<", "<ResourceConfigs><PerfResources/></ResourceConfigs>"):
            self.perf.write_text(xml)
            with self.assertRaises(BundleError):
                scheduler_payload(self.root)


if __name__ == "__main__":
    unittest.main()
