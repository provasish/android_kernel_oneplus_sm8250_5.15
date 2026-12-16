#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only unit tests for SM8250 4.19 -> 5.15 DT migration rules."""

import unittest

import dt_migrate


def _build_minimal_dts() -> str:
    cpu_blocks = "\n".join(
        f'\t\t{c} {{\n\t\t\tenable-method = "psci";\n\t\t\tphandle = <0x{0x10 + i:x}>;\n\t\t}};'
        for i, c in enumerate(dt_migrate.PSCI_CPUIDLE_CPUS)
    )
    return (
        "/dts-v1/;\n\n/ {\n"
        "\treserved-memory {\n"
        "\t\tlinux,cma {\n\t\t\tphandle = <0x05>;\n\t\t};\n"
        "\t};\n"
        "\tsoc {\n"
        '\t\tdma_dev {\n\t\t\tcompatible = "qcom,iommu-dma";\n\t\t\tmemory-region = <0x05>;\n\t\t};\n'
        "\t};\n"
        f"\tcpus {{\n{cpu_blocks}\n\t}};\n"
        '\tpsci {\n\t\tcompatible = "arm,psci-1.0";\n\t\tmethod = "smc";\n\t};\n'
        "};\n"
    )


class PsciCpuidleMigrationTests(unittest.TestCase):
    def test_inject_psci_cpuidle_builds_hierarchy_and_passes_gate(self) -> None:
        root = dt_migrate.parse_dts(_build_minimal_dts())
        alloc = dt_migrate.PhandleAllocator(dt_migrate.collect_phandles(root))
        info = dt_migrate.inject_psci_cpuidle(root, alloc)
        self.assertTrue(info["enabled"])
        self.assertEqual(info["apss_off_param"], "0x4100c244")

        idle = root.get("/idle-states")
        psci = root.get("/psci")
        self.assertEqual(idle.props["entry-method"], '"psci"')
        cluster_pd_ph = psci.children["cluster-pd"].props["phandle"]
        silver_ph = idle.children["silver-c4"].props["phandle"]
        gold_ph = idle.children["gold-c4"].props["phandle"]

        for idx, cname in enumerate(dt_migrate.PSCI_CPUIDLE_CPUS):
            cnode = root.get(f"/cpus/{cname}")
            self.assertEqual(cnode.props["cpu-idle-states"], silver_ph if idx < 4 else gold_ph)
            self.assertEqual(cnode.props["power-domain-names"], '"psci"')
            pd = psci.children[f"cpu-pd{idx}"]
            self.assertEqual(cnode.props["power-domains"], pd.props["phandle"])
            self.assertEqual(pd.props["power-domains"], cluster_pd_ph)

        reparsed = dt_migrate.parse_dts(dt_migrate.serialize_dts(root))
        dt_migrate.gate_migrated_dt(reparsed, expect_psci_cpuidle=True)

    def test_custom_apss_param_and_duplicate_rejection(self) -> None:
        root = dt_migrate.parse_dts(_build_minimal_dts())
        alloc = dt_migrate.PhandleAllocator(dt_migrate.collect_phandles(root))
        info = dt_migrate.inject_psci_cpuidle(root, alloc, apss_off_param=0x41000044)
        self.assertEqual(info["apss_off_param"], "0x41000044")
        self.assertEqual(
            root.get("/idle-states/cluster-e3").props["arm,psci-suspend-param"],
            "<0x41000044>",
        )
        with self.assertRaisesRegex(ValueError, "already contains /idle-states"):
            dt_migrate.inject_psci_cpuidle(root, alloc)

    def test_rejects_missing_psci_or_out_of_range_param(self) -> None:
        root = dt_migrate.parse_dts("/dts-v1/;\n/ {\n\tcpus {\n\t};\n};\n")
        alloc = dt_migrate.PhandleAllocator(set())
        with self.assertRaisesRegex(ValueError, "missing /psci"):
            dt_migrate.inject_psci_cpuidle(root, alloc)
        with self.assertRaisesRegex(ValueError, "u32 range"):
            dt_migrate.inject_psci_cpuidle(root, alloc, apss_off_param=0x1_0000_0000)


if __name__ == "__main__":
    unittest.main()
