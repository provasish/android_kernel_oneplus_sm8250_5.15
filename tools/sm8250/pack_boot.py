#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Assemble and offline-validate a 5.15 SM8250 Android Boot v2 image.

Preserves the target board's stock Boot v2 header and first-stage ramdisk
skeleton (init, fstab, avb keys), swaps in the shared 5.15 GKI Image, the
migrated 5.15 DTB, and the verified lib/modules/5.15/ early module cohort
(with board/shared .ko overrides such as universal oplus_kmsg_wb.ko).
"""

import argparse
import gzip
import hashlib
import json
import struct
import subprocess
import zlib
from pathlib import Path

PAGE = 4096
BOOT_CAP_BYTES = 100_663_296  # 96 MiB (SM8250 boot / boot_a / boot_b cap)
TRAILER = b"TRAILER!!!"


def align(val: int, page: int = PAGE) -> int:
    return (val + page - 1) & ~(page - 1)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_boot_v2(blob: bytes) -> dict:
    magic, ksize, kaddr, rsize, raddr, ssize, saddr, tags, psize, hver, osver = (
        struct.unpack("<8s10I", blob[:48])
    )
    if magic != b"ANDROID!" or hver != 2:
        raise ValueError(f"Unsupported boot image: magic={magic!r}, hver={hver}")
    rec_dtbo_size = struct.unpack("<I", blob[1632:1636])[0]
    dtb_size, dtb_addr = struct.unpack("<IQ", blob[1648:1660])
    cmdline = blob[64:576].split(b"\x00", 1)[0].decode(errors="replace")
    extra = blob[608:1632].split(b"\x00", 1)[0].decode(errors="replace")

    off_k = psize
    off_r = off_k + align(ksize, psize)
    off_s = off_r + align(rsize, psize)
    off_rec = off_s + align(ssize, psize)
    off_dtb = off_rec + align(rec_dtbo_size, psize)

    return {
        "header": bytearray(blob[:psize]),
        "psize": psize,
        "cmdline": (cmdline + extra).strip(),
        "kernel": blob[off_k : off_k + ksize],
        "ramdisk": blob[off_r : off_r + rsize],
        "second": blob[off_s : off_s + ssize],
        "recovery_dtbo": blob[off_rec : off_rec + rec_dtbo_size],
        "dtb": blob[off_dtb : off_dtb + dtb_size],
    }


def decompress_ramdisk(rd: bytes) -> tuple[bytes, bytes]:
    """Return (cpio_bytes, trailing_footer_bytes)."""
    if rd[:2] != b"\x1f\x8b":
        raise ValueError("Expected gzip-compressed ramdisk")
    d = zlib.decompressobj(16 + zlib.MAX_WBITS)
    cpio = d.decompress(rd)
    return cpio, d.unused_data


def parse_cpio(blob: bytes) -> list[tuple[bytes, list[int], bytes]]:
    entries = []
    pos = 0
    n = len(blob)
    while pos + 110 <= n:
        magic = blob[pos : pos + 6]
        if magic not in (b"070701", b"070702"):
            raise ValueError(f"Bad CPIO magic {magic!r} at {pos}")
        fields = [int(blob[pos + 6 + i * 8 : pos + 14 + i * 8], 16) for i in range(13)]
        filesize, namesize = fields[6], fields[11]
        name_start = pos + 110
        name = blob[name_start : name_start + namesize - 1]
        data_start = align(name_start + namesize, 4)
        data = blob[data_start : data_start + filesize]
        pos = align(data_start + filesize, 4)
        if name == TRAILER:
            break
        entries.append((name, fields, data))
    return entries


def build_cpio_record(name: bytes, fields: list[int], data: bytes) -> bytes:
    f = list(fields)
    f[6] = len(data)
    f[11] = len(name) + 1
    hdr = b"070701" + "".join(f"{v:08x}" for v in f).encode()
    rec = hdr + name + b"\x00"
    rec += b"\x00" * (-len(rec) % 4)
    rec += data
    rec += b"\x00" * (-len(rec) % 4)
    return rec


def make_dir_entry(name: bytes, ino: int) -> tuple[bytes, list[int], bytes]:
    fields = [ino, 0o040755, 0, 0, 2, 0, 0, 0, 0, 0, 0, len(name) + 1, 0]
    return (name, fields, b"")


def build_bootconfig_footer(text: str) -> bytes:
    """Build a Linux 5.15 #BOOTCONFIG initrd trailer."""
    raw = text.encode("ascii")
    if not raw.endswith(b"\n"):
        raw += b"\n"
    pad = 4 - (len(raw) % 4)
    payload = raw + (b"\x00" * pad)
    return payload + struct.pack("<II", len(payload), sum(payload)) + b"#BOOTCONFIG\n"


def write_cmdline(header: bytearray, cmdline: str) -> None:
    raw = cmdline.encode("ascii")
    if len(raw) >= 512 + 1024:
        raise ValueError(f"Cmdline too long ({len(raw)} bytes)")
    part1 = raw[:511]
    part2 = raw[511:]
    header[64:576] = part1 + b"\x00" * (512 - len(part1))
    header[608:1632] = part2 + b"\x00" * (1024 - len(part2))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--board", required=True)
    ap.add_argument("--stock-boot", required=True, type=Path)
    ap.add_argument("--donor-boot", required=True, type=Path)
    ap.add_argument("--dtb", required=True, type=Path)
    ap.add_argument("--override-dir", type=Path)
    ap.add_argument("--enforcing", choices=("yes", "no"), default="yes")
    ap.add_argument("--truncate-after", type=str, default="",
                    help="Diagnostic only: load early modules only up to and "
                         "including this .ko (e.g. ufs_qcom.ko) to bisect a "
                         "first-boot panic inside the early load cohort")
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--report", type=Path)
    args = ap.parse_args()

    stock = parse_boot_v2(args.stock_boot.read_bytes())
    donor = parse_boot_v2(args.donor_boot.read_bytes())
    new_dtb = args.dtb.read_bytes()

    stock_cpio, stock_footer = decompress_ramdisk(stock["ramdisk"])
    donor_cpio, _ = decompress_ramdisk(donor["ramdisk"])

    stock_entries = parse_cpio(stock_cpio)
    donor_entries = parse_cpio(donor_cpio)

    # Collect overrides from out/shared-ko/
    overrides: dict[str, bytes] = {}
    if args.override_dir and args.override_dir.is_dir():
        for ko in sorted(args.override_dir.glob("*.ko")):
            overrides[ko.name] = ko.read_bytes()

    # Keep stock skeleton intact; drop any pre-existing lib/modules/5.15/
    merged: list[tuple[bytes, list[int], bytes]] = [
        e for e in stock_entries if not e[0].startswith(b"lib/modules/5.15")
    ]
    existing_names = {e[0] for e in merged}
    max_ino = max((e[1][0] for e in merged), default=1000) + 1

    for d in (b"lib", b"lib/modules"):
        if d not in existing_names:
            merged.append(make_dir_entry(d, max_ino))
            existing_names.add(d)
            max_ino += 1

    overridden_list = []
    mod_count = 0
    modules_load_text = ""
    modules_dep_text = ""

    for name, fields, data in donor_entries:
        if not name.startswith(b"lib/modules/5.15"):
            continue
        if b"fx3_override" in name:
            continue
        f = list(fields)
        f[0] = max_ino
        max_ino += 1
        bn = Path(name.decode()).name
        if bn.endswith(".ko") and bn in overrides:
            data = overrides[bn]
            overridden_list.append(bn)
        if name == b"lib/modules/5.15/modules.load":
            # Load the crash-log writer first: its thread waits for the
            # UFS/GPT partition to appear, then dumps the whole kmsg ring
            # buffer, so even a boot that dies inside a later early module
            # still leaves a complete 5.15 log in the crash partition.
            load_lines = [l.strip() for l in data.decode().splitlines() if l.strip()]
            if "oplus_kmsg_wb.ko" in load_lines:
                load_lines.remove("oplus_kmsg_wb.ko")
                load_lines.insert(0, "oplus_kmsg_wb.ko")
            if args.truncate_after:
                if args.truncate_after not in load_lines:
                    raise SystemExit(
                        f"GATE FAIL: --truncate-after {args.truncate_after} "
                        "not in donor modules.load")
                load_lines = load_lines[: load_lines.index(args.truncate_after) + 1]
            data = ("\n".join(load_lines) + "\n").encode()
            modules_load_text = data.decode()
        elif name == b"lib/modules/5.15/modules.dep":
            modules_dep_text = data.decode()
        if bn.endswith(".ko"):
            mod_count += 1
        merged.append((name, f, data))

    # Gate: every entry in modules.load must exist in modules.dep
    load_mods = [l.strip() for l in modules_load_text.splitlines() if l.strip()]
    dep_keys = {
        l.split(":", 1)[0].strip()
        for l in modules_dep_text.splitlines()
        if ":" in l
    }
    missing_dep = sorted(set(load_mods) - dep_keys)
    if missing_dep:
        raise SystemExit(f"GATE FAIL: modules.load entries missing in modules.dep: {missing_dep}")

    # Rebuild cpio + gzip
    trailer_fields = [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(TRAILER) + 1, 0]
    new_cpio = b"".join(build_cpio_record(n, f, d) for n, f, d in merged) + build_cpio_record(
        TRAILER, trailer_fields, b""
    )
    new_rd_gz = subprocess.run(
        ["gzip", "-9", "-n", "-c"],
        input=new_cpio,
        stdout=subprocess.PIPE,
        check=True,
    ).stdout
    if stock_footer:
        bc_footer = stock_footer
    else:
        bc_text = (
            'kernel.firmware_class.path = "/vendor/firmware,/vendor/firmware_mnt/image,/odm/firmware"\n'
            'kernel.log_buf_len = "4M"\n'
        )
        bc_footer = build_bootconfig_footer(bc_text)
    new_ramdisk = new_rd_gz + bc_footer

    # Build cmdline: strip 4.19-only earlycon/console/vfb/rtb tokens that can
    # fault on unclocked UART MMIO in 5.15, then append required 5.15 flags.
    sel_val = "0" if args.enforcing == "yes" else "1"
    drop_prefixes = (
        "console=ttyMSM0",
        "earlycon=msm_geni_serial",
        "androidboot.console=ttyMSM0",
        "video=vfb:",
        "msm_rtb.filter=",
    )
    tokens = [
        tok for tok in stock["cmdline"].split()
        if not any(tok.startswith(p) for p in drop_prefixes)
    ]
    cmdline = " ".join(tokens)
    add_flags = [
        "fx3.mod_strict_abi=1",
        "fx3.ufs_no_pm=1",
        f"fx3sel.permissive={sel_val}",
        "fx3sel.lazy_label=1",
        "fx3sel.hb_ms=250",
        "androidboot.boot_devices=soc/1d84000.ufshc",
        "fx3.odm_manifest_dsds=1",
        "printk.devkmsg=on",
        "log_buf_len=1M",
        "panic=5",
        "bootconfig",
    ]
    for flag in add_flags:
        if "=" in flag:
            key = flag.split("=", 1)[0]
            if f"{key}=" not in cmdline:
                cmdline = f"{cmdline} {flag}"
        else:
            if flag not in cmdline.split():
                cmdline = f"{cmdline} {flag}"

    # Assemble Boot v2 image using stock header + donor 5.15 kernel + new ramdisk + migrated DTB
    header = bytearray(stock["header"])
    psize = stock["psize"]
    kernel = donor["kernel"]
    write_cmdline(header, cmdline)
    struct.pack_into("<I", header, 8, len(kernel))
    struct.pack_into("<I", header, 16, len(new_ramdisk))
    struct.pack_into("<I", header, 1648, len(new_dtb))

    segments = (kernel, new_ramdisk, stock["second"], stock["recovery_dtbo"], new_dtb)
    packed = bytes(header) + b"".join(
        seg + b"\x00" * (-len(seg) % psize) for seg in segments
    )

    if len(packed) > BOOT_CAP_BYTES:
        raise SystemExit(
            f"GATE FAIL: image size {len(packed)} exceeds 96 MiB cap ({BOOT_CAP_BYTES})"
        )

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(packed)

    report = {
        "board": args.board,
        "out_image": str(args.out),
        "out_sha256": sha256_bytes(packed),
        "out_size": len(packed),
        "headroom_bytes": BOOT_CAP_BYTES - len(packed),
        "kernel_size": len(kernel),
        "kernel_sha256": sha256_bytes(kernel),
        "ramdisk_size": len(new_ramdisk),
        "dtb_size": len(new_dtb),
        "dtb_sha256": sha256_bytes(new_dtb),
        "early_ko_count": mod_count,
        "modules_load_count": len(load_mods),
        "truncate_after": args.truncate_after or None,
        "overridden_ko": overridden_list,
        "enforcing": args.enforcing,
        "cmdline": cmdline,
        "gates": {
            "size_under_96mib": len(packed) <= BOOT_CAP_BYTES,
            "modules_load_dep_match": len(missing_dep) == 0,
            "kmsg_wb_overridden": "oplus_kmsg_wb.ko" in overridden_list,
            "bootconfig_present": bc_footer.endswith(b"#BOOTCONFIG\n") and "bootconfig" in cmdline.split(),
            "cmdline_under_512b": len(cmdline.encode("ascii")) <= 511,
        },
    }
    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
