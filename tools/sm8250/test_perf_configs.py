#!/usr/bin/env python3
"""Host unit tests for multi-kernel Qualcomm Perf HAL resource configs."""

from pathlib import Path
import unittest
import xml.etree.ElementTree as ET

REPO_ROOT = Path(__file__).resolve().parents[2]
PERF_DIR = REPO_ROOT / "boards" / "common" / "vendor" / "etc" / "perf"
CONFIG_515 = PERF_DIR / "5.15" / "targetresourceconfigs.xml"
CONFIG_618 = PERF_DIR / "6.18" / "targetresourceconfigs.xml"
MAX_NODE_LEN = 150  # strlcpy(entry->node, node, 150) in TargetResourcesCB


def load_configs(path: Path) -> list[ET.Element]:
    tree = ET.parse(path)
    root = tree.getroot()
    if root.tag != "ResourceConfigs":
        raise AssertionError(f"{path}: unexpected root tag {root.tag!r}")
    perf_res = root.find("PerfResources")
    if perf_res is None:
        raise AssertionError(f"{path}: missing <PerfResources>")
    children = list(perf_res)
    for child in children:
        if child.tag != "Config":
            raise AssertionError(f"{path}: unexpected tag <{child.tag}>")
    return children


class TestPerfConfigs(unittest.TestCase):
    def _validate_common(self, path: Path, expected_kernel: str) -> dict[tuple[int, int], ET.Element]:
        self.assertTrue(path.is_file(), f"missing {path}")
        configs = load_configs(path)
        self.assertGreater(len(configs), 50)

        seen: dict[tuple[int, int], ET.Element] = {}
        for elem in configs:
            self.assertIn("MajorValue", elem.attrib)
            self.assertIn("MinorValue", elem.attrib)
            self.assertEqual(elem.attrib.get("Kernel"), expected_kernel)

            major = int(elem.attrib["MajorValue"], 0)
            minor = int(elem.attrib["MinorValue"], 0)
            self.assertGreaterEqual(major, 0)
            self.assertLessEqual(major, 0xE)
            self.assertGreaterEqual(minor, 0)

            key = (major, minor)
            self.assertNotIn(
                key,
                seen,
                f"{path}: duplicate (MajorValue, MinorValue) = ({hex(major)}, {hex(minor)})",
            )
            seen[key] = elem

            has_node = "Node" in elem.attrib
            has_supported = "Supported" in elem.attrib
            self.assertTrue(has_node or has_supported, f"{path}: {key} needs Node or Supported")

            if has_supported:
                self.assertIn(elem.attrib["Supported"].lower(), {"yes", "no"})
            if has_node:
                node = elem.attrib["Node"]
                self.assertTrue(node.startswith("/"), f"{path}: {key} node must be absolute: {node!r}")
                self.assertLess(len(node.encode("utf-8")), MAX_NODE_LEN)
                self.assertNotIn("/dev/stune", node, f"{path}: stale 4.19 stune path in {key}")
                self.assertNotIn(
                    "/proc/sys/kernel/sched_",
                    node,
                    f"{path}: stale 4.19 /proc/sys/kernel/sched_* path in {key}",
                )
        return seen

    def test_515_config_valid_and_verified_paths(self) -> None:
        cfg = self._validate_common(CONFIG_515, "5.15")
        self.assertEqual(cfg[(0x3, 0x0)].attrib.get("Node"), "/proc/sys/walt/sched_boost")
        self.assertEqual(cfg[(0x3, 0x1C)].attrib.get("Node"), "/dev/cpuctl/top-app/cpu.schedtune.boost")
        self.assertEqual(cfg[(0x3, 0x2B)].attrib.get("Node"), "/dev/cpuctl/top-app/cpu.uclamp.min")
        self.assertEqual(
            cfg[(0xB, 0x2)].attrib.get("Node"),
            "/proc/sys/walt/input_boost/input_boost_freq",
        )
        self.assertEqual(
            cfg[(0x6, 0x11)].attrib.get("Node"),
            "/sys/devices/system/cpu/bus_dcvs/LLCC/boost_freq",
        )
        self.assertEqual(
            cfg[(0xC, 0xF)].attrib.get("Node"),
            "/sys/devices/system/cpu/bus_dcvs/DDR/boost_freq",
        )
        self.assertEqual(
            cfg[(0xD, 0x16)].attrib.get("Node"),
            "/sys/devices/system/cpu/bus_dcvs/L3/boost_freq",
        )
        self.assertEqual(cfg[(0x2, 0x0)].attrib.get("Supported"), "no")
        self.assertEqual(cfg[(0x2, 0x1)].attrib.get("Supported"), "no")
        self.assertEqual(cfg[(0x3, 0x20)].attrib.get("Supported"), "no")
        self.assertEqual(cfg[(0x3, 0x34)].attrib.get("Supported"), "no")

    def test_618_config_valid_and_no_vendor_nodes(self) -> None:
        cfg = self._validate_common(CONFIG_618, "6.18")
        forbidden = (
            "/proc/sys/walt",
            "cpu_boost",
            "core_ctl",
            "bw_hwmon",
            "bus_dcvs",
            "lpm_levels",
            "msm_performance",
            "kgsl",
        )
        for key, elem in cfg.items():
            node = elem.attrib.get("Node", "")
            for tok in forbidden:
                self.assertNotIn(tok, node, f"6.18 {key} references downstream path {node!r}")

        self.assertEqual(cfg[(0x2, 0x0)].attrib.get("Supported"), "no")
        self.assertEqual(cfg[(0x2, 0x1)].attrib.get("Supported"), "no")
        self.assertEqual(
            cfg[(0x5, 0x12)].attrib.get("Node"),
            "/sys/devices/system/cpu/cpu0/cpufreq/schedutil/rate_limit_us",
        )
        self.assertEqual(cfg[(0x3, 0x2B)].attrib.get("Node"), "/dev/cpuctl/top-app/cpu.uclamp.min")
        self.assertEqual(cfg[(0x3, 0xF)].attrib.get("Node"), "/dev/cpuset/top-app/cpus")
        self.assertEqual(cfg[(0x4, 0x0)].attrib.get("Supported"), "no")
        self.assertEqual(cfg[(0x4, 0x1)].attrib.get("Supported"), "no")
        self.assertEqual(cfg[(0xB, 0x2)].attrib.get("Supported"), "no")

    def test_merged_multi_kernel_keys_are_unique(self) -> None:
        merged_keys: set[tuple[str, int, int]] = set()
        for path in (CONFIG_515, CONFIG_618):
            for elem in load_configs(path):
                key = (
                    elem.attrib["Kernel"],
                    int(elem.attrib["MajorValue"], 0),
                    int(elem.attrib["MinorValue"], 0),
                )
                self.assertNotIn(key, merged_keys, f"collision across kernels: {key}")
                merged_keys.add(key)
        self.assertGreater(len(merged_keys), 200)

    def test_merge_target_resource_configs_idempotent(self) -> None:
        from merge_perf_target_configs import merge_target_resource_configs

        stock_419 = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            "<ResourceConfigs><PerfResources>\n"
            '  <Config MajorValue="0x1" MinorValue="0x2" Node="/proc/sys/kernel/sched_busy_hyst_ns" />\n'
            '  <Config MajorValue="0xB" MinorValue="0x2" Node="/sys/devices/system/cpu/cpu_boost/input_boost_freq" />\n'
            "</PerfResources></ResourceConfigs>\n"
        )
        merged1 = merge_target_resource_configs(stock_419, [CONFIG_515, CONFIG_618])
        merged2 = merge_target_resource_configs(merged1, [CONFIG_515, CONFIG_618])
        self.assertEqual(merged1, merged2)
        root = ET.fromstring(merged1)
        elems = list(root.find("PerfResources"))
        kernels = {e.attrib.get("Kernel") for e in elems}
        self.assertEqual(kernels, {"4.19", "5.15", "6.18"})
        k419 = [e for e in elems if e.attrib.get("Kernel") == "4.19"]
        self.assertEqual(len(k419), 2)


if __name__ == "__main__":
    unittest.main()
