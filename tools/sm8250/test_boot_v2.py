#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only tests for strict Android Boot v2 parsing and round-trip checks."""

import hashlib
import struct
import unittest

from boot_v2 import (
    build_boot_v2,
    compute_boot_id,
    parse_boot_v2,
    parse_pinned_legacy_donor,
    validate_arm64_image,
    verify_boot_v2_roundtrip,
)


def header_only_image(page_size: int = 4096) -> bytes:
    header = bytearray(page_size)
    struct.pack_into(
        "<8s10I",
        header,
        0,
        b"ANDROID!",
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        page_size,
        2,
        0,
    )
    struct.pack_into("<I", header, 1644, 1660)
    header[576:608] = compute_boot_id(
        kernel=b"", ramdisk=b"", second=b"", recovery_dtbo=b"", dtb=b""
    )
    return bytes(header)


class BootV2RoundTripTests(unittest.TestCase):
    def test_arm64_image_requires_raw_image_magic(self) -> None:
        sentinel = bytearray(80)
        sentinel[56:60] = b"ARM\x64"
        validate_arm64_image(bytes(sentinel))
        with self.assertRaisesRegex(ValueError, "at least 64 bytes"):
            validate_arm64_image(b"")
        with self.assertRaisesRegex(ValueError, "Android boot container"):
            validate_arm64_image(b"ANDROID!" + bytes(72))
        with self.assertRaisesRegex(ValueError, "magic at offset 56"):
            validate_arm64_image(bytes(80))

    def test_all_sections_round_trip_with_recovery_dtbo(self) -> None:
        sections = {
            "kernel": b"synthetic-kernel-Image",
            "ramdisk": b"synthetic-gzip-ramdisk",
            "second": b"second-stage",
            "recovery_dtbo": b"recovery-dtbo",
            "dtb": b"synthetic-dtb",
        }
        cmdline = "console=ttyMSM0 androidboot.boot_devices=soc/1d84000.ufshc"
        packed = build_boot_v2(header_only_image(), **sections, cmdline=cmdline)
        result = verify_boot_v2_roundtrip(packed, **sections, cmdline=cmdline)

        self.assertEqual(result.kernel, sections["kernel"])
        self.assertEqual(result.ramdisk, sections["ramdisk"])
        self.assertEqual(result.second, sections["second"])
        self.assertEqual(result.recovery_dtbo, sections["recovery_dtbo"])
        self.assertEqual(result.dtb, sections["dtb"])
        self.assertEqual(result.recovery_dtbo_offset, result.offsets["recovery_dtbo"])

    def test_round_trip_rejects_corrupt_kernel(self) -> None:
        sections = {
            "kernel": b"kernel",
            "ramdisk": b"ramdisk",
            "second": b"",
            "recovery_dtbo": b"",
            "dtb": b"dtb",
        }
        cmdline = "bootconfig"
        packed = build_boot_v2(header_only_image(), **sections, cmdline=cmdline)
        damaged = bytearray(packed)
        damaged[4096] ^= 0x01
        damaged[576:608] = compute_boot_id(
            kernel=bytes(damaged[4096 : 4096 + len(sections["kernel"])]),
            ramdisk=sections["ramdisk"],
            second=sections["second"],
            recovery_dtbo=sections["recovery_dtbo"],
            dtb=sections["dtb"],
        )
        with self.assertRaisesRegex(ValueError, "kernel section"):
            verify_boot_v2_roundtrip(bytes(damaged), **sections, cmdline=cmdline)

    def test_parser_rejects_truncated_kernel(self) -> None:
        blob = bytearray(header_only_image())
        struct.pack_into("<I", blob, 8, 1)
        with self.assertRaisesRegex(ValueError, "truncated Boot v2 kernel"):
            parse_boot_v2(bytes(blob))

    def test_parser_rejects_bad_header_version(self) -> None:
        blob = bytearray(header_only_image())
        struct.pack_into("<I", blob, 40, 1)
        with self.assertRaisesRegex(ValueError, "header_version=1"):
            parse_boot_v2(bytes(blob))

    def test_parser_rejects_stale_boot_id(self) -> None:
        sections = {
            "kernel": b"kernel",
            "ramdisk": b"ramdisk",
            "second": b"",
            "recovery_dtbo": b"",
            "dtb": b"dtb",
        }
        packed = bytearray(
            build_boot_v2(header_only_image(), **sections, cmdline="bootconfig")
        )
        packed[576] ^= 0x01
        with self.assertRaisesRegex(ValueError, "header id mismatch"):
            parse_boot_v2(bytes(packed))

    def test_only_exactly_pinned_legacy_donor_may_have_stale_id(self) -> None:
        sections = {
            "kernel": b"legacy-kernel",
            "ramdisk": b"legacy-ramdisk",
            "second": b"",
            "recovery_dtbo": b"",
            "dtb": b"legacy-dtb",
        }
        donor = bytearray(
            build_boot_v2(header_only_image(), **sections, cmdline="bootconfig")
        )
        donor[576] ^= 0x01
        donor_bytes = bytes(donor)
        digest = hashlib.sha256(donor_bytes).hexdigest()
        with self.assertRaisesRegex(ValueError, "header id mismatch"):
            parse_boot_v2(donor_bytes)
        parsed = parse_pinned_legacy_donor(
            donor_bytes, expected_sha256=digest, expected_size=len(donor_bytes)
        )
        self.assertFalse(parsed.boot_id_valid)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            parse_pinned_legacy_donor(
                donor_bytes, expected_sha256="0" * 64, expected_size=len(donor_bytes)
            )


if __name__ == "__main__":
    unittest.main()
