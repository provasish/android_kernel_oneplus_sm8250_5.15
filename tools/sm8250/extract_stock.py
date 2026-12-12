#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify a target stock boot/DTBO pair, then extract its pinned DTB entries."""

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from target_identity import (
    parse_dts_metadata,
    profile_for,
    stock_identity_sha256,
    validate_environment,
)


FDT_MAGIC = b"\xd0\x0d\xfe\xed"
DTBO_MAGIC = 0xD7B7AB1E
BOOT_V2_MIN_SIZE = 1660
PAGE_SIZE = 4096


def align(val: int, page: int) -> int:
    return (val + page - 1) & ~(page - 1)


def sha256_bytes(blob: bytes) -> str:
    return hashlib.sha256(blob).hexdigest()


def split_concatenated_dtbs(blob: bytes) -> list[bytes]:
    dtbs = []
    pos = 0
    while pos + 8 <= len(blob):
        idx = blob.find(FDT_MAGIC, pos)
        if idx < 0:
            break
        if idx + 8 > len(blob):
            break
        size = struct.unpack(">I", blob[idx + 4 : idx + 8])[0]
        if size < 40 or idx + size > len(blob):
            break
        dtbs.append(blob[idx : idx + size])
        pos = idx + size
    return dtbs


def extract_dtbo_entries(blob: bytes) -> tuple[list[bytes], dict]:
    if len(blob) < 32:
        raise ValueError("DTBO image is smaller than its header")
    magic, total_size, header_size, entry_size, entry_count, entries_off, version, page_size = (
        struct.unpack(">8I", blob[:32])
    )
    if magic != DTBO_MAGIC:
        raise ValueError("unexpected DTBO magic: 0x{:08x}".format(magic))
    if not 32 <= header_size <= total_size <= len(blob):
        raise ValueError("DTBO header/total size is out of bounds")
    if entry_size < 32 or entries_off < header_size:
        raise ValueError("invalid DTBO entry layout")
    if entries_off + entry_count * entry_size > total_size:
        raise ValueError("DTBO entry table is out of bounds")
    entries = []
    for index in range(entry_count):
        off = entries_off + index * entry_size
        dt_size, dt_off = struct.unpack(">2I", blob[off : off + 8])
        if dt_size < 40 or dt_off < header_size or dt_off + dt_size > total_size:
            raise ValueError("DTBO entry {} is out of bounds".format(index))
        entries.append(blob[dt_off : dt_off + dt_size])
    return entries, {
        "total_size": total_size,
        "header_size": header_size,
        "entry_size": entry_size,
        "entry_count": entry_count,
        "entries_offset": entries_off,
        "version": version,
        "page_size": page_size,
    }


def parse_boot_v2(boot: bytes) -> dict:
    if len(boot) < BOOT_V2_MIN_SIZE:
        raise ValueError("boot image is too small for a Boot v2 header")
    magic, ksize, kaddr, rsize, raddr, ssize, saddr, tags, psize, hver, osver = (
        struct.unpack("<8s10I", boot[:48])
    )
    if magic != b"ANDROID!" or hver != 2:
        raise ValueError("unsupported boot image: magic={!r}, header_version={}".format(magic, hver))
    if psize != PAGE_SIZE:
        raise ValueError("unexpected boot page size: {}".format(psize))
    rec_dtbo_size = struct.unpack("<I", boot[1632:1636])[0]
    dtb_size, dtb_addr = struct.unpack("<IQ", boot[1648:1660])
    off_kernel = psize
    off_ramdisk = off_kernel + align(ksize, psize)
    off_second = off_ramdisk + align(rsize, psize)
    off_rec_dtbo = off_second + align(ssize, psize)
    off_dtb = off_rec_dtbo + align(rec_dtbo_size, psize)
    if off_kernel + ksize > len(boot) or off_ramdisk + rsize > len(boot):
        raise ValueError("boot kernel or ramdisk segment is truncated")
    if off_rec_dtbo + rec_dtbo_size > len(boot):
        raise ValueError("boot recovery DTBO segment is truncated")
    if off_dtb + dtb_size > len(boot):
        raise ValueError("boot DTB segment is truncated")
    dtb_blob = boot[off_dtb : off_dtb + dtb_size]
    dtbs = split_concatenated_dtbs(dtb_blob)
    if not dtbs:
        raise ValueError("boot image contains no valid concatenated DTBs")
    return {
        "header_version": hver,
        "page_size": psize,
        "os_version": "0x{:08x}".format(osver),
        "kernel_size": ksize,
        "ramdisk_size": rsize,
        "ramdisk": boot[off_ramdisk : off_ramdisk + rsize],
        "dtbs": dtbs,
        "cmdline": boot[64:576].split(b"\x00", 1)[0].decode(errors="replace"),
        "extra_cmdline": boot[608:1632].split(b"\x00", 1)[0].decode(errors="replace"),
    }


def probe_dts_metadata(dtb_bytes: bytes, dtc: str) -> dict:
    with tempfile.TemporaryDirectory(prefix="sm8250-dts-probe-") as temp_dir:
        input_path = Path(temp_dir) / "input.dtb"
        input_path.write_bytes(dtb_bytes)
        try:
            dts = subprocess.check_output(
                [dtc, "-I", "dtb", "-O", "dts", str(input_path)],
                stderr=subprocess.PIPE,
                text=True,
            )
        except subprocess.CalledProcessError as error:
            detail = error.stderr.strip() if isinstance(error.stderr, str) else ""
            raise ValueError("dtc could not decode selected device tree: {}".format(detail))
    return parse_dts_metadata(dts)


def accepted_image(profile, key, digest, size):
    for entry in profile["stock"][key]:
        if entry["sha256"] == digest and entry["size"] == size:
            return entry
    raise ValueError(
        "{} input is not pinned for target {} (size={}, sha256={})".format(
            key, profile["board_name"], size, digest
        )
    )


def summary_for(profile, boot_id, boot_sha, boot_size, boot_info,
                dtbo_id, dtbo_sha, dtbo_size, dtbo_header,
                dtb, dtb_count, dtb_meta, dtbo, dtbo_count, dtbo_meta):
    summary = {
        "schema_version": 1,
        "target": profile["board_name"],
        "device_model": profile["device_model"],
        "board_name": profile["board_name"],
        "project_id": profile["project_id"],
        "ab_slots": profile["ab_slots"],
        "partition": profile["partition"],
        "boot_container": {
            "id": boot_id,
            "sha256": boot_sha,
            "size": boot_size,
            "header_version": boot_info["header_version"],
            "page_size": boot_info["page_size"],
            "os_version": boot_info["os_version"],
        },
        "dtb": {
            "index": profile["stock"]["dtb"]["index"],
            "count": dtb_count,
            "sha256": sha256_bytes(dtb),
            "size": len(dtb),
            "metadata": dtb_meta,
        },
        "dtbo_container": {
            "id": dtbo_id,
            "sha256": dtbo_sha,
            "size": dtbo_size,
            "entry_count": dtbo_header["entry_count"],
            "table_total_size": dtbo_header["total_size"],
        },
        "dtbo": {
            "index": profile["stock"]["dtbo"]["index"],
            "count": dtbo_count,
            "sha256": sha256_bytes(dtbo),
            "size": len(dtbo),
            "metadata": dtbo_meta,
        },
        "boot_source_name": "",
        "dtbo_source_name": "",
    }
    summary["stock_identity_sha256"] = stock_identity_sha256(summary)
    return summary


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--board", required=True, choices=("findx3", "kebab"))
    ap.add_argument("--boot", required=True, type=Path)
    ap.add_argument("--dtbo", required=True, type=Path)
    ap.add_argument("--dtb-idx", type=int)
    ap.add_argument("--dtbo-idx", type=int)
    ap.add_argument("--dtc", type=str, help="dtc executable; defaults to PATH lookup")
    ap.add_argument("--out", required=True, type=Path)
    args = ap.parse_args()

    profile = profile_for(args.board)
    validate_environment(args.board, profile)
    expected_dtb = profile["stock"]["dtb"]
    expected_dtbo = profile["stock"]["dtbo"]
    dtb_idx = expected_dtb["index"] if args.dtb_idx is None else args.dtb_idx
    dtbo_idx = expected_dtbo["index"] if args.dtbo_idx is None else args.dtbo_idx
    if dtb_idx != expected_dtb["index"]:
        raise ValueError("dtb_idx={} conflicts with pinned {} index {}".format(
            dtb_idx, args.board, expected_dtb["index"]
        ))
    if dtbo_idx != expected_dtbo["index"]:
        raise ValueError("dtbo_idx={} conflicts with pinned {} index {}".format(
            dtbo_idx, args.board, expected_dtbo["index"]
        ))
    if args.boot.is_symlink() or not args.boot.is_file():
        raise ValueError("boot input is missing or is a symlink: {}".format(args.boot))
    if args.dtbo.is_symlink() or not args.dtbo.is_file():
        raise ValueError("DTBO input is missing or is a symlink: {}".format(args.dtbo))
    if args.out.exists() or args.out.is_symlink():
        raise ValueError("stock output already exists; choose a fresh path: {}".format(args.out))

    boot = args.boot.read_bytes()
    boot_sha = sha256_bytes(boot)
    boot_entry = accepted_image(profile, "boot_images", boot_sha, len(boot))
    boot_info = parse_boot_v2(boot)
    dtbs = boot_info["dtbs"]
    if len(dtbs) != expected_dtb["count"]:
        raise ValueError("boot contains {} DTBs; {} profile requires {}".format(
            len(dtbs), args.board, expected_dtb["count"]
        ))
    if dtb_idx < 0 or dtb_idx >= len(dtbs):
        raise ValueError("dtb_idx={} is out of range".format(dtb_idx))
    target_dtb = dtbs[dtb_idx]
    if len(target_dtb) != expected_dtb["size"] or sha256_bytes(target_dtb) != expected_dtb["sha256"]:
        raise ValueError("selected boot DTB does not match pinned {} identity".format(args.board))

    dtbo_blob = args.dtbo.read_bytes()
    dtbo_sha = sha256_bytes(dtbo_blob)
    dtbo_entry = accepted_image(profile, "dtbo_images", dtbo_sha, len(dtbo_blob))
    dtbo_entries, dtbo_header = extract_dtbo_entries(dtbo_blob)
    if len(dtbo_entries) != expected_dtbo["count"]:
        raise ValueError("DTBO contains {} entries; {} profile requires {}".format(
            len(dtbo_entries), args.board, expected_dtbo["count"]
        ))
    if dtbo_idx < 0 or dtbo_idx >= len(dtbo_entries):
        raise ValueError("dtbo_idx={} is out of range".format(dtbo_idx))
    target_dtbo = dtbo_entries[dtbo_idx]
    if len(target_dtbo) != expected_dtbo["size"] or sha256_bytes(target_dtbo) != expected_dtbo["sha256"]:
        raise ValueError("selected DTBO overlay does not match pinned {} identity".format(args.board))

    dtc = args.dtc or shutil.which("dtc")
    if not dtc or not os.access(dtc, os.X_OK):
        raise ValueError("dtc not found; set --dtc or add dtc to PATH")
    dtb_meta = probe_dts_metadata(target_dtb, dtc)
    dtbo_meta = probe_dts_metadata(target_dtbo, dtc)
    for name, actual, expected in (
        ("DTB", dtb_meta, expected_dtb["metadata"]),
        ("DTBO", dtbo_meta, expected_dtbo["metadata"]),
    ):
        for key, value in expected.items():
            if actual.get(key) != value:
                raise ValueError("selected {} identity mismatch at {}: expected {!r}, found {!r}".format(
                    name, key, value, actual.get(key)
                ))

    summary = summary_for(
        profile,
        boot_entry["id"], boot_sha, len(boot), boot_info,
        dtbo_entry["id"], dtbo_sha, len(dtbo_blob), dtbo_header,
        target_dtb, len(dtbs), dtb_meta,
        target_dtbo, len(dtbo_entries), dtbo_meta,
    )
    summary["boot_source_name"] = args.boot.name
    summary["dtbo_source_name"] = args.dtbo.name
    summary["stock_identity_sha256"] = stock_identity_sha256(summary)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    temp_output = Path(tempfile.mkdtemp(prefix=".stock-extract-", dir=str(args.out.parent)))
    try:
        (temp_output / "ramdisk.stock").write_bytes(boot_info["ramdisk"])
        (temp_output / "dtb.{}.dtb".format(dtb_idx)).write_bytes(target_dtb)
        (temp_output / "dtbo.{}.dtbo".format(dtbo_idx)).write_bytes(target_dtbo)
        (temp_output / "stock-summary.json").write_text(
            json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        os.replace(temp_output, args.out)
    except Exception:
        shutil.rmtree(temp_output, ignore_errors=True)
        raise
    print(json.dumps(summary, indent=2, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, struct.error, subprocess.SubprocessError) as error:
        print("error: {}".format(error), file=sys.stderr)
        sys.exit(2)
