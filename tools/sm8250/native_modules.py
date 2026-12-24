#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Select and stage a native SM8250 first-stage module closure.

This tool is deliberately independent from the historical donor/archive path.
It consumes already-built ``.ko`` artifacts, expands the board lists, checks
the module metadata and dependency closure, and writes a reproducible
``lib/modules/5.15`` tree.  It never builds or signs modules.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import stat
import struct
import sys
from typing import Any

import module_manifest

from module_provenance import parse_elf64_modinfo


SCHEMA = "sm8250.native-module-manifest"
VERSION = 1
TARGETS = tuple(sorted(module_manifest.TARGETS))


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _normal_name(value: str) -> str:
    """Return kmod's module-name spelling for a .ko filename or dependency."""
    return Path(value).name.removesuffix(".ko").replace("-", "_")


def _module_info(path: Path) -> dict[str, str]:
    """Read the metadata needed for staging without trusting the filename."""
    data = path.read_bytes()
    if data[:6] != b"\x7fELF\x02\x01" or data[16:20] != b"\x01\x00\xb7\x00":
        raise ValueError(f"expected an AArch64 ELF64 relocatable module: {path}")
    try:
        values = parse_elf64_modinfo(data)
    except struct.error as error:
        raise ValueError(f"malformed ELF metadata: {path}") from error
    if not values.get("name") or not values.get("vermagic") or "depends" not in values:
        raise ValueError(f"missing module name, vermagic or depends: {path}")
    return values


def _dependencies(info: dict[str, str]) -> list[str]:
    raw = info.get("depends", "").strip()
    if not raw:
        return []
    result: list[str] = []
    for item in raw.split(","):
        item = item.strip()
        if item:
            result.append(item + ".ko" if not item.endswith(".ko") else item)
    return result


def _read_kernel_release(kernel_out: Path | None, explicit: str | None) -> str:
    if explicit:
        return explicit.split()[0]
    if kernel_out is None:
        raise ValueError("--kernel-release or --kernel-out is required")
    metadata = kernel_out / "build-metadata.txt"
    if metadata.is_file():
        for line in metadata.read_text(encoding="utf-8").splitlines():
            if line.startswith("kernel_release="):
                return line.split("=", 1)[1].strip().split()[0]
    release = kernel_out / "include" / "config" / "kernel.release"
    if release.is_file():
        return release.read_text(encoding="utf-8").strip().split()[0]
    raise ValueError(f"kernel release is missing under {kernel_out}")


def _collect_artifacts(artifact_dirs: list[Path]) -> dict[str, Path]:
    found: dict[str, Path] = {}
    for base in artifact_dirs:
        if base.is_symlink() or not base.exists():
            raise ValueError(f"artifact path is missing or a symlink: {base}")
        if base.is_file():
            if base.suffix != ".ko":
                raise ValueError(f"artifact file is not a .ko: {base}")
            paths = [base]
        elif base.is_dir():
            paths = sorted(path for path in base.rglob("*.ko") if path.is_file())
        else:
            raise ValueError(f"artifact path is not a regular file or directory: {base}")
        for path in paths:
            if path.is_symlink():
                raise ValueError(f"symlink artifact: {path}")
            name = path.name
            if name in found:
                raise ValueError(f"duplicate .ko artifact {name}: {found[name]} and {path}")
            found[name] = path
    if not found:
        raise ValueError("no .ko artifacts were found")
    return found


def _magic_check(
    metadata: dict[str, dict[str, str]],
    kernel_release: str,
    expected_suffix: str | None = None,
) -> tuple[str | None, list[dict[str, Any]]]:
    """Apply kernel/module.c's vermagic rule, including CONFIG_MODVERSIONS.

    When CRCs are present, the kernel intentionally ignores the first token of
    vermagic and compares the suffix after the first space.  This allows a
    historical release suffix to be used when the ABI is separately checked by
    vmlinux.symvers.  We still require every selected module to share the same
    suffix and reject modules without a usable magic string.
    """
    issues: list[dict[str, Any]] = []
    suffixes: set[str] = set()
    for name, info in metadata.items():
        magic = info.get("vermagic", "").strip()
        if " " not in magic:
            issues.append({"code": "missing_vermagic", "module": name})
            continue
        release, suffix = magic.split(" ", 1)
        suffix = " " + suffix
        if "modversions" in suffix.split():
            suffixes.add(suffix)
            if expected_suffix is not None and suffix != expected_suffix:
                issues.append({"code": "vermagic_suffix_mismatch", "module": name,
                               "expected": expected_suffix, "actual": suffix})
        elif release != kernel_release:
            issues.append({"code": "vermagic_release_mismatch", "module": name,
                           "expected": kernel_release, "actual": release})
        else:
            issues.append({"code": "missing_modversions", "module": name})
    if len(suffixes) > 1:
        issues.append({"code": "inconsistent_vermagic_suffix", "suffixes": sorted(suffixes)})
    return next(iter(suffixes), None), issues


def validate_native_tree(
    root: Path,
    target: str,
    kernel_release: str,
    *,
    repository: Path | None = None,
    feature_overrides: dict[str, str] | None = None,
    expected_vermagic_suffix: str | None = None,
) -> dict[str, Any]:
    """Validate a staged native tree against the current board and .ko metadata.

    ``root`` is the ``lib/modules/5.15`` directory itself.  The returned
    report is JSON-serializable and uses ``ok`` instead of raising for failures,
    so callers can include its evidence in their packaging report.
    """
    root = Path(root)
    repository = repository or Path(__file__).resolve().parents[2]
    issues: list[dict[str, Any]] = []
    try:
        overrides = {
            (key if key.startswith("OPLUS_FEATURE_") else "OPLUS_FEATURE_" + key.upper()): value
            for key, value in (feature_overrides or {}).items()
        }
        resolution = module_manifest.resolve_board_modules(
            repository, target, "boot", feature_overrides=overrides
        )
        issues.extend(resolution["issues"])
    except (OSError, ValueError) as error:
        return {"schema": SCHEMA, "version": VERSION, "ok": False,
                "target": target, "kernel_release": kernel_release,
                "issues": [{"code": "board_resolution_failed", "message": str(error)}]}
    selected = resolution.get("modules", [])
    if len(selected) != len(set(selected)):
        issues.append({"code": "duplicate_board_module", "modules": selected})
    if root.is_symlink() or not root.is_dir():
        issues.append({"code": "module_root_missing", "path": str(root)})
        return {"schema": SCHEMA, "version": VERSION, "ok": False,
                "target": target, "kernel_release": kernel_release,
                "issues": issues, "board": resolution}

    all_paths = list(root.rglob("*"))
    for path in all_paths:
        if path.is_symlink():
            issues.append({"code": "symlink_not_supported", "path": path.relative_to(root).as_posix()})
    allowed = set(selected) | {"modules.load", "modules.dep"}
    for path in all_paths:
        if path.is_file() and path.relative_to(root).as_posix() not in allowed:
            issues.append({"code": "unexpected_native_tree_file",
                           "path": path.relative_to(root).as_posix()})
    module_paths = {
        path.name: path for path in root.glob("*.ko")
        if path.is_file() and not path.is_symlink()
    }
    missing = sorted(set(selected) - set(module_paths))
    extra = sorted(set(module_paths) - set(selected))
    if missing:
        issues.append({"code": "selected_module_missing", "modules": missing})
    if extra:
        issues.append({"code": "unselected_module_present", "modules": extra})

    metadata: dict[str, dict[str, str]] = {}
    for name in selected:
        path = module_paths.get(name)
        if path is None:
            continue
        try:
            metadata[name] = _module_info(path)
            if _normal_name(metadata[name].get("name", "")) != _normal_name(name):
                issues.append({"code": "module_name_mismatch", "file": name,
                               "metadata_name": metadata[name].get("name", "")})
        except (OSError, ValueError) as error:
            issues.append({"code": "module_metadata_failed", "module": name,
                           "message": str(error)})
    magic_suffix, magic_issues = _magic_check(
        metadata, str(kernel_release).split()[0], expected_vermagic_suffix
    )
    issues.extend(magic_issues)

    load_path = root / "modules.load"
    dep_path = root / "modules.dep"
    if not load_path.is_file() or not dep_path.is_file():
        issues.append({"code": "control_file_missing"})
        return {"schema": SCHEMA, "version": VERSION, "ok": not issues,
                "target": target, "kernel_release": kernel_release,
                "kernel_vermagic_suffix": magic_suffix, "board": resolution,
                "issues": issues}
    load = module_manifest.parse_modules_load(load_path.read_bytes())
    dep = module_manifest.parse_modules_dep(dep_path.read_bytes())
    issues.extend(load["issues"])
    issues.extend(dep["issues"])
    if load["items"] != selected:
        issues.append({"code": "modules_load_order_mismatch", "expected": selected,
                       "actual": load["items"]})
    selected_set = set(selected)
    dep_map = {row["module"]: row["depends"] for row in dep["entries"]}
    if set(dep_map) != selected_set:
        issues.append({"code": "modules_dep_module_set_mismatch",
                       "missing": sorted(selected_set - set(dep_map)),
                       "extra": sorted(set(dep_map) - selected_set)})
    indexes = {name: index for index, name in enumerate(load["items"])}
    for name, info in metadata.items():
        expected = [_canonical_dep(dep_name, module_paths) for dep_name in _dependencies(info)]
        actual = dep_map.get(name, [])
        if expected != actual:
            issues.append({"code": "modules_dep_metadata_mismatch", "module": name,
                           "expected": expected, "actual": actual})
        for dependency in actual:
            if dependency not in selected_set:
                issues.append({"code": "dependency_closure_missing", "module": name,
                               "dependency": dependency})
            elif indexes.get(dependency, -1) > indexes.get(name, -1):
                issues.append({"code": "load_order_dependency_inversion", "module": name,
                               "dependency": dependency})

    return {
        "schema": SCHEMA,
        "version": VERSION,
        "ok": not issues,
        "target": target,
        "kernel_release": str(kernel_release).split()[0],
        "kernel_vermagic_suffix": magic_suffix,
        "board": resolution,
        "modules": [{"path": name, "vermagic": metadata[name].get("vermagic", ""),
                     "depends": _dependencies(metadata[name])}
                    for name in selected if name in metadata],
        "issues": issues,
    }


def _canonical_dep(value: str, module_paths: dict[str, Path]) -> str:
    normalized = _normal_name(value)
    candidates = [name for name in module_paths if _normal_name(name) == normalized]
    if len(candidates) == 1:
        return candidates[0]
    return value if value.endswith(".ko") else value + ".ko"


def stage_native_modules(
    *,
    repository: Path,
    target: str,
    artifact_dirs: list[Path],
    module_root: Path,
    kernel_release: str,
    kernel_image: Path,
    manifest_path: Path | None = None,
    feature_overrides: dict[str, str] | None = None,
) -> dict[str, Any]:
    """Stage selected artifacts and return a standard module_manifest lock."""
    if manifest_path is not None:
        if manifest_path.exists() or manifest_path.is_symlink():
            raise ValueError(f"manifest output already exists: {manifest_path}")
        if manifest_path.resolve().is_relative_to(module_root.resolve()):
            raise ValueError("manifest must be outside module root")
    if module_root.exists() or module_root.is_symlink():
        if module_root.is_symlink() or not module_root.is_dir() or any(module_root.iterdir()):
            raise ValueError(f"module root must be a new empty directory: {module_root}")
    module_root.mkdir(parents=True, exist_ok=True)
    artifacts = _collect_artifacts(artifact_dirs)
    resolution = module_manifest.resolve_board_modules(
        repository, target, "boot", feature_overrides=feature_overrides or {}
    )
    if resolution["issues"]:
        raise ValueError("invalid board module selection: " + json.dumps(resolution["issues"], sort_keys=True))
    selected = resolution["modules"]
    if len(selected) != len(set(selected)):
        raise ValueError("duplicate board module selection")
    missing = sorted(set(selected) - set(artifacts))
    if missing:
        raise ValueError("selected modules have no built artifact: " + ", ".join(missing))
    selected_artifacts = {name: artifacts[name] for name in selected}
    metadata: dict[str, dict[str, str]] = {}
    for name, path in selected_artifacts.items():
        metadata[name] = _module_info(path)
    release = str(kernel_release).split()[0]
    suffix, magic_issues = _magic_check(metadata, release)
    if magic_issues:
        raise ValueError("invalid module vermagic: " + json.dumps(magic_issues, sort_keys=True))

    indexes = {name: index for index, name in enumerate(selected)}
    dep_rows: list[tuple[str, list[str]]] = []
    for name in selected:
        dependencies = [_canonical_dep(dep, selected_artifacts) for dep in _dependencies(metadata[name])]
        missing_dep = [dep for dep in dependencies if dep not in selected_artifacts]
        if missing_dep:
            raise ValueError(f"dependency closure missing for {name}: {', '.join(missing_dep)}")
        inverted = [dep for dep in dependencies if indexes[dep] > indexes[name]]
        if inverted:
            raise ValueError(f"board load order places dependencies after {name}: {', '.join(inverted)}")
        dep_rows.append((name, dependencies))
    # Copy only the selected .ko files.  The control files are generated below
    # from the same metadata used by validate_native_tree().
    for name, source in selected_artifacts.items():
        destination = module_root / name
        shutil.copyfile(source, destination)
        destination.chmod(stat.S_IMODE(source.stat().st_mode) or 0o644)
    (module_root / "modules.load").write_text("".join(name + "\n" for name in selected), encoding="utf-8")
    (module_root / "modules.dep").write_text(
        "".join(name + ":" + (" " + " ".join(deps) if deps else "") + "\n"
                for name, deps in dep_rows),
        encoding="utf-8",
    )
    for name in ("modules.load", "modules.dep"):
        (module_root / name).chmod(0o644)
    report = validate_native_tree(
        module_root, target, release, repository=repository,
        feature_overrides=feature_overrides,
    )
    if not report["ok"]:
        raise ValueError("staged native tree failed validation: " + json.dumps(report["issues"], sort_keys=True))
    digest = _sha256(kernel_image)
    manifest = module_manifest.build_manifest(
        module_root,
        target,
        "boot",
        source_id=f"native-{target}",
        image_sha256=digest,
    )
    if any(row.get("severity") == "error" for row in manifest["findings"]):
        raise ValueError("generated module manifest has errors")
    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        with manifest_path.open("x", encoding="utf-8") as stream:
            json.dump(manifest, stream, indent=2, sort_keys=True)
            stream.write("\n")
    return {"manifest": manifest, "validation": report, "kernel_image_sha256": digest,
            "selected_artifacts": {name: str(path) for name, path in selected_artifacts.items()},
            "kernel_vermagic_suffix": suffix}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    stage = sub.add_parser("stage", help="stage a native boot module tree")
    stage.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
    stage.add_argument("--target", choices=TARGETS, required=True)
    stage.add_argument("--artifact-dir", action="append", type=Path, default=[])
    stage.add_argument("--artifact", action="append", type=Path, default=[],
                       help="one .ko artifact file, useful for a module absent from a bulk directory")
    stage.add_argument("--module-root", type=Path, required=True)
    stage.add_argument("--kernel-out", type=Path)
    stage.add_argument("--kernel-release")
    stage.add_argument("--kernel-image", type=Path)
    stage.add_argument("--manifest", type=Path, required=True)
    stage.add_argument("--feature", action="append", default=[], metavar="NAME=VALUE",
                       help="override board feature toggle (e.g. hybridswap=yes)")
    args = parser.parse_args(argv)
    if args.command == "stage":
        try:
            feature_overrides: dict[str, str] = {}
            for pair in args.feature:
                if "=" not in pair:
                    raise ValueError("--feature must use NAME=VALUE")
                key, value = pair.split("=", 1)
                if not key.startswith("OPLUS_FEATURE_"):
                    key = "OPLUS_FEATURE_" + key.upper()
                feature_overrides[key] = value
            release = _read_kernel_release(args.kernel_out, args.kernel_release)
            image = args.kernel_image or (
                args.kernel_out / "arch" / "arm64" / "boot" / "Image"
                if args.kernel_out else None
            )
            if image is None or image.is_symlink() or not image.is_file():
                raise ValueError("--kernel-image or --kernel-out/arch/arm64/boot/Image is required")
            artifact_paths = list(args.artifact_dir) + list(args.artifact)
            if not artifact_paths:
                raise ValueError("at least one --artifact-dir or --artifact is required")
            result = stage_native_modules(
                repository=args.repo.resolve(), target=args.target,
                artifact_dirs=artifact_paths,
                module_root=args.module_root, kernel_release=release,
                kernel_image=image.resolve(), manifest_path=args.manifest,
                feature_overrides=feature_overrides or None,
            )
            print(json.dumps({"target": args.target, "module_root": str(args.module_root),
                              "manifest": str(args.manifest) if args.manifest else None,
                              "kernel_image_sha256": result["kernel_image_sha256"],
                              "module_count": len(result["validation"]["modules"])}, indent=2))
            return 0
        except (OSError, ValueError) as error:
            print(f"native_modules: {error}", file=sys.stderr)
            return 2
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
