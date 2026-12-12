#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Strict host-side parsing and round-trip checks for Android Boot v2 images."""

from dataclasses import dataclass
import hashlib
import struct


BOOT_MAGIC = b"ANDROID!"
ARM64_IMAGE_MAGIC = b"ARM\x64"
BOOT_V2_HEADER_BYTES = 1660


def align(value: int, page_size: int) -> int:
    if page_size <= 0 or page_size & (page_size - 1):
        raise ValueError(f"invalid boot page size: {page_size}")
    return (value + page_size - 1) & ~(page_size - 1)


def compute_boot_id(
    *, kernel: bytes, ramdisk: bytes, second: bytes, recovery_dtbo: bytes, dtb: bytes
) -> bytes:
    """Compute the legacy v0-v2 boot ID (SHA-1 plus twelve zero bytes)."""
    digest = hashlib.sha1(usedforsecurity=False)
    for section in (kernel, ramdisk, second, recovery_dtbo, dtb):
        digest.update(section)
        digest.update(struct.pack("<I", len(section)))
    return digest.digest() + b"\x00" * 12


def validate_arm64_image(image: bytes) -> None:
    """Reject empty, truncated, or whole-boot-image inputs for --kernel-image."""
    if len(image) < 64:
        raise ValueError(f"raw arm64 Image must be at least 64 bytes, got {len(image)}")
    if image.startswith(BOOT_MAGIC):
        raise ValueError("--kernel-image received an Android boot container, not a raw Image")
    if image[56:60] != ARM64_IMAGE_MAGIC:
        raise ValueError("--kernel-image is missing the arm64 Image magic at offset 56")


@dataclass(frozen=True)
class BootV2Image:
    header: bytes
    page_size: int
    kernel: bytes
    ramdisk: bytes
    second: bytes
    recovery_dtbo: bytes
    recovery_dtbo_offset: int
    dtb: bytes
    boot_id: bytes
    expected_boot_id: bytes
    boot_id_valid: bool
    header_size: int
    cmdline: str
    offsets: dict[str, int]
    image_size: int


def _parse_boot_v2(blob: bytes, *, tolerate_legacy_id_mismatch: bool) -> BootV2Image:
    """Parse a v2 image; callers may tolerate only a separately pinned old ID."""
    if len(blob) < BOOT_V2_HEADER_BYTES:
        raise ValueError(f"boot image is too small for a v2 header: {len(blob)} bytes")

    fields = struct.unpack("<8s10I", blob[:48])
    (
        magic,
        kernel_size,
        _kernel_addr,
        ramdisk_size,
        _ramdisk_addr,
        second_size,
        _second_addr,
        _tags_addr,
        page_size,
        version,
        _os_version,
    ) = fields
    if magic != BOOT_MAGIC or version != 2:
        raise ValueError(f"unsupported boot image: magic={magic!r}, header_version={version}")
    if page_size < BOOT_V2_HEADER_BYTES or page_size & (page_size - 1):
        raise ValueError(f"invalid Boot v2 page size: {page_size}")
    if len(blob) < page_size:
        raise ValueError(f"truncated Boot v2 header page: need {page_size}, got {len(blob)}")

    recovery_dtbo_size = struct.unpack_from("<I", blob, 1632)[0]
    recovery_dtbo_offset = struct.unpack_from("<Q", blob, 1636)[0]
    dtb_size = struct.unpack_from("<I", blob, 1648)[0]
    header_size = struct.unpack_from("<I", blob, 1644)[0]
    if header_size != BOOT_V2_HEADER_BYTES:
        raise ValueError(f"unexpected Boot v2 header size: {header_size}")
    boot_id = blob[576:608]

    offsets: dict[str, int] = {}
    offset = page_size
    sections: dict[str, bytes] = {}
    for name, size in (
        ("kernel", kernel_size),
        ("ramdisk", ramdisk_size),
        ("second", second_size),
        ("recovery_dtbo", recovery_dtbo_size),
        ("dtb", dtb_size),
    ):
        offsets[name] = offset
        end = offset + size
        if end > len(blob):
            raise ValueError(
                f"truncated Boot v2 {name}: need bytes through {end}, image has {len(blob)}"
            )
        sections[name] = blob[offset:end]
        offset = end if name == "dtb" else offset + align(size, page_size)

    expected_recovery_offset = offsets["recovery_dtbo"]
    if recovery_dtbo_size and recovery_dtbo_offset != expected_recovery_offset:
        raise ValueError(
            "Boot v2 recovery_dtbo_offset mismatch: "
            f"header={recovery_dtbo_offset}, layout={expected_recovery_offset}"
        )
    expected_boot_id = compute_boot_id(**sections)
    boot_id_valid = boot_id == expected_boot_id
    if not boot_id_valid and not tolerate_legacy_id_mismatch:
        raise ValueError("Boot v2 header id mismatch")

    cmdline = (
        blob[64:576].split(b"\x00", 1)[0]
        + blob[608:1632].split(b"\x00", 1)[0]
    ).decode(errors="replace").strip()
    return BootV2Image(
        header=blob[:page_size],
        page_size=page_size,
        kernel=sections["kernel"],
        ramdisk=sections["ramdisk"],
        second=sections["second"],
        recovery_dtbo=sections["recovery_dtbo"],
        recovery_dtbo_offset=recovery_dtbo_offset,
        dtb=sections["dtb"],
        boot_id=boot_id,
        expected_boot_id=expected_boot_id,
        boot_id_valid=boot_id_valid,
        header_size=header_size,
        cmdline=cmdline,
        offsets=offsets,
        image_size=len(blob),
    )


def parse_boot_v2(blob: bytes) -> BootV2Image:
    """Parse a strict Boot v2 image and require its legacy header ID to match."""
    return _parse_boot_v2(blob, tolerate_legacy_id_mismatch=False)


def parse_pinned_legacy_donor(
    blob: bytes, *, expected_sha256: str, expected_size: int
) -> BootV2Image:
    """Parse an exact archived donor whose old packer left a stale header ID.

    The caller must obtain the SHA-256 and size from the target's reviewed
    packaging profile. This function independently checks both before it
    allows the historic ID mismatch; stock images and new outputs use the
    strict :func:`parse_boot_v2` path.
    """
    if len(blob) != expected_size:
        raise ValueError(
            f"legacy donor size mismatch: expected {expected_size}, got {len(blob)}"
        )
    actual_sha256 = hashlib.sha256(blob).hexdigest()
    if actual_sha256 != expected_sha256.lower():
        raise ValueError("legacy donor SHA-256 does not match the reviewed target pin")
    return _parse_boot_v2(blob, tolerate_legacy_id_mismatch=True)


def write_cmdline(header: bytearray, cmdline: str) -> None:
    raw = cmdline.encode("ascii")
    if len(raw) >= 512 + 1024:
        raise ValueError(f"cmdline too long ({len(raw)} bytes)")
    first = raw[:511]
    extra = raw[511:]
    header[64:576] = first + b"\x00" * (512 - len(first))
    header[608:1632] = extra + b"\x00" * (1024 - len(extra))


def build_boot_v2(
    template_image: bytes,
    *,
    kernel: bytes,
    ramdisk: bytes,
    second: bytes,
    recovery_dtbo: bytes,
    dtb: bytes,
    cmdline: str,
) -> bytes:
    """Build a v2 image with explicit sections using a target header template."""
    parsed = parse_boot_v2(template_image)
    header = bytearray(parsed.header)
    struct.pack_into("<I", header, 8, len(kernel))
    struct.pack_into("<I", header, 16, len(ramdisk))
    struct.pack_into("<I", header, 24, len(second))
    struct.pack_into("<I", header, 1632, len(recovery_dtbo))
    recovery_offset = (
        parsed.page_size
        + align(len(kernel), parsed.page_size)
        + align(len(ramdisk), parsed.page_size)
        + align(len(second), parsed.page_size)
    )
    struct.pack_into("<Q", header, 1636, recovery_offset if recovery_dtbo else 0)
    struct.pack_into("<I", header, 1648, len(dtb))
    header[576:608] = compute_boot_id(
        kernel=kernel,
        ramdisk=ramdisk,
        second=second,
        recovery_dtbo=recovery_dtbo,
        dtb=dtb,
    )
    write_cmdline(header, cmdline)

    sections = (kernel, ramdisk, second, recovery_dtbo, dtb)
    packed = bytearray(header)
    for index, section in enumerate(sections):
        packed.extend(section)
        if index < len(sections) - 1:
            packed.extend(b"\x00" * (-len(section) % parsed.page_size))
    # The final DTB is also followed by its page padding in Android boot images.
    packed.extend(b"\x00" * (-len(dtb) % parsed.page_size))
    return bytes(packed)


def verify_boot_v2_roundtrip(
    packed: bytes,
    *,
    kernel: bytes,
    ramdisk: bytes,
    second: bytes,
    recovery_dtbo: bytes,
    dtb: bytes,
    cmdline: str,
) -> BootV2Image:
    """Read a freshly packed image and compare every declared v2 section."""
    result = parse_boot_v2(packed)
    expected = {
        "kernel": kernel,
        "ramdisk": ramdisk,
        "second": second,
        "recovery_dtbo": recovery_dtbo,
        "dtb": dtb,
    }
    for name, data in expected.items():
        if getattr(result, name) != data:
            raise ValueError(f"Boot v2 round-trip mismatch in {name} section")
    if result.cmdline != cmdline.strip():
        raise ValueError("Boot v2 round-trip mismatch in command line")
    return result
