#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check one isolated OPLUS external-module build against the shared core."""

import argparse
import hashlib
import re
import subprocess
import sys
from pathlib import Path


MODULE_NAME = "oplus_kmsg_wb.ko"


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


def read_symvers(path):
    symbols = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        fields = line.split()
        if len(fields) < 2:
            fail("invalid Module.symvers row {}".format(number))
        crc, symbol = fields[:2]
        crc = crc.lower().removeprefix("0x")
        if not re.fullmatch(r"[0-9a-f]{8}", crc):
            fail("invalid symbol CRC at Module.symvers:{}".format(number))
        previous = symbols.get(symbol)
        if previous is not None and previous != crc:
            fail("conflicting core CRCs for symbol {}".format(symbol))
        symbols[symbol] = crc
    return symbols


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel-out", required=True)
    parser.add_argument("--module-out", required=True)
    parser.add_argument("--source-copy", required=True)
    parser.add_argument("--target", choices=("findx3", "kebab"), required=True)
    parser.add_argument("--core-identity", required=True)
    parser.add_argument("--clang-path", required=True)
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
    expected_project = {"findx3": "20061", "kebab": "19805"}[args.target]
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
    tracked = run(
        ["git", "-C", str(root), "ls-files", "--", "OplusKernelEnvConfig.mk", "boards/", "oplus/"]
    ).splitlines()
    if set(source_entries) != set(tracked):
        fail("temporary source copy does not contain exactly the tracked module inputs")
    for relative, expected in source_entries.items():
        actual = sha256(root / relative)
        if actual != expected:
            fail("module source copy differs from tracked worktree input: {}".format(relative))
    scmversion_path = source_copy / "oplus/kmsg_wb/.scmversion"
    if scmversion_path.is_symlink() or not scmversion_path.is_file():
        fail("temporary module source .scmversion is missing or is a symlink")
    if scmversion_path.read_text(encoding="utf-8").strip() != "-" + expected_scmversion:
        fail("temporary module source .scmversion does not match module_source_head")

    artifacts = module_out / "artifacts"
    expected_files = {MODULE_NAME, "Module.symvers"}
    if artifacts.is_symlink() or not artifacts.is_dir():
        fail("module artifacts directory is missing or is a symlink")
    actual_files = {path.name for path in artifacts.iterdir() if path.is_file()}
    if actual_files != expected_files:
        fail("unexpected module artifact set: {}".format(sorted(actual_files)))
    module = artifacts / MODULE_NAME
    module_symvers = artifacts / "Module.symvers"
    if any(path.is_symlink() or not path.is_file() for path in (module, module_symvers)):
        fail("module .ko or Module.symvers is missing")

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
        fail("core identity changed while building the external module")
    kernel_release = core_values.get("kernel_release")
    if not kernel_release:
        fail("core verifier did not report kernel.release")

    vermagic = run(["modinfo", "-F", "vermagic", str(module)])
    if not vermagic.startswith(kernel_release + " ") or "modversions" not in vermagic.split():
        fail("module vermagic does not match core release/MODVERSIONS: {}".format(vermagic))
    scmversion = run(["modinfo", "-F", "scmversion", str(module)])
    if scmversion != expected_scmversion:
        fail(
            "module scmversion {} does not match source HEAD {}".format(
                scmversion, expected_scmversion
            )
        )

    modversions = run(["modprobe", "--dump-modversions", str(module)])
    imports = {}
    for number, line in enumerate(modversions.splitlines(), 1):
        fields = line.split()
        if len(fields) != 2 or not re.fullmatch(r"(?:0x)?[0-9a-fA-F]{8}", fields[0]):
            fail("cannot parse module import CRC row {}: {!r}".format(number, line))
        crc = fields[0].lower().removeprefix("0x")
        symbol = fields[1]
        if symbol in imports and imports[symbol] != crc:
            fail("module has conflicting import CRCs for {}".format(symbol))
        imports[symbol] = crc
    if not imports:
        fail("module contains no versioned imports; MODVERSIONS check is inconclusive")
    core_symbols = read_symvers(kernel_out / "Module.symvers")
    missing = sorted(set(imports) - set(core_symbols))
    mismatched = sorted(
        symbol for symbol, crc in imports.items()
        if symbol in core_symbols and core_symbols[symbol] != crc
    )
    if missing:
        fail("module imports are absent from core Module.symvers: {}".format(", ".join(missing)))
    if mismatched:
        fail("module import CRCs differ from core Module.symvers: {}".format(", ".join(mismatched)))

    clang_path = Path(args.clang_path).resolve()
    readelf = clang_path / "llvm-readelf"
    elf_header = run([str(readelf), "-h", str(module)])
    if not re.search(r"(?m)^\s*Machine:\s+AArch64\s*$", elf_header):
        fail("module is not an AArch64 ELF object")

    command_files = list((source_copy / "oplus/kmsg_wb").glob(".*.cmd"))
    command_text = "\n".join(path.read_text(encoding="utf-8", errors="replace") for path in command_files)
    if "-flto=thin" not in command_text or "-fsanitize=cfi" not in command_text:
        fail("module build command does not show ThinLTO and CFI flags")

    artifact_hashes = {
        name: sha256(artifacts / name) for name in sorted(expected_files)
    }
    manifest_path = module_out / "SHA256SUMS"
    manifest_text = "".join(
        "{}  artifacts/{}\n".format(artifact_hashes[name], name)
        for name in sorted(artifact_hashes)
    )
    manifest_path.write_text(manifest_text, encoding="utf-8")
    print("target={}".format(args.target))
    print("project_id={}".format(expected_project))
    print("kernel_release={}".format(kernel_release))
    print("vermagic={}".format(vermagic))
    print("scmversion={}".format(scmversion))
    print("versioned_imports={}".format(len(imports)))
    print("oplus_kmsg_wb_sha256={}".format(artifact_hashes[MODULE_NAME]))
    print("module_symvers_sha256={}".format(artifact_hashes["Module.symvers"]))
    print("module_manifest={}".format(manifest_path))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print("error: {}".format(error), file=sys.stderr)
        sys.exit(2)
