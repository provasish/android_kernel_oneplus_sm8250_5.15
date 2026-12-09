#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract ramdisk, target DTB, and target DTBO from Android Boot v2 images."""

import argparse
import hashlib
import json
import os
import struct
import subprocess
from pathlib import Path

FDT_MAGIC = b"\xd0\x0d\xfe\xed"
DTBO_MAGIC = 0xD7B7AB1E


def align(val: int, page: int) -> int:
    return (val + page - 1) & ~(page - 1)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def split_concatenated_dtbs(blob: bytes) -> list[bytes]:
    dtbs = []
    pos = 0
    n = len(blob)
    while pos + 8 <= n:
        idx = blob.find(FDT_MAGIC, pos)
        if idx < 0:
            break
        size = struct.unpack(">I", blob[idx + 4 : idx + 8])[0]
        if size < 40 or idx + size > n:
            break
        dtbs.append(blob[idx : idx + size])
        pos = idx + size
    return dtbs


def extract_dtbo_entries(blob: bytes) -> list[bytes]:
    if len(blob) < 32:
        raise ValueError("DTBO image too small")
    magic, total_size, header_size, entry_size, entry_count, entries_off, ver, psize = (
        struct.unpack(">8I", blob[:32])
    )
    if magic != DTBO_MAGIC:
        raise ValueError(f"Unexpected DTBO magic: {hex(magic)}")
    entries = []
    for i in range(entry_count):
        off = entries_off + i * entry_size
        dt_size, dt_off = struct.unpack(">2I", blob[off : off + 8])
        entries.append(blob[dt_off : dt_off + dt_size])
    return entries


def probe_dts_metadata(dtb_path: Path) -> dict:
    try:
        out = subprocess.check_output(
            ["dtc", "-I", "dtb", "-O", "dts", str(dtb_path)],
            stderr=subprocess.DEVNULL,
            text=True,
        )
    except Exception:
        return {}
    meta = {}
    for line in out.splitlines()[:60]:
        s = line.strip()
        if s.startswith("model ="):
            meta["model"] = s.split("=", 1)[1].strip().rstrip(";").strip('"')
        elif s.startswith("oplus,dtsi_no ="):
            meta["oplus,dtsi_no"] = s.split("=", 1)[1].strip().rstrip(";")
        elif s.startswith("qcom,msm-id ="):
            meta["qcom,msm-id"] = s.split("=", 1)[1].strip().rstrip(";")
        elif s.startswith("qcom,board-id ="):
            meta["qcom,board-id"] = s.split("=", 1)[1].strip().rstrip(";")
    return meta


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", required=True)
    ap.add_argument("--boot", required=True, type=Path)
    ap.add_argument("--dtbo", type=Path)
    ap.add_argument("--dtb-idx", type=int, default=0)
    ap.add_argument("--dtbo-idx", type=int, default=0)
    ap.add_argument("--out", required=True, type=Path)
    args = ap.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    boot = args.boot.read_bytes()
    magic, ksize, kaddr, rsize, raddr, ssize, saddr, tags, psize, hver, osver = (
        struct.unpack("<8s10I", boot[:48])
    )
    if magic != b"ANDROID!" or hver != 2:
        raise SystemExit(f"Unsupported boot image: magic={magic!r}, hver={hver}")

    cmdline = boot[64:576].split(b"\x00", 1)[0].decode(errors="replace")
    extra_cmdline = boot[608:1632].split(b"\x00", 1)[0].decode(errors="replace")
    dtb_size, dtb_addr = struct.unpack("<IQ", boot[1648:1660])

    off_k = psize
    off_r = off_k + align(ksize, psize)
    off_s = off_r + align(rsize, psize)
    off_rec = off_s + align(ssize, psize)
    # Boot v2 layout: header, kernel, ramdisk, second, recovery_dtbo, dtb
    rec_dtbo_size = struct.unpack("<I", boot[1632:1636])[0]
    off_dtb = off_rec + align(rec_dtbo_size, psize)

    ramdisk_path = args.out / "ramdisk.stock"
    ramdisk_path.write_bytes(boot[off_r : off_r + rsize])

    dtb_blob = boot[off_dtb : off_dtb + dtb_size]
    dtbs = split_concatenated_dtbs(dtb_blob)
    if not dtbs or args.dtb_idx >= len(dtbs):
        raise SystemExit(
            f"Requested dtb_idx={args.dtb_idx} out of range (found {len(dtbs)} DTBs)"
        )

    target_dtb = args.out / f"dtb.{args.dtb_idx}.dtb"
    target_dtb.write_bytes(dtbs[args.dtb_idx])
    dtb_meta = probe_dts_metadata(target_dtb)

    summary = {
        "board": args.board,
        "boot_src": str(args.boot),
        "boot_sha256": sha256_file(args.boot),
        "boot_size": len(boot),
        "header_version": hver,
        "page_size": psize,
        "os_version": hex(osver),
        "kernel_size": ksize,
        "ramdisk_size": rsize,
        "cmdline": cmdline + extra_cmdline,
        "dtb_count": len(dtbs),
        "dtb_idx": args.dtb_idx,
        "dtb_file": target_dtb.name,
        "dtb_size": len(dtbs[args.dtb_idx]),
        "dtb_meta": dtb_meta,
    }

    if args.dtbo:
        entries = extract_dtbo_entries(args.dtbo.read_bytes())
        if args.dtbo_idx >= len(entries):
            raise SystemExit(
                f"Requested dtbo_idx={args.dtbo_idx} out of range (found {len(entries)})"
            )
        target_dtbo = args.out / f"dtbo.{args.dtbo_idx}.dtbo"
        target_dtbo.write_bytes(entries[args.dtbo_idx])
        dtbo_meta = probe_dts_metadata(target_dtbo)
        summary.update(
            {
                "dtbo_src": str(args.dtbo),
                "dtbo_sha256": sha256_file(args.dtbo),
                "dtbo_count": len(entries),
                "dtbo_idx": args.dtbo_idx,
                "dtbo_file": target_dtbo.name,
                "dtbo_size": len(entries[args.dtbo_idx]),
                "dtbo_meta": dtbo_meta,
            }
        )

    meta_path = args.out / "stock-summary.json"
    meta_path.write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
