#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract a target-pinned boot module tree and its local JSON lock."""

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import sys
import tempfile
import zlib

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
from boot_v2 import parse_pinned_legacy_donor  # noqa: E402
from module_manifest import build_manifest, validate_manifest  # noqa: E402
from pack_boot import (  # noqa: E402
    align,
    decompress_ramdisk,
    normalized_manifest_module_set,
    parse_cpio,
)
from target_identity import validate_packaging_donor  # noqa: E402

MODULE_ROOT = "lib/modules/5.15"
MODULE_PREFIX = MODULE_ROOT + "/"
TRAILER = b"TRAILER!!!"


def _issue(message):
    raise ValueError(message)


def _entry_path(raw_name, mode):
    if b"\x00" in raw_name:
        _issue("CPIO entry name contains NUL")
    try:
        name = raw_name.decode("utf-8")
    except UnicodeDecodeError as error:
        raise ValueError("CPIO entry name is not UTF-8") from error
    if name.startswith("./"):
        name = name[2:]
    if name == "." and stat.S_ISDIR(mode):
        return name
    if name.endswith("/") and stat.S_ISDIR(mode):
        name = name[:-1]
    if not name or name.startswith("/") or "\\" in name:
        _issue("CPIO entry has an absolute or empty path")
    if any(part in ("", ".", "..") for part in name.split("/")):
        _issue("CPIO entry has an unsafe path: {}".format(name))
    return name


def _check_cpio_end(blob, entries):
    """Require parse_cpio's entries to end at a valid trailer record."""
    offset = 0
    for name, fields, data in entries:
        if offset + 110 > len(blob) or blob[offset:offset + 6] not in (b"070701", b"070702"):
            _issue("truncated or malformed CPIO entry")
        found = [int(blob[offset + 6 + i * 8:offset + 14 + i * 8], 16) for i in range(13)]
        if found != fields or fields[11] < 1:
            _issue("CPIO parser result does not match its header")
        name_start = offset + 110
        name_end = name_start + fields[11]
        data_start = align(name_end, 4)
        data_end = data_start + fields[6]
        record_end = align(data_end, 4)
        if record_end > len(blob) or blob[name_end - 1:name_end] != b"\x00":
            _issue("truncated CPIO name or file payload")
        if any(blob[name_end:data_start]) or any(blob[data_end:record_end]):
            _issue("nonzero CPIO record padding")
        if blob[name_start:name_end - 1] != name or blob[data_start:data_end] != data:
            _issue("CPIO parser result does not match entry bytes")
        if blob[offset:offset + 6] == b"070702" and sum(data) & 0xFFFFFFFF != fields[12]:
            _issue("CPIO CRC mismatch")
        offset = record_end

    if offset + 110 > len(blob) or blob[offset:offset + 6] not in (b"070701", b"070702"):
        _issue("CPIO trailer is missing")
    fields = [int(blob[offset + 6 + i * 8:offset + 14 + i * 8], 16) for i in range(13)]
    name_start = offset + 110
    name_end = name_start + fields[11]
    data_start = align(name_end, 4)
    if (blob[name_start:name_end - 1] != TRAILER or fields[6] != 0
            or blob[name_end - 1:name_end] != b"\x00" or align(data_start, 4) > len(blob)):
        _issue("invalid CPIO trailer")
    if any(blob[name_end:data_start]):
        _issue("nonzero CPIO trailer padding")
    if any(blob[align(data_start, 4):]):
        _issue("unexpected bytes follow the CPIO trailer")


def _collect_module_files(entries):
    seen = set()
    files = []
    directories = {}
    for raw_name, fields, data in entries:
        mode = fields[1]
        path = _entry_path(raw_name, mode)
        if path in seen:
            _issue("duplicate CPIO path: {}".format(path))
        seen.add(path)
        if path != MODULE_ROOT and not path.startswith(MODULE_PREFIX):
            continue
        if stat.S_ISREG(mode):
            if fields[4] != 1:
                _issue("hard-linked module files are unsupported: {}".format(path))
            relative = path[len(MODULE_PREFIX):] if path.startswith(MODULE_PREFIX) else ""
            if not relative:
                _issue("module root is not a regular-file path")
            files.append({"path": relative, "data": data, "mode": stat.S_IMODE(mode)})
        elif stat.S_ISDIR(mode):
            if path != MODULE_ROOT and not path.startswith(MODULE_PREFIX):
                _issue("unexpected directory under module root: {}".format(path))
            directories[path] = stat.S_IMODE(mode)
        else:
            _issue("non-regular module-tree CPIO entry: {}".format(path))

    if MODULE_ROOT not in directories:
        _issue("archive has no lib/modules/5.15 directory")
    if not files:
        _issue("archive contains no regular files under lib/modules/5.15")
    expected_dirs = {MODULE_ROOT}
    for row in files:
        parent = PurePosixPath(row["path"]).parent
        while str(parent) != ".":
            expected_dirs.add(MODULE_ROOT + "/" + parent.as_posix())
            parent = parent.parent
    unexpected_dirs = sorted(set(directories) - expected_dirs)
    if unexpected_dirs:
        _issue("empty or unreferenced module-tree directories: {}".format(unexpected_dirs))
    return files, directories


def _write_module_root(root, files, directories):
    root.mkdir(mode=0o755)
    for row in files:
        relative = PurePosixPath(row["path"])
        destination = root.joinpath(*relative.parts)
        destination.parent.mkdir(parents=True, exist_ok=True, mode=0o755)
        with destination.open("xb") as stream:
            stream.write(row["data"])
        os.chmod(destination, row["mode"])
    for source_path, mode in sorted(directories.items(), key=lambda item: item[0].count("/"), reverse=True):
        relative = source_path[len(MODULE_PREFIX):] if source_path.startswith(MODULE_PREFIX) else ""
        destination = root.joinpath(*PurePosixPath(relative).parts) if relative else root
        os.chmod(destination, mode)


def _check_profile(target, archive, files, manifest, module_root):
    expected_set = archive["module_set"]
    actual_set = normalized_manifest_module_set([
        {
            "path": row["path"],
            "mode": format(row["mode"], "04o"),
            "sha256": hashlib.sha256(row["data"]).hexdigest(),
        }
        for row in files
    ])
    if actual_set != {key: expected_set[key] for key in ("regular_file_count", "sha256")}:
        _issue("normalized CPIO module set differs from the target profile")

    ko_count = sum(row["path"].endswith(".ko") for row in files)
    if ko_count != archive["ko_count"]:
        _issue("module .ko count differs from the target profile")
    if manifest["counts"]["files"] != expected_set["regular_file_count"]:
        _issue("extracted file count differs from the target profile")
    if manifest["counts"]["load_order"] != archive["modules_load_count"]:
        _issue("modules.load count differs from the target profile")
    if manifest["counts"]["dependency_rows"] != archive["modules_dep_count"]:
        _issue("modules.dep count differs from the target profile")

    expected = {
        row["path"]: (row["mode"], hashlib.sha256(row["data"]).hexdigest())
        for row in files
    }
    observed = {
        row["path"]: (int(row["mode"], 8), row["sha256"])
        for row in manifest["files"]
    }
    if observed != expected:
        _issue("extracted module-root files differ from CPIO source entries")
    result = validate_manifest(
        module_root,
        manifest,
        expected_target=target,
        expected_partition="boot",
        expected_image_sha256=archive["sha256"],
    )
    if not result["ok"]:
        _issue("generated module manifest did not validate: {}".format(result["issues"]))
    return actual_set


def extract(target, archive_path, output_path):
    candidate = Path(output_path)
    if candidate.is_symlink() or candidate.exists():
        _issue("output must be a new, non-symlink directory")
    parent = candidate.parent.resolve()
    if not parent.is_dir():
        _issue("output parent directory does not exist")
    output = parent / candidate.name
    if output.exists() or output.is_symlink():
        _issue("output appeared before extraction")

    archive = validate_packaging_donor(archive_path, target)
    donor = parse_pinned_legacy_donor(
        Path(archive_path).read_bytes(),
        expected_sha256=archive["sha256"],
        expected_size=archive["size"],
    )
    cpio, _footer = decompress_ramdisk(donor.ramdisk)
    entries = parse_cpio(cpio)
    _check_cpio_end(cpio, entries)
    files, directories = _collect_module_files(entries)

    temporary = Path(tempfile.mkdtemp(prefix=".sm8250-modules-", dir=parent))
    created_output = False
    try:
        module_root = temporary / "module-root"
        _write_module_root(module_root, files, directories)
        manifest = build_manifest(
            module_root,
            target,
            "boot",
            source_id=archive["source_id"],
            image_sha256=archive["sha256"],
        )
        module_set = _check_profile(target, archive, files, manifest, module_root)
        lock = temporary / "module_manifest.json"
        with lock.open("x", encoding="utf-8") as stream:
            json.dump(manifest, stream, indent=2, sort_keys=True, ensure_ascii=False)
            stream.write("\n")

        os.mkdir(output, 0o755)
        created_output = True
        os.replace(module_root, output / "module-root")
        os.replace(lock, output / "module_manifest.json")
    except Exception:
        if created_output:
            shutil.rmtree(output)
        raise
    finally:
        shutil.rmtree(temporary)

    return {
        "target": target,
        "source_id": archive["source_id"],
        "archive_sha256": archive["sha256"],
        "module_root": "module-root",
        "manifest": "module_manifest.json",
        "module_set": module_set,
        "ko_count": archive["ko_count"],
        "modules_load_count": manifest["counts"]["load_order"],
        "modules_dep_count": manifest["counts"]["dependency_rows"],
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True, choices=("findx3", "kebab"))
    parser.add_argument("--archive", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        result = extract(args.target, args.archive, args.output)
    except (OSError, ValueError, KeyError, zlib.error) as error:
        print("extract_boot_modules: {}".format(error), file=sys.stderr)
        return 2
    print(json.dumps(result, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
