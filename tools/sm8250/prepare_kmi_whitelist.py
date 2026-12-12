#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the core kernel's deterministic ABI symbol whitelist in O=."""

import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path


EXPECTED_SYMBOL_COUNT = 8648
EXPECTED_SHA256 = (
    "820d01975a373c60537c8a80ea48c24a859794360948e634619db93b07dfd02c"
)
REQUIRED_CONFIG = (
    "TRIM_UNUSED_KSYMS",
    "MODVERSIONS",
    "CFI_CLANG",
    "LTO_CLANG_THIN",
)


def fail(message):
    raise RuntimeError(message)


def read_kmi_paths(build_config):
    text = build_config.read_text(encoding="utf-8")
    primary = re.search(r"(?m)^KMI_SYMBOL_LIST=(\S+)\s*$", text)
    additional = re.search(
        r'(?ms)^ADDITIONAL_KMI_SYMBOL_LISTS="\n(.*?)\n"\s*$', text
    )
    if not primary or not additional:
        fail(
            "could not parse KMI_SYMBOL_LIST entries from "
            "build.config.gki.aarch64"
        )

    paths = [primary.group(1)]
    paths.extend(
        line.strip()
        for line in additional.group(1).splitlines()
        if line.strip()
    )
    if len(paths) != 39:
        fail(
            "expected 39 declared KMI list entries, found {}".format(
                len(paths)
            )
        )

    unique_paths = list(dict.fromkeys(paths))
    if len(unique_paths) != 38:
        fail(
            "expected 38 unique KMI list paths, found {}".format(
                len(unique_paths)
            )
        )
    return unique_paths


def read_symbols(root, paths):
    symbols = set()
    for relative in paths:
        path = (root / relative).resolve()
        if root.resolve() not in path.parents:
            fail("KMI list path escapes the source tree: {}".format(relative))
        if not path.is_file():
            fail("KMI list file is missing: {}".format(relative))

        lines = path.read_text(encoding="utf-8").splitlines()
        for number, line in enumerate(lines, 1):
            symbol = line.strip()
            if not symbol or symbol.startswith("#"):
                continue
            if symbol.startswith("[") and symbol.endswith("]"):
                continue
            if len(symbol.split()) != 1:
                fail(
                    "invalid KMI entry at {}:{}: {!r}".format(
                        relative, number, line
                    )
                )
            symbols.add(symbol)
    return sorted(symbols)


def read_config_value(config_path, key):
    name = "CONFIG_" + key
    for line in config_path.read_text(encoding="utf-8").splitlines():
        if line.startswith(name + "="):
            return line.split("=", 1)[1].strip().strip('"')
    return None


def check_required_config(config_path):
    for key in REQUIRED_CONFIG:
        value = read_config_value(config_path, key)
        if value != "y":
            fail("{} must remain enabled (found {!r})".format(key, value))


def write_atomically(path, data):
    fd, temporary = tempfile.mkstemp(
        prefix=".abi_symbollist.raw.", dir=str(path.parent)
    )
    try:
        with os.fdopen(fd, "wb") as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
        os.chmod(temporary, 0o644)
        os.replace(temporary, str(path))
    except Exception:
        try:
            os.unlink(temporary)
        except OSError:
            pass
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out-dir",
        required=True,
        help="existing out-of-tree kernel output directory containing .config",
    )
    args = parser.parse_args()

    root = Path(__file__).resolve().parents[2]
    out_dir = Path(args.out_dir).resolve()
    config_path = out_dir / ".config"
    if not re.fullmatch(r"[A-Za-z0-9_./+-]+", str(out_dir)):
        fail(
            "output path contains shell-sensitive characters: {}".format(
                out_dir
            )
        )
    if not out_dir.is_dir():
        fail("output directory does not exist: {}".format(out_dir))
    if not config_path.is_file():
        fail("kernel .config is missing: {}".format(config_path))
    check_required_config(config_path)

    paths = read_kmi_paths(root / "build.config.gki.aarch64")
    symbols = read_symbols(root, paths)
    if len(symbols) != EXPECTED_SYMBOL_COUNT:
        fail(
            "expected {} unique symbols, found {}".format(
                EXPECTED_SYMBOL_COUNT, len(symbols)
            )
        )

    data = ("\n".join(symbols) + "\n").encode("utf-8")
    digest = hashlib.sha256(data).hexdigest()
    if digest != EXPECTED_SHA256:
        fail("generated KMI whitelist SHA-256 mismatch: {}".format(digest))

    whitelist = out_dir / "abi_symbollist.raw"
    write_atomically(whitelist, data)

    config_tool = root / "scripts/config"
    subprocess.run(
        [
            str(config_tool),
            "--file",
            str(config_path),
            "--set-str",
            "UNUSED_KSYMS_WHITELIST",
            str(whitelist),
        ],
        check=True,
    )
    check_required_config(config_path)
    configured_whitelist = read_config_value(
        config_path, "UNUSED_KSYMS_WHITELIST"
    )
    if configured_whitelist != str(whitelist):
        fail(
            "could not set CONFIG_UNUSED_KSYMS_WHITELIST to the O= output file"
        )

    print(
        "KMI whitelist: {} declared entries, {} unique files, {} symbols, "
        "sha256={}, output={}".format(
            39, len(paths), len(symbols), digest, whitelist
        )
    )


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print("error: {}".format(error), file=sys.stderr)
        sys.exit(2)
