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
import os
import sys
import struct
import subprocess
import stat
import tempfile
import zlib
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
from target_identity import (  # noqa: E402
    profile_for,
    validate_environment,
    validate_migration_report,
    validate_packaging_donor,
    validate_stock_summary,
)

PAGE = 4096
BOOT_CAP_BYTES = 100_663_296  # 96 MiB (SM8250 boot / boot_a / boot_b cap)
TRAILER = b"TRAILER!!!"


def align(val: int, page: int = PAGE) -> int:
    return (val + page - 1) & ~(page - 1)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_boot_v2(blob: bytes) -> dict:
    if len(blob) < 1660:
        raise ValueError("boot image is too small for a Boot v2 header")
    magic, ksize, kaddr, rsize, raddr, ssize, saddr, tags, psize, hver, osver = (
        struct.unpack("<8s10I", blob[:48])
    )
    if magic != b"ANDROID!" or hver != 2 or psize != PAGE:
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
    if off_k + ksize > len(blob) or off_r + rsize > len(blob):
        raise ValueError("boot image kernel or ramdisk is truncated")
    if off_rec + rec_dtbo_size > len(blob) or off_dtb + dtb_size > len(blob):
        raise ValueError("boot image recovery-DTBO or DTB is truncated")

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


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def require_input_file(path: Path, label: str) -> None:
    if path.is_symlink() or not path.is_file():
        raise ValueError("{} is missing or is a symlink: {}".format(label, path))


def normalized_module_set(entries: list[tuple[bytes, list[int], bytes]]) -> dict:
    prefix = b"lib/modules/5.15/"
    records = []
    for name, fields, data in entries:
        if not name.startswith(prefix) or not stat.S_ISREG(fields[1]):
            continue
        relative_path = name[len(prefix) :]
        try:
            path_utf8 = relative_path.decode("utf-8").encode("utf-8")
        except UnicodeDecodeError as error:
            raise ValueError("module archive path is not valid UTF-8: {!r}".format(relative_path)) from error
        if not path_utf8 or path_utf8.startswith(b"/") or b".." in path_utf8.split(b"/"):
            raise ValueError("module archive contains an unsafe relative path: {!r}".format(relative_path))
        mode = format(stat.S_IMODE(fields[1]), "04o").encode("ascii")
        record = path_utf8 + b"\x00" + sha256_bytes(data).encode("ascii") + b"\x00" + mode + b"\n"
        records.append((path_utf8, record))
    records.sort(key=lambda entry: entry[0])
    serialized = b"".join(record for _path, record in records)
    return {
        "regular_file_count": len(records),
        "sha256": hashlib.sha256(serialized).hexdigest(),
    }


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
    ap.add_argument("--board", required=True, choices=("findx3", "kebab"))
    ap.add_argument("--stock-summary", required=True, type=Path)
    ap.add_argument("--migration-report", required=True, type=Path)
    ap.add_argument("--stock-boot", required=True, type=Path)
    ap.add_argument("--donor-boot", required=True, type=Path)
    ap.add_argument("--dtb", required=True, type=Path)
    ap.add_argument("--dtc", type=str, help="dtc executable; defaults to PATH lookup")
    ap.add_argument("--override-dir", type=Path)
    ap.add_argument("--enforcing", choices=("yes", "no"), default="yes")
    ap.add_argument("--truncate-after", type=str, default="",
                    help="Diagnostic only: load early modules only up to and "
                         "including this .ko (e.g. ufs_qcom.ko) to bisect a "
                         "first-boot panic inside the early load cohort")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--report", type=Path)
    ap.add_argument("--validate-only", action="store_true",
                    help="run identity and packing gates without writing an image")
    args = ap.parse_args()

    if args.validate_only and (args.out is not None or args.report is not None):
        ap.error("--validate-only cannot be combined with --out or --report")
    if not args.validate_only and args.out is None:
        ap.error("--out is required unless --validate-only is set")
    profile = profile_for(args.board)
    validate_environment(args.board, profile)
    stock_summary, _ = validate_stock_summary(args.stock_summary, args.board)
    require_input_file(args.stock_boot, "stock boot image")
    require_input_file(args.donor_boot, "donor boot image")
    require_input_file(args.dtb, "migrated DTB")
    stock_digest = sha256_file(args.stock_boot)
    donor_identity = validate_packaging_donor(args.donor_boot, args.board)
    donor_digest = donor_identity["sha256"]
    stock_identity = stock_summary["boot_container"]
    if args.stock_boot.stat().st_size != stock_identity["size"] or stock_digest != stock_identity["sha256"]:
        raise ValueError("stock boot input does not match the boot pinned in stock-summary.json")
    migration = validate_migration_report(
        args.migration_report,
        args.board,
        stock_summary,
        args.dtb,
        args.dtc,
    )
    if args.out is not None:
        if args.out.is_symlink():
            raise ValueError("output image path must not be a symlink: {}".format(args.out))
        protected_paths = (
            args.stock_boot.resolve(),
            args.donor_boot.resolve(),
            args.dtb.resolve(),
            args.stock_summary.resolve(),
            args.migration_report.resolve(),
        )
        if args.out.resolve() in protected_paths:
            raise ValueError("output image path aliases an input artifact")
    if args.report is not None and args.report.is_symlink():
        raise ValueError("validation report path must not be a symlink: {}".format(args.report))
    if args.report is not None:
        protected_paths = {
            args.stock_boot.resolve(),
            args.donor_boot.resolve(),
            args.dtb.resolve(),
            args.stock_summary.resolve(),
            args.migration_report.resolve(),
        }
        if args.out is not None:
            protected_paths.add(args.out.resolve())
        if args.report.resolve() in protected_paths:
            raise ValueError("validation report path aliases an input or image output")

    stock = parse_boot_v2(args.stock_boot.read_bytes())
    donor = parse_boot_v2(args.donor_boot.read_bytes())
    new_dtb = args.dtb.read_bytes()
    donor_kernel_digest = sha256_bytes(donor["kernel"])
    if donor_kernel_digest != donor_identity["kernel_sha256"]:
        raise ValueError("donor kernel segment does not match the target archive identity")
    if donor_identity["kernel_release"].encode("ascii") not in donor["kernel"]:
        raise ValueError("donor kernel release string does not match the pinned 5.15 archive")

    stock_cpio, stock_footer = decompress_ramdisk(stock["ramdisk"])
    donor_cpio, _ = decompress_ramdisk(donor["ramdisk"])

    stock_entries = parse_cpio(stock_cpio)
    donor_entries = parse_cpio(donor_cpio)
    donor_module_set = normalized_module_set(donor_entries)
    expected_module_set = donor_identity["module_set"]
    if donor_module_set["regular_file_count"] != expected_module_set["regular_file_count"]:
        raise SystemExit(
            "GATE FAIL: donor module-set has {} regular files; target archive requires {}".format(
                donor_module_set["regular_file_count"], expected_module_set["regular_file_count"]
            )
        )
    if donor_module_set["sha256"] != expected_module_set["sha256"]:
        raise SystemExit("GATE FAIL: donor normalized module-set digest does not match target archive")
    donor_archive_ko_count = sum(
        1 for name, _fields, _data in donor_entries
        if name.startswith(b"lib/modules/5.15/") and name.endswith(b".ko")
    )
    if donor_archive_ko_count != donor_identity["ko_count"]:
        raise SystemExit(
            "GATE FAIL: donor archive has {} .ko files; target archive requires {}".format(
                donor_archive_ko_count, donor_identity["ko_count"]
            )
        )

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
    source_modules_load_count = 0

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
            source_modules_load_count = len(load_lines)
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
    excluded_override_count = sum(
        1 for name, _fields, _data in donor_entries
        if name.startswith(b"lib/modules/5.15/")
        and name.endswith(b".ko")
        and b"fx3_override" in name
    )
    if mod_count != donor_archive_ko_count - excluded_override_count:
        raise SystemExit(
            "GATE FAIL: packaged donor has {} modules; archive contents require {} after override exclusion".format(
                mod_count, donor_archive_ko_count - excluded_override_count
            )
        )
    if not source_modules_load_count:
        raise SystemExit("GATE FAIL: donor modules.load is missing or empty")
    if source_modules_load_count != donor_identity["modules_load_count"]:
        raise SystemExit(
            "GATE FAIL: donor modules.load has {} entries; target archive requires {}".format(
                source_modules_load_count, donor_identity["modules_load_count"]
            )
        )
    if not modules_dep_text or len(dep_keys) != donor_identity["modules_dep_count"]:
        raise SystemExit(
            "GATE FAIL: donor modules.dep has {} entries; target archive requires {}".format(
                len(dep_keys), donor_identity["modules_dep_count"]
            )
        )
    donor_module_names = {
        Path(name.decode(errors="replace")).name
        for name, _fields, _data in donor_entries
        if name.startswith(b"lib/modules/5.15/") and name.endswith(b".ko")
    }
    missing_module_files = sorted(set(load_mods) - donor_module_names)
    if missing_module_files:
        raise SystemExit("GATE FAIL: modules.load entries lack donor .ko files: {}".format(
            missing_module_files
        ))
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

    report = {
        "board": args.board,
        "device_model": profile["device_model"],
        "project_id": stock_summary["project_id"],
        "ab_slots": stock_summary["ab_slots"],
        "partition": stock_summary["partition"],
        "stock_identity_sha256": stock_summary["stock_identity_sha256"],
        "stock_boot_sha256": stock_digest,
        "donor_boot_id": donor_identity["source_id"],
        "donor_boot_sha256": donor_digest,
        "donor_archive_ko_count": donor_archive_ko_count,
        "donor_excluded_override_count": excluded_override_count,
        "donor_module_set_file_count": donor_module_set["regular_file_count"],
        "donor_module_set_sha256": donor_module_set["sha256"],
        "migration_report_target": migration["target"],
        "migrated_dtb_sha256": migration["out_dtb_sha256"],
        "out_image": str(args.out) if args.out is not None else None,
        "out_sha256": sha256_bytes(packed),
        "out_size": len(packed),
        "image_written": not args.validate_only,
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
            "target_identity_match": migration["target"] == args.board,
            "stock_boot_matches_summary": stock_digest == stock_identity["sha256"],
            "migration_identity_matches_stock": migration["stock_identity_sha256"] == stock_summary["stock_identity_sha256"],
            "donor_kernel_matches_archive": donor_kernel_digest == donor_identity["kernel_sha256"],
            "donor_module_set_matches_archive": donor_module_set == {
                "regular_file_count": expected_module_set["regular_file_count"],
                "sha256": expected_module_set["sha256"],
            },
            "donor_has_verified_modules": donor_archive_ko_count == donor_identity["ko_count"] and bool(modules_load_text) and bool(modules_dep_text),
            "donor_modules_load_dep_match": len(missing_module_files) == 0 and len(missing_dep) == 0,
            "size_under_96mib": len(packed) <= BOOT_CAP_BYTES,
            "modules_load_dep_match": len(missing_dep) == 0,
            "kmsg_wb_overridden": "oplus_kmsg_wb.ko" in overridden_list,
            "bootconfig_present": bc_footer.endswith(b"#BOOTCONFIG\n") and "bootconfig" in cmdline.split(),
            "cmdline_under_512b": len(cmdline.encode("ascii")) <= 511,
        },
    }
    if args.validate_only:
        report["gates"]["image_not_written"] = True
    else:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(prefix=".boot-pack-", dir=args.out.parent, delete=False) as stream:
            temp_image = Path(stream.name)
            stream.write(packed)
        os.replace(temp_image, args.out)
    if args.report and not args.validate_only:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", prefix=".boot-report-", dir=args.report.parent, delete=False
        ) as stream:
            temp_report = Path(stream.name)
            stream.write(json.dumps(report, indent=2) + "\n")
        os.replace(temp_report, args.report)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, struct.error, subprocess.SubprocessError) as error:
        print("error: {}".format(error), file=sys.stderr)
        sys.exit(2)
