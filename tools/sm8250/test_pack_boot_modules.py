#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only tests for manifest-locked boot module staging."""

import copy
import hashlib
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import module_manifest
import pack_boot


class ModuleManifestPackingTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory(prefix="sm8250-module-pack-")
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        self.root = self.base / "lib" / "modules" / "5.15"
        self.root.mkdir(parents=True)
        self._write("alpha.ko", b"alpha", 0o644)
        self._write("beta.ko", b"beta", 0o750)
        self._write("fx3_override/legacy.ko", b"legacy", 0o644)
        self._write("modules.load", b"alpha.ko\nbeta.ko\n", 0o644)
        self._write("modules.dep", b"alpha.ko:\nbeta.ko: alpha.ko\n", 0o644)
        self._write("modules.alias", b"alias test alpha\n", 0o644)
        self._write("modules.options", b"option test=1\n", 0o664)
        self.image_sha256 = "a" * 64
        self.manifest = module_manifest.build_manifest(
            self.root,
            "findx3",
            "boot",
            source_id="findx3-r5",
            image_sha256=self.image_sha256,
        )
        self.manifest_path = self.base / "manifest.json"
        self.manifest_path.write_text(json.dumps(self.manifest), encoding="utf-8")
        self.archive = {
            "source_id": "findx3-r5",
            "sha256": self.image_sha256,
            "size": 123,
            "kernel_sha256": "b" * 64,
            "kernel_release": "5.15-test",
            "ko_count": 3,
            "modules_load_count": 2,
            "modules_dep_count": 2,
            "module_set": pack_boot.normalized_manifest_module_set(self.manifest["files"]),
        }

    def _write(self, relative: str, data: bytes, mode: int) -> None:
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(mode)

    def _resolve(self, manifest=None, archive=None):
        selected_manifest = manifest if manifest is not None else self.manifest
        selected_path = self.base / "selected-manifest.json"
        selected_path.write_text(json.dumps(selected_manifest), encoding="utf-8")
        with patch.object(pack_boot, "archive_for", return_value=archive or self.archive):
            return pack_boot.resolve_module_source(self.root, selected_path, "findx3")

    def test_target_lock_and_exact_control_file_order(self) -> None:
        source = self._resolve()
        self.assertEqual(source["validation"]["status"], "VERIFIED_WITH_BASELINE_FINDINGS")
        self.assertEqual(source["module_set"], self.archive["module_set"])
        self.assertEqual(source["contents"]["modules.load"], b"alpha.ko\nbeta.ko\n")
        self.assertEqual(source["contents"]["modules.dep"], b"alpha.ko:\nbeta.ko: alpha.ko\n")

        staged = pack_boot.make_module_cpio_entries(
            self.manifest["files"], source["contents"], first_ino=100
        )
        pack_boot.verify_module_cpio_entries(staged, self.manifest["files"], source["contents"])
        cpio = b"".join(pack_boot.build_cpio_record(name, fields, data) for name, fields, data in staged)
        trailer_fields = [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(pack_boot.TRAILER) + 1, 0]
        cpio += pack_boot.build_cpio_record(pack_boot.TRAILER, trailer_fields, b"")
        reread = pack_boot.parse_cpio(cpio)
        pack_boot.verify_module_cpio_entries(reread, self.manifest["files"], source["contents"])

        by_name = {name.decode(): (fields, data) for name, fields, data in reread}
        self.assertEqual(by_name["lib/modules/5.15/modules.load"][1], source["contents"]["modules.load"])
        self.assertEqual(by_name["lib/modules/5.15/fx3_override/legacy.ko"][1], b"legacy")
        self.assertEqual(by_name["lib/modules/5.15/beta.ko"][0][1] & 0o777, 0o750)
        self.assertEqual(by_name["lib/modules/5.15/modules.options"][0][1] & 0o777, 0o664)
        self.assertEqual(by_name["lib/modules/5.15/beta.ko"][0][2:4], [0, 0])

    def test_native_tree_requires_matching_kernel_and_current_board(self) -> None:
        kernel = b"Linux version 5.15.197-test (host)\0" + b"5.15.197-test SMP modversions aarch64\0"
        manifest = module_manifest.build_manifest(
            self.root, "findx3", "boot", source_id="native-findx3",
            image_sha256=hashlib.sha256(kernel).hexdigest(),
        )
        self.manifest_path.write_text(json.dumps(manifest))

        def resolve(image):
            return pack_boot.resolve_module_source(
                self.root, self.manifest_path, "findx3", native_kernel=image
            )

        with self.assertRaisesRegex(ValueError, "source_image_hash_mismatch"):
            resolve(kernel + b"changed")
        with patch("native_modules.validate_native_tree") as check:
            check.return_value = {"ok": False, "issues": ["board changed"]}
            with self.assertRaisesRegex(ValueError, "board changed"):
                resolve(kernel)
            check.return_value = {"ok": True, "kernel_vermagic_suffix": " SMP modversions other"}
            with self.assertRaisesRegex(ValueError, "vermagic"):
                resolve(kernel)
            check.return_value["kernel_vermagic_suffix"] = " SMP modversions aarch64"
            self.assertIsNone(resolve(kernel)["archive"])
            check.assert_called_with(
                self.root, "findx3", "5.15.197-test", feature_overrides=None
            )

            resolved = pack_boot.resolve_module_source(
                self.root,
                self.manifest_path,
                "findx3",
                native_kernel=kernel,
                feature_overrides={"OPLUS_FEATURE_HYBRIDSWAP": "yes"},
            )
            self.assertIsNone(resolved["archive"])
            check.assert_called_with(
                self.root,
                "findx3",
                "5.15.197-test",
                feature_overrides={"OPLUS_FEATURE_HYBRIDSWAP": "yes"},
            )

    def test_parse_feature_overrides_normalizes_and_validates(self) -> None:
        self.assertEqual(
            pack_boot.parse_feature_overrides(
                ["hybridswap=no", "OPLUS_FEATURE_HYBRIDSWAP=yes"]
            ),
            {"OPLUS_FEATURE_HYBRIDSWAP": "yes"},
        )
        with self.assertRaisesRegex(ValueError, "NAME=VALUE"):
            pack_boot.parse_feature_overrides(["hybridswap"])
        with self.assertRaisesRegex(ValueError, "non-empty"):
            pack_boot.parse_feature_overrides(["hybridswap="])

    def test_rejects_wrong_source_identity_or_normalized_digest(self) -> None:
        wrong_source = copy.deepcopy(self.manifest)
        wrong_source["source"]["id"] = "kebab-v61"
        with self.assertRaisesRegex(ValueError, "source ID"):
            self._resolve(wrong_source)

        wrong_archive = copy.deepcopy(self.archive)
        wrong_archive["module_set"]["sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "normalized module set"):
            self._resolve(archive=wrong_archive)

    def test_rejects_manifest_target_partition_and_image_hash_mismatch(self) -> None:
        wrong_target = copy.deepcopy(self.manifest)
        wrong_target["target"] = "kebab"
        with self.assertRaisesRegex(ValueError, "manifest validation failed"):
            self._resolve(wrong_target)

        wrong_partition = copy.deepcopy(self.manifest)
        wrong_partition["partition"] = "vendor"
        with self.assertRaisesRegex(ValueError, "manifest validation failed"):
            self._resolve(wrong_partition)

        wrong_hash = copy.deepcopy(self.manifest)
        wrong_hash["source"]["image_sha256"] = "c" * 64
        with self.assertRaisesRegex(ValueError, "manifest validation failed"):
            self._resolve(wrong_hash)

    def test_rejects_changed_missing_extra_or_symlink_inputs(self) -> None:
        (self.root / "alpha.ko").write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "manifest validation failed"):
            self._resolve()
        (self.root / "alpha.ko").write_bytes(b"alpha")

        (self.root / "extra.bin").write_bytes(b"residual")
        with self.assertRaisesRegex(ValueError, "manifest validation failed"):
            self._resolve()
        (self.root / "extra.bin").unlink()

        (self.root / "fx3_override/legacy.ko").unlink()
        with self.assertRaisesRegex(ValueError, "manifest validation failed"):
            self._resolve()
        (self.root / "fx3_override/legacy.ko").write_bytes(b"legacy")
        (self.root / "fx3_override/legacy.ko").chmod(0o644)

        (self.root / "link.ko").symlink_to(self.root / "alpha.ko")
        with self.assertRaisesRegex(ValueError, "manifest validation failed"):
            self._resolve()

    def test_manifest_set_serialization_is_path_sorted_and_mode_sensitive(self) -> None:
        files = [
            {"path": "z.ko", "sha256": "f" * 64, "mode": "0644"},
            {"path": "a.ko", "sha256": "e" * 64, "mode": "0750"},
        ]
        expected = hashlib.sha256(
            b"a.ko\x00" + b"e" * 64 + b"\x00" + b"0750\n"
            + b"z.ko\x00" + b"f" * 64 + b"\x00" + b"0644\n"
        ).hexdigest()
        self.assertEqual(pack_boot.normalized_manifest_module_set(files)["sha256"], expected)
        changed = copy.deepcopy(files)
        changed[1]["mode"] = "0755"
        self.assertNotEqual(
            pack_boot.normalized_manifest_module_set(changed)["sha256"], expected
        )


if __name__ == "__main__":
    unittest.main()
