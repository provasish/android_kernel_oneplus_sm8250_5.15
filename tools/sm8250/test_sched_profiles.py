#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for multi-kernel SM8250 vendor cgroups.json & task_profiles.json."""

import json
from pathlib import Path
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
VENDOR_ETC = REPO_ROOT / "boards/common/vendor/etc"
CGROUPS_PATH = VENDOR_ETC / "cgroups.json"
TASK_PROFILES_PATH = VENDOR_ETC / "task_profiles.json"

EXPECTED_CPU_JOIN_PROFILES = {
    "HighEnergySaving": "background",
    "NormalPerformance": "system",
    "HighPerformance": "foreground",
    "MaxPerformance": "top-app",
    "RealtimePerformance": "rt",
    "CameraServicePerformance": "camera-daemon",
    "NNApiHALPerformance": "nnapi-hal",
}

EXPECTED_UCLAMP_POLICY_PROFILES = {
    "CpuPolicySpread": "1",
    "CpuPolicyPack": "0",
}

# Defined by /system/etc/task_profiles.json (loaded before /vendor/etc/task_profiles.json).
SYSTEM_DEFINED_CPU_ATTRIBUTES = {
    "UClampMin",
    "UClampMax",
    "UClampLatencySensitive",
    "Shares",
}


class SchedProfilesTests(unittest.TestCase):
    def setUp(self) -> None:
        self.cgroups = json.loads(CGROUPS_PATH.read_text(encoding="utf-8"))
        self.profiles = json.loads(TASK_PROFILES_PATH.read_text(encoding="utf-8"))

    def test_cgroups_json_schema_and_optional_schedtune(self) -> None:
        self.assertIn("Cgroups", self.cgroups)
        entries = self.cgroups["Cgroups"]
        self.assertIsInstance(entries, list)
        self.assertGreaterEqual(len(entries), 1)

        by_controller = {}
        for entry in entries:
            for key in ("Controller", "Path", "Mode", "UID", "GID"):
                self.assertIn(key, entry)
                self.assertIsInstance(entry[key], str)
                self.assertTrue(entry[key])
            controller = entry["Controller"]
            self.assertNotIn(controller, by_controller)
            by_controller[controller] = entry

        # Kept with Optional: true (JSON bool) so 4.19 still mounts /dev/stune,
        # 5.15/6.18 skip mounting cleanly, and system AudioAppPerformance does
        # not emit load-time "controller schedtune is not found" warnings.
        self.assertIn("schedtune", by_controller)
        stune = by_controller["schedtune"]
        self.assertEqual(stune["Path"], "/dev/stune")
        self.assertIs(stune.get("Optional"), True)

    def test_attributes_preserve_stune_without_clobbering_system_uclamp(self) -> None:
        attrs = self.profiles.get("Attributes")
        self.assertIsInstance(attrs, list)

        by_name = {}
        for attr in attrs:
            for key in ("Name", "Controller", "File"):
                self.assertIn(key, attr)
                self.assertIsInstance(attr[key], str)
                self.assertTrue(attr[key])
            name = attr["Name"]
            self.assertNotIn(name, by_name)
            self.assertNotIn(name, SYSTEM_DEFINED_CPU_ATTRIBUTES)
            by_name[name] = attr

        self.assertEqual(
            by_name["STuneBoost"],
            {
                "Name": "STuneBoost",
                "Controller": "schedtune",
                "File": "schedtune.boost",
            },
        )
        self.assertEqual(
            by_name["STunePreferIdle"],
            {
                "Name": "STunePreferIdle",
                "Controller": "schedtune",
                "File": "schedtune.prefer_idle",
            },
        )

    def test_profiles_route_to_cpu_and_uclamp_without_schedtune_actions(self) -> None:
        profile_list = self.profiles.get("Profiles")
        self.assertIsInstance(profile_list, list)

        vendor_attr_names = {a["Name"] for a in self.profiles.get("Attributes", [])}
        valid_attr_names = vendor_attr_names | SYSTEM_DEFINED_CPU_ATTRIBUTES
        stune_attr_names = {
            a["Name"]
            for a in self.profiles.get("Attributes", [])
            if a.get("Controller") == "schedtune"
        }

        by_name = {}
        for profile in profile_list:
            name = profile["Name"]
            self.assertNotIn(name, by_name)
            actions = profile["Actions"]
            self.assertIsInstance(actions, list)
            self.assertGreaterEqual(len(actions), 1)
            for action in actions:
                action_name = action["Name"]
                params = action["Params"]
                if action_name == "JoinCgroup":
                    # libprocessgroup ignores Optional on JoinCgroup and ignores
                    # mounted/Optional in CgroupMap::FindController, so schedtune
                    # JoinCgroup actions unconditionally trigger ENOENT on 5.15/6.18.
                    self.assertNotEqual(params.get("Controller"), "schedtune")
                elif action_name == "SetAttribute":
                    attr_name = params.get("Name")
                    self.assertIn(attr_name, valid_attr_names)
                    # init.rc creates dummy tmpfs /dev/stune/*/schedtune.* files,
                    # so STune* writes in shared profiles are dead no-ops on 5.15/6.18.
                    self.assertNotIn(attr_name, stune_attr_names)
                    if "Optional" in params:
                        # libprocessgroup checks asString() == "true" via strcmp.
                        self.assertIn(params["Optional"], ("true", "false"))
            by_name[name] = actions

        for name, expected_path in EXPECTED_CPU_JOIN_PROFILES.items():
            self.assertIn(name, by_name)
            self.assertEqual(
                by_name[name],
                [
                    {
                        "Name": "JoinCgroup",
                        "Params": {
                            "Controller": "cpu",
                            "Path": expected_path,
                        },
                    }
                ],
            )

        for name, expected_value in EXPECTED_UCLAMP_POLICY_PROFILES.items():
            self.assertIn(name, by_name)
            self.assertEqual(
                by_name[name],
                [
                    {
                        "Name": "SetAttribute",
                        "Params": {
                            "Name": "UClampLatencySensitive",
                            "Value": expected_value,
                            "Optional": "true",
                        },
                    }
                ],
            )

    def test_no_unexpected_profile_overrides(self) -> None:
        names = {p["Name"] for p in self.profiles["Profiles"]}
        expected = set(EXPECTED_CPU_JOIN_PROFILES) | set(EXPECTED_UCLAMP_POLICY_PROFILES)
        self.assertEqual(names, expected)


if __name__ == "__main__":
    unittest.main()
