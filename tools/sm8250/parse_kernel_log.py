#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Recover SM8250 5.15 PHOENIX boot sessions from a raw kernel_log image.

On older images only the active raw slot is exported. It may contain stale
bytes after wrap. Do not attribute its tail by sorting timestamps alone.
"""
import argparse
from pathlib import Path
import struct
import zlib

HEAD = 4 << 20
PAGE = 4096
PAGES = 512
SLOTS = 8
BASE = HEAD + PAGE
FOOTER = struct.Struct("<8sQQQQQII")
LIMIT = PAGE - FOOTER.size


def capacity(slot):
    # The diagnostic wrapper starts at 20 MiB.
    return PAGES - int(slot == SLOTS - 1)


def scan(stream, head=HEAD):
    stream.seek(head)
    header = stream.read(PAGE)
    active = None
    if header[8:18] == b"PHOENIX2.0":
        active, = struct.unpack_from("<Q", header)
    groups = {}
    rejected = 0
    for slot in range(SLOTS):
        stream.seek(head + PAGE + slot * PAGES * PAGE)
        for index in range(capacity(slot)):
            page = stream.read(PAGE)
            if not page:
                break
            if page[LIMIT:LIMIT + 8] != b"OPK515R1":
                continue
            if len(page) < PAGE:
                rejected += 1
                break
            _, boot, tag, seq, first, last, size, crc = FOOTER.unpack_from(page, LIMIT)
            if (boot % SLOTS != slot or seq % capacity(slot) != index or
                    first > last or not 0 < size < LIMIT or
                    zlib.crc32(page[:-4] + bytes(4)) != crc):
                rejected += 1
                continue
            pages = groups.setdefault((boot, tag), {})
            pages[seq] = (first, last, page[:size])
    return active, groups, rejected


def recover(pages, count):
    end = max(pages)
    start = max(0, end + 1 - count)
    previous = None
    missing = gaps = 0
    data = bytearray()
    for seq in range(start, end + 1):
        if seq not in pages:
            missing += 1
            continue
        first, last, chunk = pages[seq]
        if previous is not None and first != previous + 1:
            data.extend(b"\n[oplus_kmsg_wb: record gap]\n")
            gaps += 1
        data.extend(chunk)
        previous = last
    return data, start, end, missing, gaps


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    args = parser.parse_args()
    out = args.output_dir
    out.mkdir(parents=True, exist_ok=True)
    with args.image.open("rb") as stream:
        active, groups, rejected = scan(stream)
        print(f"header_boot={active} sessions={len(groups)} rejected={rejected}")
        if active is None and not groups:
            parser.error("no PHOENIX header or valid runtime pages")
        if active is not None and not any(boot == active for boot, _ in groups):
            slot = active % SLOTS
            stream.seek(BASE + slot * PAGES * PAGE)
            raw = stream.read(PAGES * PAGE)
            if len(raw) != PAGES * PAGE:
                parser.error("truncated active slot")
            name = f"unverified-slot-{slot}.bin"
            (out / name).write_bytes(raw)
            print(f"{name} no validated active session, may contain stale data")
    for (boot, tag), pages in sorted(groups.items()):
        slot = boot % SLOTS
        data, start, end, missing, gaps = recover(pages, capacity(slot))
        name = f"boot-{boot}-slot-{slot}-{tag:016x}.log"
        (out / name).write_bytes(data)
        print(f"{name} seq={start}..{end} missing={missing} gaps={gaps}")


if __name__ == "__main__":
    main()
