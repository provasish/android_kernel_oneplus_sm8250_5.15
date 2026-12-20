#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check one isolated OPLUS external-module build against the shared core."""

import argparse
import hashlib
import re
import subprocess
import sys
from pathlib import Path


def fail(message):
    raise RuntimeError(message)


def run(command):
    result = subprocess.run(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if result.returncode:
        fail("{} failed: {}".format(" ".join(command), result.stderr.strip()))
    return result.stdout.strip()


def read_kv(path):
    values = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line or "=" not in line:
            fail("invalid module metadata line {}".format(number))
        key, value = line.split("=", 1)
        if key in values:
            fail("duplicate module metadata key: {}".format(key))
        values[key] = value
    return values


def required(values, key):
    value = values.get(key)
    if value is None or value == "":
        fail("module metadata is missing {}".format(key))
    return value


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def read_symvers(path, allow_empty=False):
    symbols = {}
    lines = path.read_text(encoding="utf-8").splitlines()
    if not lines and not allow_empty:
        fail("Module.symvers is empty: {}".format(path))
    for number, line in enumerate(lines, 1):
        if not line.strip():
            continue
        fields = line.split()
        if len(fields) < 2:
            fail("invalid Module.symvers row {} in {}".format(number, path))
        crc, symbol = fields[:2]
        crc = crc.lower().removeprefix("0x")
        if not re.fullmatch(r"[0-9a-f]{8}", crc):
            fail("invalid symbol CRC at {}:{}".format(path, number))
        previous = symbols.get(symbol)
        if previous is not None and previous != crc:
            fail("conflicting CRCs for symbol {} in {}".format(symbol, path))
        symbols[symbol] = crc
    return symbols


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel-out", required=True)
    parser.add_argument("--module-out", required=True)
    parser.add_argument("--source-copy", required=True)
    parser.add_argument("--target", choices=("findx3", "kebab", "rmx3371"), required=True)
    parser.add_argument("--core-identity", required=True)
    parser.add_argument("--clang-path", required=True)
    parser.add_argument("--tree", choices=("oplus", "qcom"), default="oplus")
    parser.add_argument("--extra-symvers", action="append", default=[])
    args = parser.parse_args()

    root = Path(__file__).resolve().parents[2]
    kernel_out = Path(args.kernel_out).resolve()
    raw_module_out = Path(args.module_out)
    raw_source_copy = Path(args.source_copy)
    if raw_module_out.is_symlink() or raw_source_copy.is_symlink():
        fail("module output and source copy must not be symlinks")
    module_out = raw_module_out.resolve()
    source_copy = raw_source_copy.resolve()
    if module_out.name != args.target or module_out.parent.name != args.core_identity:
        fail("module output is not isolated under <modules-root>/<core-id>/<target>")
    if module_out.resolve() != source_copy.parent:
        fail("temporary module source copy is not inside the target output")

    if not (module_out / "build.log").is_file():
        fail("module build log is missing")
    metadata = read_kv(module_out / "build-metadata.txt")
    if required(metadata, "target") != args.target:
        fail("module metadata target does not match the requested target")
    if required(metadata, "core_identity") != args.core_identity:
        fail("module metadata core identity does not match the verified core")
    if Path(required(metadata, "kernel_out")).resolve() != kernel_out:
        fail("module metadata KDIR does not match the verified core output")
    if Path(required(metadata, "source_copy")).resolve() != source_copy:
        fail("module metadata source copy path does not match")
    if Path(required(metadata, "clang_path")).resolve() != Path(args.clang_path).resolve():
        fail("module metadata clang path does not match the core toolchain")
    expected_project = {"findx3": "20061", "kebab": "19805", "rmx3371": "21623"}[args.target]
    if required(metadata, "project_id") != expected_project:
        fail("module metadata project ID does not match the target board")
    core_metadata = read_kv(kernel_out / "build-metadata.txt")
    if required(metadata, "core_commit") != required(core_metadata, "source_commit"):
        fail("module metadata core_commit does not match the core build")
    module_source_head = required(metadata, "module_source_head")
    if not re.fullmatch(r"[0-9a-f]{40}", module_source_head):
        fail("module_source_head is not a full Git commit ID")
    current_head = run(["git", "-C", str(root), "rev-parse", "HEAD"])
    if module_source_head != current_head:
        fail("kernel source HEAD changed during the module build")
    expected_scmversion = "g" + module_source_head[:12]
    if required(metadata, "module_scmversion") != expected_scmversion:
        fail("module metadata scmversion does not match module_source_head")
    if Path(required(metadata, "source_root")).resolve() != root:
        fail("module source root does not match this kernel tree")

    selection = [
        item.strip()
        for item in required(metadata, "module_selection").split(",")
        if item.strip()
    ]
    if not selection:
        fail("module_selection is empty")
    tree_prefix = args.tree + "/"
    for sel in selection:
        if not sel.startswith(tree_prefix) or ".." in Path(sel).parts:
            fail("invalid module_selection entry: {!r}".format(sel))

    source_manifest = module_out / "source-inputs.sha256"
    if source_manifest.is_symlink() or not source_manifest.is_file():
        fail("module source input manifest is missing")
    source_check = subprocess.run(
        ["sha256sum", "-c", str(source_manifest)],
        cwd=str(source_copy),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if source_check.returncode:
        fail("temporary module source changed during build: {}".format(source_check.stderr.strip()))
    source_entries = {}
    for line in source_manifest.read_text(encoding="utf-8").splitlines():
        match = re.fullmatch(r"([0-9a-f]{64})  (.+)", line)
        if not match:
            fail("invalid module source manifest row: {!r}".format(line))
        digest, relative = match.groups()
        source_entries[relative] = digest
    ls_paths = (
        ["OplusKernelEnvConfig.mk", "boards/", "oplus/"]
        if args.tree == "oplus"
        else ["qcom/"]
    )
    tracked = run(["git", "-C", str(root), "ls-files", "--", *ls_paths]).splitlines()
    if set(source_entries) != set(tracked):
        fail("temporary source copy does not contain exactly the tracked module inputs")
    for relative, expected in source_entries.items():
        actual = sha256(root / relative)
        if actual != expected:
            fail("module source copy differs from tracked worktree input: {}".format(relative))

    expected_ko_names = set()
    for sel in selection:
        subdir = source_copy / sel
        scmversion_path = subdir / ".scmversion"
        if scmversion_path.is_symlink() or not scmversion_path.is_file():
            fail("temporary module source .scmversion is missing: {}".format(sel))
        if scmversion_path.read_text(encoding="utf-8").strip() != "-" + expected_scmversion:
            fail("temporary module source .scmversion mismatch in {}".format(sel))
        built_kos = sorted(p.name for p in subdir.glob("*.ko") if p.is_file())
        if not built_kos:
            fail("no .ko artifact built under {}".format(sel))
        for name in built_kos:
            if name in expected_ko_names:
                fail("duplicate .ko artifact name across selections: {}".format(name))
            expected_ko_names.add(name)
        command_files = list(subdir.rglob(".*.cmd"))
        command_text = "\n".join(
            path.read_text(encoding="utf-8", errors="replace") for path in command_files
        )
        if "-flto=thin" not in command_text or "-fsanitize=cfi" not in command_text:
            fail("module build command in {} does not show ThinLTO and CFI flags".format(sel))

    artifacts = module_out / "artifacts"
    expected_files = expected_ko_names | {"Module.symvers"}
    if artifacts.is_symlink() or not artifacts.is_dir():
        fail("module artifacts directory is missing or is a symlink")
    actual_files = {path.name for path in artifacts.iterdir() if path.is_file()}
    if actual_files != expected_files:
        fail("unexpected module artifact set: got={} expected={}".format(
            sorted(actual_files), sorted(expected_files)
        ))
    module_symvers = artifacts / "Module.symvers"
    if module_symvers.is_symlink() or not module_symvers.is_file():
        fail("artifacts/Module.symvers is missing")

    core_result = run(
        [
            sys.executable,
            str(root / "tools/sm8250/verify_core_build.py"),
            "--kernel-out",
            str(kernel_out),
        ]
    )
    core_values = dict(line.split("=", 1) for line in core_result.splitlines())
    if core_values.get("core_identity") != args.core_identity:
        fail("core identity changed while building external modules")
    kernel_release = core_values.get("kernel_release")
    if not kernel_release:
        fail("core verifier did not report kernel.release")

    providers = read_symvers(kernel_out / "Module.symvers")
    for extra in args.extra_symvers:
        epath = Path(extra)
        if epath.is_symlink() or not epath.is_file():
            fail("extra symvers is missing or is a symlink: {}".format(epath))
        providers.update(read_symvers(epath, allow_empty=True))
    providers.update(read_symvers(module_symvers, allow_empty=True))

    clang_path = Path(args.clang_path).resolve()
    readelf = clang_path / "llvm-readelf"

    per_mod_summary = []
    for ko_name in sorted(expected_ko_names):
        module = artifacts / ko_name
        if module.is_symlink() or not module.is_file():
            fail("module artifact is missing or is a symlink: {}".format(ko_name))

        vermagic = run(["modinfo", "-F", "vermagic", str(module)])
        if not vermagic.startswith(kernel_release + " ") or "modversions" not in vermagic.split():
            fail("{} vermagic does not match core release/MODVERSIONS: {}".format(ko_name, vermagic))
        scmversion = run(["modinfo", "-F", "scmversion", str(module)])
        if scmversion != expected_scmversion:
            fail("{} scmversion {} does not match source HEAD {}".format(
                ko_name, scmversion, expected_scmversion
            ))

        modversions = run(["modprobe", "--dump-modversions", str(module)])
        imports = {}
        for number, line in enumerate(modversions.splitlines(), 1):
            fields = line.split()
            if len(fields) != 2 or not re.fullmatch(r"(?:0x)?[0-9a-fA-F]{8}", fields[0]):
                fail("{} cannot parse import CRC row {}: {!r}".format(ko_name, number, line))
            crc = fields[0].lower().removeprefix("0x")
            symbol = fields[1]
            if symbol in imports and imports[symbol] != crc:
                fail("{} has conflicting import CRCs for {}".format(ko_name, symbol))
            imports[symbol] = crc
        if not imports:
            fail("{} contains no versioned imports; MODVERSIONS check is inconclusive".format(ko_name))
        missing = sorted(set(imports) - set(providers))
        mismatched = sorted(
            symbol for symbol, crc in imports.items()
            if symbol in providers and providers[symbol] != crc
        )
        if missing:
            fail("{} imports absent from Module.symvers: {}".format(ko_name, ", ".join(missing)))
        if mismatched:
            fail("{} import CRCs differ from Module.symvers: {}".format(ko_name, ", ".join(mismatched)))

        elf_header = run([str(readelf), "-h", str(module)])
        if not re.search(r"(?m)^\s*Machine:\s+AArch64\s*$", elf_header):
            fail("{} is not an AArch64 ELF object".format(ko_name))
        per_mod_summary.append((ko_name, len(imports), sha256(module)))

    artifact_hashes = {name: sha256(artifacts / name) for name in sorted(expected_files)}
    manifest_path = module_out / "SHA256SUMS"
    manifest_text = "".join(
        "{}  artifacts/{}\n".format(artifact_hashes[name], name)
        for name in sorted(artifact_hashes)
    )
    manifest_path.write_text(manifest_text, encoding="utf-8")
    print("target={}".format(args.target))
    print("project_id={}".format(expected_project))
    print("kernel_release={}".format(kernel_release))
    print("scmversion={}".format(expected_scmversion))
    print("module_count={}".format(len(per_mod_summary)))
    for ko_name, imp_count, digest in per_mod_summary:
        stem = ko_name[:-3]
        print("{}_imports={}".format(stem, imp_count))
        print("{}_sha256={}".format(stem, digest))
    print("module_symvers_sha256={}".format(artifact_hashes["Module.symvers"]))
    print("module_manifest={}".format(manifest_path))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print("error: {}".format(error), file=sys.stderr)
        sys.exit(2)
