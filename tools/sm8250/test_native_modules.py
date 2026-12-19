#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for the native SM8250 module selector and staging gate."""

from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import native_modules


class NativeModulesTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory(prefix="sm8250-native-modules-")
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        (self.base / "boards/common").mkdir(parents=True)
        (self.base / "boards/features/chg_2s_65w").mkdir(parents=True)
        (self.base / "boards/findx3").mkdir(parents=True)
        (self.base / "boards/common/modules.boot.common").write_text(
            "alpha.ko\nbeta.ko\n", encoding="utf-8"
        )
        (self.base / "boards/features/chg_2s_65w/modules.boot").write_text(
            "gamma.ko\n", encoding="utf-8"
        )
        (self.base / "boards/findx3/board.mk").write_text(
            "OPLUS_FEATURE_CHG_2S_65W ?= yes\n", encoding="utf-8"
        )
        self.artifacts = self.base / "artifacts"
        self.artifacts.mkdir()
        for name in ("alpha.ko", "beta.ko", "gamma.ko"):
            (self.artifacts / name).write_bytes(b"ELF test artifact " + name.encode())
        self.image = self.base / "Image"
        self.image.write_bytes(b"kernel image")

    @staticmethod
    def _metadata(path: Path) -> dict[str, str]:
        deps = {"alpha.ko": "", "beta.ko": "alpha", "gamma.ko": "beta"}
        return {
            "name": path.stem.replace("-", "_"),
            # Deliberately use an older release token.  CONFIG_MODVERSIONS
            # makes the suffix after the first space the loader comparison.
            "vermagic": "5.15.197-o-g5f6c469e916c-dirty SMP preempt mod_unload modversions aarch64",
            "depends": deps[path.name],
        }

    def test_stage_and_validate_feature_closure(self) -> None:
        root = self.base / "module-root"
        manifest = self.base / "manifest.json"
        with patch.object(native_modules, "_module_info", side_effect=self._metadata):
            result = native_modules.stage_native_modules(
                repository=self.base,
                target="findx3",
                artifact_dirs=[self.artifacts],
                module_root=root,
                kernel_release="5.15.197-o-g8d7cf4db3a07",
                kernel_image=self.image,
                manifest_path=manifest,
            )
        self.assertTrue(result["validation"]["ok"])
        self.assertEqual(
            (root / "modules.load").read_text(),
            "alpha.ko\nbeta.ko\ngamma.ko\n",
        )
        self.assertEqual(
            (root / "modules.dep").read_text(),
            "alpha.ko:\nbeta.ko: alpha.ko\ngamma.ko: beta.ko\n",
        )
        self.assertTrue(manifest.is_file())
        with patch.object(native_modules, "_module_info", side_effect=self._metadata):
            check = native_modules.validate_native_tree(
                root, "findx3", "5.15.197-o-g8d7cf4db3a07", repository=self.base
            )
        self.assertTrue(check["ok"])

    def test_rejects_dependency_inversion_and_missing_artifact(self) -> None:
        (self.base / "boards/common/modules.boot.common").write_text(
            "beta.ko\nalpha.ko\n", encoding="utf-8"
        )
        with self.assertRaisesRegex(ValueError, "load order"):
            with patch.object(native_modules, "_module_info", side_effect=self._metadata):
                native_modules.stage_native_modules(
                    repository=self.base, target="findx3", artifact_dirs=[self.artifacts],
                    module_root=self.base / "root", kernel_release="5.15.197-o-current",
                    kernel_image=self.image,
                )
        (self.artifacts / "alpha.ko").unlink()
        (self.base / "boards/common/modules.boot.common").write_text(
            "alpha.ko\nbeta.ko\n", encoding="utf-8"
        )
        with self.assertRaisesRegex(ValueError, "no built artifact"):
            with patch.object(native_modules, "_module_info", side_effect=self._metadata):
                native_modules.stage_native_modules(
                    repository=self.base, target="findx3", artifact_dirs=[self.artifacts],
                    module_root=self.base / "root2", kernel_release="5.15-o-current",
                    kernel_image=self.image,
                )

    def test_rejects_symlink_and_existing_manifest(self) -> None:
        root = self.base / "root"
        root.mkdir()
        (root / "rogue.ko").symlink_to(self.artifacts / "alpha.ko")
        with patch.object(native_modules, "_module_info", side_effect=self._metadata):
            report = native_modules.validate_native_tree(
                root, "findx3", "5.15-current", repository=self.base
            )
        self.assertFalse(report["ok"])
        manifest = self.base / "manifest.json"
        manifest.write_text("existing", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "already exists"):
            with patch.object(native_modules, "_module_info", side_effect=self._metadata):
                native_modules.stage_native_modules(
                    repository=self.base, target="findx3", artifact_dirs=[self.artifacts],
                    module_root=self.base / "new-root", kernel_release="5.15-o-current",
                    kernel_image=self.image, manifest_path=manifest,
                )


if __name__ == "__main__":
    unittest.main()
