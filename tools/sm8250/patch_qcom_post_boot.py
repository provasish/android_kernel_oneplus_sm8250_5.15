#!/usr/bin/env python3
"""Idempotently guard stock /vendor/bin/init.qcom.post_boot.sh to Linux 4.19.

Stock QCOM init.qcom.post_boot.sh (~312 KB) owns 4.19 post-boot tuning, but
clobbers 5.15/6.18 tunables (e.g., leaves sched_boost=1, cpu7 max_cpus=0, and
runs noop/4.19 paths). Injecting a small uname guard at the top keeps 4.19
100% intact without duplicating the vendor blob into git.
"""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

GUARD_MARKER = "# SM8250_MULTIKERNEL_GUARD"
GUARD_BLOCK = (
    f"{GUARD_MARKER}: run stock qcom-post-boot on Linux 4.19 only.\n"
    'case "$(/vendor/bin/uname -r 2>/dev/null || uname -r)" in\n'
    "    4.19.*) ;;\n"
    "    *) exit 0 ;;\n"
    "esac\n"
)


def patch_post_boot_text(text: str) -> tuple[str, bool]:
    """Return (patched_text, changed). Raises ValueError if not a shell script."""
    if GUARD_MARKER in text:
        return text, False

    lines = text.splitlines(keepends=True)
    if not lines or not lines[0].startswith("#!"):
        raise ValueError("init.qcom.post_boot.sh must start with a #! shebang")

    # Insert after the shebang and any contiguous leading license/comment header
    # so the guard executes before any function/variable code runs.
    insert_at = 1
    while insert_at < len(lines):
        stripped = lines[insert_at].lstrip()
        if stripped == "" or stripped.startswith("#"):
            insert_at += 1
        else:
            break

    prefix = "".join(lines[:insert_at])
    if prefix and not prefix.endswith("\n"):
        prefix += "\n"
    suffix = "".join(lines[insert_at:])
    return f"{prefix}{GUARD_BLOCK}\n{suffix}", True


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path, help="Path to init.qcom.post_boot.sh")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--in-place", action="store_true", help="Patch file in place")
    mode.add_argument("-o", "--output", type=Path, help="Write patched file to path")
    mode.add_argument("--check", action="store_true", help="Exit 0 if already guarded, 1 otherwise")
    args = parser.parse_args(argv)

    text = args.path.read_text(encoding="utf-8")
    patched, changed = patch_post_boot_text(text)

    if args.check:
        if changed:
            print(f"UNPATCHED: {args.path}", file=sys.stderr)
            return 1
        print(f"GUARDED: {args.path}")
        return 0

    dest = args.path if args.in_place else args.output
    assert dest is not None
    if not args.in_place or changed:
        orig_mode = os.stat(args.path).st_mode & 0o777
        dest.write_text(patched, encoding="utf-8")
        os.chmod(dest, orig_mode)
    status = "PATCHED" if changed else "UNCHANGED"
    print(f"{status}: {dest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
