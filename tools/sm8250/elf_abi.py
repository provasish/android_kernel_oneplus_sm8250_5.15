#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only ELF64 kernel module metadata, debug-strip and ABI CRC gates."""

from __future__ import annotations

import hashlib
import shutil
import stat
import struct
import subprocess
import tempfile
from pathlib import Path

SHT_SYMTAB = 2
SHN_ABS = 0xFFF1


def parse_elf64_ko(blob: bytes) -> dict:
    """Inspect an ELF64 little-endian relocatable kernel module (.ko)."""
    if len(blob) < 64 or blob[:4] != b"\x7fELF" or blob[4] != 2 or blob[5] != 1:
        raise ValueError("invalid ELF64 little-endian kernel module")
    e_shoff = struct.unpack_from("<Q", blob, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", blob, 58)
    if e_shoff == 0 or e_shnum == 0 or e_shentsize < 64:
        raise ValueError("ELF64 module has missing or malformed section header table")
    if e_shoff + e_shnum * e_shentsize > len(blob):
        raise ValueError("ELF64 section header table extends past EOF")
    if e_shstrndx >= e_shnum:
        raise ValueError("ELF64 shstrndx out of range")

    shdrs = [
        struct.unpack_from("<IIQQQQIIQQ", blob, e_shoff + i * e_shentsize)
        for i in range(e_shnum)
    ]
    shstr_off, shstr_sz = shdrs[e_shstrndx][4], shdrs[e_shstrndx][5]
    shstr = blob[shstr_off : shstr_off + shstr_sz]

    def section_name(sh_name: int) -> str:
        end = shstr.find(b"\x00", sh_name)
        if end < 0:
            end = len(shstr)
        return shstr[sh_name:end].decode("ascii", errors="replace")

    sections: dict[str, tuple] = {}
    debug_sections: list[str] = []
    for sh in shdrs:
        name = section_name(sh[0])
        sections[name] = sh
        if name.startswith(".debug") or name.startswith(".rela.debug"):
            debug_sections.append(name)

    versions: dict[str, int] = {}
    if "__versions" in sections:
        sh = sections["__versions"]
        vdata = blob[sh[4] : sh[4] + sh[5]]
        for off in range(0, len(vdata) - (len(vdata) % 64), 64):
            crc_u64, raw_nm = struct.unpack_from("<Q56s", vdata, off)
            sym = raw_nm.split(b"\x00", 1)[0].decode("ascii", errors="replace")
            if sym:
                versions[sym] = crc_u64 & 0xFFFFFFFF

    exports: dict[str, int] = {}
    symsh = next((s for s in shdrs if s[1] == SHT_SYMTAB), None)
    if symsh is not None:
        if symsh[6] >= e_shnum:
            raise ValueError("ELF64 symtab strtab link out of range")
        strsh = shdrs[symsh[6]]
        strtab = blob[strsh[4] : strsh[4] + strsh[5]]
        entsz = symsh[9] or 24
        for idx in range(1, symsh[5] // entsz):
            st_name, _info, _other, st_shndx, st_val, _sz = struct.unpack_from(
                "<IBBHQQ", blob, symsh[4] + idx * entsz
            )
            if st_name == 0:
                continue
            end = strtab.find(b"\x00", st_name)
            if end < 0:
                end = len(strtab)
            nm = strtab[st_name:end].decode("ascii", errors="replace")
            if nm.startswith("__crc_") and st_shndx == SHN_ABS:
                exports[nm[6:]] = st_val & 0xFFFFFFFF

    return {
        "debug_sections": sorted(debug_sections),
        "has_symtab": symsh is not None,
        "versions": versions,
        "exports": exports,
    }


def load_vmlinux_symvers(path: Path) -> dict[str, int]:
    """Load symbol -> CRC32 map from a kernel vmlinux.symvers/Module.symvers file."""
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"symvers file is missing or is a symlink: {path}")
    out: dict[str, int] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split("\t")
        if len(parts) >= 2:
            out[parts[1]] = int(parts[0], 16) & 0xFFFFFFFF
    if not out:
        raise ValueError(f"symvers file contains no symbol entries: {path}")
    return out


def load_vendor_module_dir(directory: Path) -> dict[str, bytes]:
    """Read all top-level .ko modules from a verified vendor module directory."""
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError(f"vendor modules directory is missing or is a symlink: {directory}")
    out: dict[str, bytes] = {}
    for path in sorted(directory.iterdir()):
        if path.is_symlink():
            raise ValueError(f"vendor modules directory contains a symlink: {path}")
        if path.is_file() and path.suffix == ".ko":
            out[path.name] = path.read_bytes()
    if not out:
        raise ValueError(f"vendor modules directory contains no .ko files: {directory}")
    return out


def evaluate_abi_closure(
    vmlinux_crcs: dict[str, int],
    boot_ko_elfs: dict[str, dict],
    vendor_ko_elfs: dict[str, dict] | None = None,
    allowed_mismatches: set[str] | frozenset[str] = frozenset(),
) -> dict:
    """Evaluate full Boot (+ optional Vendor) modversions CRC closure."""
    vendor_map = vendor_ko_elfs or {}
    providers = dict(vmlinux_crcs)
    for info in list(boot_ko_elfs.values()) + list(vendor_map.values()):
        providers.update(info["exports"])

    missing: list[str] = []
    crc_mismatches: list[str] = []
    for scope, ko_map in (("boot", boot_ko_elfs), ("vendor", vendor_map)):
        for mod_name, info in sorted(ko_map.items()):
            for sym, need_crc in sorted(info["versions"].items()):
                if sym not in providers:
                    missing.append(f"{scope}/{mod_name}:{sym}")
                elif providers[sym] != need_crc:
                    crc_mismatches.append(
                        f"{scope}/{mod_name}:{sym}(need={need_crc:#x},got={providers[sym]:#x})"
                    )

    unexpected = sorted(set(crc_mismatches) - set(allowed_mismatches))
    return {
        "boot_ko_count": len(boot_ko_elfs),
        "vendor_ko_count": len(vendor_map),
        "missing": missing,
        "crc_mismatches": crc_mismatches,
        "unexpected_crc_mismatches": unexpected,
        "ok": len(missing) == 0 and len(unexpected) == 0,
    }


def resolve_llvm_strip(explicit: str | None = None) -> str:
    tool = explicit or shutil.which("llvm-strip")
    if not tool:
        raise ValueError("llvm-strip not found; pass --llvm-strip or add llvm-strip to PATH")
    return tool


def strip_ko_debug(llvm_strip: str, ko_bytes: bytes, name: str, cache: dict[str, bytes] | None = None) -> bytes:
    """Strip .debug* sections while preserving .symtab for module relocation."""
    key = hashlib.sha256(ko_bytes).hexdigest()
    if cache is not None and key in cache:
        return cache[key]
    with tempfile.TemporaryDirectory(prefix="sm8250-strip-") as td:
        tmp = Path(td) / Path(name).name
        tmp.write_bytes(ko_bytes)
        subprocess.run([llvm_strip, "--strip-debug", str(tmp)], check=True)
        stripped = tmp.read_bytes()
    if cache is not None:
        cache[key] = stripped
    return stripped


def check_cpio_modes(entries: list[tuple[bytes, list[int], bytes]]) -> list[tuple[str, str]]:
    """Return any CPIO entry with an invalid or zero mode."""
    bad: list[tuple[str, str]] = []
    for name, fields, _data in entries:
        mode = fields[1]
        if mode == 0 or not (stat.S_ISREG(mode) or stat.S_ISDIR(mode) or stat.S_ISLNK(mode)):
            bad.append((name.decode("utf-8", errors="replace"), oct(mode)))
    return bad
