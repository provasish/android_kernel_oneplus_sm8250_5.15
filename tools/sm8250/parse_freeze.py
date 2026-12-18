#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract self-checking OPFZ1 samples from PHOENIX or a pstore console."""
import argparse
import json
from pathlib import Path
import re
import struct
import sys
import zlib

from parse_kernel_log import HEAD, PAGE, PAGES, SLOTS, capacity, recover, scan

SLOT = PAGES * PAGE
RING = PAGE + SLOTS * SLOT
SAMPLE = re.compile(
    rb"(OPFZ1 sid=([0-9a-f]{16}) boot=(\d{1,20}) ns=(\d{1,20}) "
    rb"cpu=(\d{1,3}) pid=(\d{1,10}) comm=([0-9a-f]{32}) "
    rb"stale=([0-9a-f]{1,16}) wb_ns=(\d{1,20}) ready=([01]) "
    rb"stack=([^\r\n\0]{0,703}?)) crc=([0-9a-f]{8})(?=\r?\n|$)"
)


def samples(data, slot=None, frame=None):
    for m in SAMPLE.finditer(data):
        body, sid, boot, ns, cpu, pid, comm, stale, wb, ready, stack, crc = m.groups()
        if zlib.crc32(body) != int(crc, 16):
            continue
        boot = int(boot)
        tag = int(sid, 16)
        # A timer can run before the PHOENIX header has been allocated.
        if frame:
            if frame[1] != tag or boot not in (0, frame[0]):
                continue
            boot = frame[0]
        if slot is not None and (not boot or boot % SLOTS != slot):
            continue
        yield dict(boot=boot or None, sid=sid.decode(), slot=slot, ns=int(ns),
                   cpu=int(cpu), pid=int(pid), stale_mask=int(stale, 16),
                   comm=bytes.fromhex(comm.decode()).split(b"\0")[0].decode(errors="replace"),
                   wb_ns=int(wb), ready=bool(int(ready)), stack=stack.decode(errors="replace").strip())


def extract(stream, layout):
    if layout == "console":
        yield from samples(stream.read())
        return
    size = stream.seek(0, 2)
    head = 0 if layout.endswith("-ring") else HEAD
    if (not head and size != RING) or (head and size < HEAD + RING):
        raise ValueError("incomplete PHOENIX image or wrong ring layout")
    if layout.startswith("kernel_log"):
        active, groups, rejected = scan(stream, head)
        print(f"header_boot={active} rejected_pages={rejected}", file=sys.stderr)
        for frame, pages in groups.items():
            slot = frame[0] % SLOTS
            data, _, _, missing, gaps = recover(pages, capacity(slot))
            if missing or gaps:
                print(f"boot={frame[0]} sid={frame[1]:016x} missing={missing} gaps={gaps}",
                      file=sys.stderr)
            yield from samples(data, slot, frame)
        return
    stream.seek(head)
    header = stream.read(PAGE)
    if header[8:18] != b"PHOENIX2.0":
        raise ValueError("invalid reserve5 PHOENIX header")
    print(f"header_boot={struct.unpack_from('<Q', header)[0]}", file=sys.stderr)
    for slot in range(SLOTS):
        # Legacy slots include stale data. Never infer boot from physical order.
        yield from samples(stream.read(SLOT), slot)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("layout", choices=("kernel_log", "reserve5", "kernel_log-ring",
                                      "reserve5-ring", "console"))
    p.add_argument("input", type=Path)
    args = p.parse_args()
    try:
        with args.input.open("rb") as stream:
            records = sorted(extract(stream, args.layout),
                             key=lambda r: (r["boot"] or 0, r["sid"], r["ns"], r["cpu"]))
    except (ValueError, OSError) as exc:
        p.error(str(exc))
    for record in records:
        print(json.dumps(record))
    print(f"valid_samples={len(records)}", file=sys.stderr)
    return 0 if records else 1


if __name__ == "__main__":
    sys.exit(main())
