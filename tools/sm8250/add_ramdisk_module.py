#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Add one kernel module to an existing Android Boot v2 image ramdisk.

Everything else (header, kernel, second, recovery_dtbo, DTB) is copied
byte-for-byte, so this is the smallest possible delta on a verified image.

The module is written to lib/modules/5.15/<name>, inserted into
lib/modules/5.15/modules.load right before --insert-before (default:
msm_kgsl.ko) and appended to lib/modules/5.15/modules.dep, because the
first-stage init loads strictly in modules.load order and the packer's
gate requires every loaded module to have a modules.dep entry.

Usage:
    python3 add_ramdisk_module.py --in v39.img --ko nvmem_qfprom.ko \
        --insert-before msm_kgsl.ko --out v40.img --report v40.json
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
TRAILER = b"TRAILER!!!"


def align(val: int, page: int = PAGE) -> int:
    return (val + page - 1) & ~(page - 1)


def parse_boot_v2(blob: bytes) -> dict:
    magic, ksize, kaddr, rsize, raddr, ssize, saddr, tags, psize, hver, osver = struct.unpack(
        "<8s10I", blob[:48]
    )
    if magic != b"ANDROID!" or hver != 2:
        raise SystemExit(f"unsupported boot image magic={magic!r} hver={hver}")
    rec_dtbo_size = struct.unpack("<I", blob[1632:1636])[0]
    dtb_size, dtb_addr = struct.unpack("<IQ", blob[1648:1660])
    off_k = psize
    off_r = off_k + align(ksize, psize)
    off_s = off_r + align(rsize, psize)
    off_rec = off_s + align(ssize, psize)
    off_dtb = off_rec + align(rec_dtbo_size, psize)
    return {
        "header": bytearray(blob[:psize]),
        "psize": psize,
        "kernel": blob[off_k : off_k + ksize],
        "ramdisk": blob[off_r : off_r + rsize],
        "second": blob[off_s : off_s + ssize],
        "recovery_dtbo": blob[off_rec : off_rec + rec_dtbo_size],
        "dtb": blob[off_dtb : off_dtb + dtb_size],
    }


def parse_cpio(blob: bytes) -> list[tuple[bytes, list[int], bytes]]:
    out = []
    pos = 0
    while pos + 110 <= len(blob):
        if blob[pos : pos + 6] not in (b"070701", b"070702"):
            raise SystemExit(f"bad cpio magic at {pos}")
        fields = [int(blob[pos + 6 + i * 8 : pos + 14 + i * 8], 16) for i in range(13)]
        size, nsize = fields[6], fields[11]
        name = blob[pos + 110 : pos + 110 + nsize - 1]
        data_start = align(pos + 110 + nsize, 4)
        data = blob[data_start : data_start + size]
        pos = align(data_start + size, 4)
        if name == TRAILER:
            break
        out.append((name, fields, data))
    return out


def build_cpio_record(name: bytes, fields: list[int], data: bytes) -> bytes:
    f = list(fields)
    f[6] = len(data)
    f[11] = len(name) + 1
    rec = b"070701" + "".join(f"{v:08x}" for v in f).encode() + name + b"\x00"
    rec += b"\x00" * (-len(rec) % 4)
    rec += data
    rec += b"\x00" * (-len(rec) % 4)
    return rec


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--in", dest="src", required=True, type=Path)
    ap.add_argument("--ko", required=True, type=Path)
    ap.add_argument("--insert-before", default="msm_kgsl.ko")
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--report", type=Path)
    args = ap.parse_args()

    boot = parse_boot_v2(args.src.read_bytes())
    rd = boot["ramdisk"]
    if rd[:2] != b"\x1f\x8b":
        raise SystemExit("ramdisk is not gzip")
    dec = zlib.decompressobj(16 + zlib.MAX_WBITS)
    cpio = dec.decompress(rd)
    footer = dec.unused_data

    entries = parse_cpio(cpio)
    names = {e[0] for e in entries}
    mod_name = args.ko.name.encode()
    target = b"lib/modules/5.15/" + mod_name
    if target in names:
        raise SystemExit(f"{target.decode()} already present")
    if b"lib/modules/5.15/modules.load" not in names:
        raise SystemExit("modules.load missing")

    ko = args.ko.read_bytes()
    max_ino = max((e[1][0] for e in entries), default=1000) + 1

    new_entries = []
    load_text = dep_text = None
    for name, fields, data in entries:
        if name == b"lib/modules/5.15/modules.load":
            lines = [l for l in data.decode().splitlines() if l.strip()]
            if args.insert_before not in lines:
                raise SystemExit(f"{args.insert_before} not in modules.load")
            idx = lines.index(args.insert_before)
            if mod_name.decode() not in lines:
                lines.insert(idx, mod_name.decode())
            data = ("\n".join(lines) + "\n").encode()
            load_text = data.decode()
        elif name == b"lib/modules/5.15/modules.dep":
            # This vendor modules.dep keys entries by bare file name.
            if f"{mod_name.decode()}:" not in data.decode():
                data = data + f"{mod_name.decode()}:\n".encode()
            dep_text = data.decode()
        new_entries.append((name, fields, data))

    fields = [max_ino, 0o100644, 0, 0, 1, 0, len(ko), 0, 0, 0, 0, len(mod_name) + 1, 0]
    new_entries.append((target, fields, ko))

    trailer_fields = [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(TRAILER) + 1, 0]
    new_cpio = b"".join(build_cpio_record(n, f, d) for n, f, d in new_entries)
    new_cpio += build_cpio_record(TRAILER, trailer_fields, b"")
    new_rd = subprocess.run(
        ["gzip", "-9", "-n", "-c"], input=new_cpio, stdout=subprocess.PIPE, check=True
    ).stdout + footer

    header = boot["header"]
    struct.pack_into("<I", header, 16, len(new_rd))
    segments = (boot["kernel"], new_rd, boot["second"], boot["recovery_dtbo"], boot["dtb"])
    out = bytes(header) + b"".join(s + b"\x00" * (-len(s) % boot["psize"]) for s in segments)
    args.out.write_bytes(out)

    report = {
        "in_image": str(args.src),
        "out_image": str(args.out),
        "out_sha256": hashlib.sha256(out).hexdigest(),
        "out_size": len(out),
        "added_module": target.decode(),
        "added_module_sha256": hashlib.sha256(ko).hexdigest(),
        "modules_load_count": len(load_text.split()),
        "modules_dep_lines": len(dep_text.splitlines()),
        "insert_before": args.insert_before,
        "kernel_sha256": hashlib.sha256(boot["kernel"]).hexdigest(),
        "dtb_sha256": hashlib.sha256(boot["dtb"]).hexdigest(),
    }
    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
