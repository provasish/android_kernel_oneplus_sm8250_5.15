#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""SM8250 deployed .ko provenance inventory & shadow-source anti-trap checker.

Host-only, read-only tool with three subcommands:
  generate       Build module_provenance.json and MODULE_PROVENANCE.md from boot+vendor images.
  check          Check source path(s), module name(s), or a git diff for shadow-source traps.
  verify-images  Verify a boot+vendor image pair against a pinned module_provenance.json.
"""

from __future__ import annotations

import argparse
from collections import Counter, defaultdict
import hashlib
import json
import lzma
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess
import sys
import tempfile
from typing import Any
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
DEFAULT_REPO = TOOLS_DIR.parent.parent
DEFAULT_MANIFEST = TOOLS_DIR / "module_provenance.json"
DEFAULT_MARKDOWN = TOOLS_DIR / "MODULE_PROVENANCE.md"

SCHEMA = "sm8250.module-provenance"
VERSION = 1

ORIGIN_LABELS = {
    "this_repo_core": "本仓内核树内编译 (kernel_sm8250_5.15 out/core)",
    "this_repo_oplus": "本仓外部模块编译 (kernel_sm8250_5.15/oplus/)",
    "this_repo_qcom": "本仓高通 SoC DLKM 编译 (kernel_sm8250_5.15/qcom/)",
    "msm_kernel": "下游 msm-kernel 编译 (kernel_platform/msm-kernel)",
    "common_intree": "旧 GKI common 树内编译 (kernel_platform/common intree=Y)",
    "common_msm_src": "旧 GKI common 环境编译 / 源码位于 msm-kernel",
    "common_oot": "旧 GKI common 环境编译 / 外部 OOT (Audio/WLAN/BT/Oplus BSP)",
    "upstream_lkm": "独立上游 LKM (KernelSU)",
    "unknown": "未识别来源",
}

# Upstream files in kernel_sm8250_5.15 that correspond to a differently-named
# active SM8250 module (either runtime-overridden even if built into vmlinux,
# or uncompiled upstream counterpart).
EXPLICIT_SHADOW_RULES: list[dict[str, Any]] = [
    {
        "shadow_path": "drivers/pci/controller/dwc/pcie-qcom.c",
        "kind": "SHADOW_RUNTIME_OVERRIDDEN",
        "module": "pci_msm_drv.ko",
        "reason": (
            "CONFIG_PCIE_QCOM=y compiles pcie-qcom.o into GKI vmlinux, but SM8250 DT "
            "binds PCIe RC to downstream pci_msm_drv.ko (msm-kernel: drivers/pci/controller/pci-msm.c + pci-msm-msi.c)."
        ),
    },
    {
        "shadow_path": "drivers/usb/dwc3/dwc3-qcom.c",
        "kind": "SHADOW_RUNTIME_OVERRIDDEN",
        "module": "dwc3-msm.ko",
        "reason": (
            "CONFIG_USB_DWC3_QCOM=y compiles dwc3-qcom.o into GKI vmlinux, but SM8250 DT "
            "binds USB3 glue to oplus/dwc3_msm/ (dwc3-msm.ko)."
        ),
    },
    {
        "shadow_path": "drivers/pinctrl/qcom/pinctrl-sm8250.c",
        "kind": "SHADOW_EXTERNAL_MODULE",
        "module": "pinctrl-kona.ko",
        "reason": (
            "Uncompiled upstream pinctrl-sm8250.c; live device loads pinctrl-kona.ko "
            "from msm-kernel (drivers/pinctrl/qcom/pinctrl-kona.c)."
        ),
    },
    {
        "shadow_path": "drivers/interconnect/qcom/sm8250.c",
        "kind": "SHADOW_EXTERNAL_MODULE",
        "module": "qnoc-kona.ko",
        "reason": (
            "Uncompiled upstream sm8250.c interconnect driver; live device loads qnoc-kona.ko "
            "from msm-kernel (drivers/interconnect/qcom/kona.c)."
        ),
    },
    {
        "shadow_path": "drivers/regulator/qcom-rpmh-regulator.c",
        "kind": "SHADOW_EXTERNAL_MODULE",
        "module": "rpmh-regulator.ko",
        "reason": (
            "Uncompiled upstream qcom-rpmh-regulator.c; live device loads rpmh-regulator.ko "
            "from msm-kernel (drivers/regulator/rpmh-regulator.c)."
        ),
    },
    {
        "shadow_path": "drivers/iommu/arm/arm-smmu/",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "arm_smmu.ko",
        "reason": (
            "Uncompiled upstream arm-smmu; live device loads arm_smmu.ko built from "
            "kernel_sm8250_5.15/oplus/arm_smmu/."
        ),
    },
    {
        "shadow_path": "drivers/net/ethernet/qualcomm/rmnet/",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "rmnet.ko",
        "reason": (
            "Uncompiled upstream rmnet; live device loads rmnet.ko built from "
            "kernel_sm8250_5.15/oplus/baseband/rmnet/."
        ),
    },
    {
        "shadow_path": "drivers/rpmsg/qcom_glink_native.c",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "qcom_glink.ko",
        "reason": (
            "Uncompiled upstream qcom_glink_native.c; live device loads qcom_glink.ko "
            "built from kernel_sm8250_5.15/oplus/qcom_ipc/."
        ),
    },
    {
        "shadow_path": "drivers/rpmsg/qcom_glink_ssr.c",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "qcom_glink.ko",
        "reason": (
            "Uncompiled upstream qcom_glink_ssr.c; live device loads qcom_glink.ko "
            "built from kernel_sm8250_5.15/oplus/qcom_ipc/."
        ),
    },
    {
        "shadow_path": "drivers/remoteproc/qcom_sysmon.c",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "qcom_sysmon.ko",
        "reason": (
            "Uncompiled upstream qcom_sysmon.c; live device loads qcom_sysmon.ko "
            "built from kernel_sm8250_5.15/oplus/qcom_ipc/."
        ),
    },
    {
        "shadow_path": "drivers/soc/qcom/pdr_interface.c",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "pdr_interface.ko",
        "reason": (
            "Uncompiled upstream pdr_interface.c; live device loads pdr_interface.ko "
            "built from kernel_sm8250_5.15/oplus/qcom_ipc/."
        ),
    },
    {
        "shadow_path": "drivers/clk/qcom/camcc-sm8250.c",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "camcc-sm8250.ko",
        "reason": (
            "Uncompiled upstream camcc-sm8250.c; live device loads camcc-sm8250.ko "
            "built from kernel_sm8250_5.15/oplus/camera_aux/."
        ),
    },
    {
        "shadow_path": "drivers/clk/qcom/videocc-sm8250.c",
        "kind": "SHADOW_OPLUS_OVERRIDE",
        "module": "videocc-sm8250.ko",
        "reason": (
            "Uncompiled upstream videocc-sm8250.c; live device loads videocc-sm8250.ko "
            "built from kernel_sm8250_5.15/oplus/camera_aux/."
        ),
    },
]

# Known dynamic-variable or alias mappings inside kernel_sm8250_5.15/oplus/.
OPLUS_EXPLICIT_SOURCES: dict[str, tuple[str, list[str]]] = {
    "sm8250_mhi_pci": ("oplus/baseband/Kbuild", ["oplus/baseband/mhi_pci/pci_generic.c"]),
    "mhi_pci_generic": ("oplus/baseband/Kbuild", ["oplus/baseband/mhi_pci/pci_generic.c"]),
}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def norm_mod_name(name: str) -> str:
    stem = Path(name).name
    if stem.endswith(".ko"):
        stem = stem[:-3]
    return stem.replace("-", "_")


def parse_elf64_modinfo(data: bytes) -> dict[str, str]:
    """Extract key .modinfo fields from an ELF64 little-endian .ko blob."""
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
        return {}
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    if e_shoff == 0 or e_shnum == 0 or e_shstrndx >= e_shnum:
        return {}
    shstr_hdr = e_shoff + e_shstrndx * e_shentsize
    shstr_off, shstr_sz = struct.unpack_from("<QQ", data, shstr_hdr + 24)
    shstr = data[shstr_off : shstr_off + shstr_sz]
    out: dict[str, str] = {}
    for idx in range(e_shnum):
        hdr = e_shoff + idx * e_shentsize
        sh_name = struct.unpack_from("<I", data, hdr)[0]
        end = shstr.find(b"\x00", sh_name)
        sec_name = shstr[sh_name : (end if end != -1 else None)]
        if sec_name == b".modinfo":
            s_off, s_sz = struct.unpack_from("<QQ", data, hdr + 24)
            for item in data[s_off : s_off + s_sz].split(b"\x00"):
                if b"=" not in item:
                    continue
                k_b, v_b = item.split(b"=", 1)
                k = k_b.decode("utf-8", "replace")
                v = v_b.decode("utf-8", "replace")
                if k in ("vermagic", "scmversion", "srcversion", "intree", "name", "depends"):
                    out[k] = v
            break
    return out


def decompress_ramdisk(ramdisk: bytes) -> bytes:
    """Decompress gzip/concatenated-gzip, xz, or uncompressed CPIO ramdisk (strip #BOOTCONFIG)."""
    rd = ramdisk
    if rd.endswith(b"#BOOTCONFIG\n") and len(rd) > 20:
        bc_size, _bc_csum = struct.unpack_from("<II", rd, len(rd) - 20)
        if 20 + bc_size <= len(rd):
            rd = rd[: len(rd) - 20 - bc_size]
    if rd[:6] == b"070701":
        return rd
    if rd[:6] == b"\xfd7zXZ\x00":
        return lzma.decompress(rd)
    if rd[:2] == b"\x1f\x8b":
        out = bytearray()
        pos = 0
        while pos < len(rd):
            while pos < len(rd) and rd[pos] == 0:
                pos += 1
            if pos >= len(rd):
                break
            if rd[pos : pos + 2] == b"\x1f\x8b":
                decomp = zlib.decompressobj(16 + zlib.MAX_WBITS)
                out.extend(decomp.decompress(rd[pos:]))
                out.extend(decomp.flush())
                pos = len(rd) - len(decomp.unused_data)
            elif rd[pos : pos + 6] == b"070701":
                out.extend(rd[pos:])
                break
            else:
                break
        return bytes(out)
    raise ValueError(f"Unsupported ramdisk compression magic: {rd[:16]!r}")


def iter_cpio_newc(raw: bytes):
    """Yield (name, bytes) entries from one or more concatenated SVR4 newc CPIOs."""
    pos = 0
    total = len(raw)
    while pos + 110 <= total:
        while pos < total and raw[pos] == 0:
            pos += 1
        if pos + 110 > total:
            break
        if raw[pos : pos + 6] != b"070701":
            nxt = raw.find(b"070701", pos)
            if nxt == -1:
                break
            pos = nxt
        namesize = int(raw[pos + 94 : pos + 102], 16)
        filesize = int(raw[pos + 54 : pos + 62], 16)
        pos += 110
        name = raw[pos : pos + namesize - 1].decode("utf-8", "replace")
        pos = (pos + namesize + 3) & ~3
        data = raw[pos : pos + filesize]
        pos = (pos + filesize + 3) & ~3
        if name == "TRAILER!!!":
            continue
        yield name, data


def extract_boot_kos(boot_img: Path) -> dict[str, dict[str, Any]]:
    """Extract all .ko blobs and .modinfo metadata from an Android Boot v2 image."""
    if str(TOOLS_DIR) not in sys.path:
        sys.path.insert(0, str(TOOLS_DIR))
    import boot_v2  # noqa: E402

    parsed = boot_v2.parse_boot_v2(boot_img.read_bytes())
    raw_cpio = decompress_ramdisk(parsed.ramdisk)
    kos: dict[str, dict[str, Any]] = {}
    for entry_name, blob in iter_cpio_newc(raw_cpio):
        if not entry_name.endswith(".ko"):
            continue
        base = PurePosixPath(entry_name).name
        mi = parse_elf64_modinfo(blob)
        kos[base] = {
            "name": base,
            "path": entry_name,
            "sha256": sha256_bytes(blob),
            "size_bytes": len(blob),
            "vermagic": mi.get("vermagic", ""),
            "scmversion": mi.get("scmversion", ""),
            "srcversion": mi.get("srcversion", ""),
            "intree": mi.get("intree", "") == "Y",
        }
    return kos


def extract_vendor_kos(vendor_img: Path, extract_erofs: Path) -> dict[str, dict[str, Any]]:
    """Extract all lib/modules/5.15/**/*.ko blobs from an EROFS vendor image."""
    kos: dict[str, dict[str, Any]] = {}
    with tempfile.TemporaryDirectory(prefix="sm8250_prov_") as tmpdir:
        subprocess.run(
            [str(extract_erofs), "-x", "-i", str(vendor_img), "-o", tmpdir, "-T0"],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        root = Path(tmpdir)
        for path in sorted(root.rglob("*.ko")):
            rel = path.relative_to(root).as_posix()
            marker = "lib/modules/5.15/"
            pos = rel.find(marker)
            if pos == -1:
                continue
            norm_rel = rel[pos:]
            blob = path.read_bytes()
            mi = parse_elf64_modinfo(blob)
            kos[path.name] = {
                "name": path.name,
                "path": norm_rel,
                "sha256": sha256_bytes(blob),
                "size_bytes": len(blob),
                "vermagic": mi.get("vermagic", ""),
                "scmversion": mi.get("scmversion", ""),
                "srcversion": mi.get("srcversion", ""),
                "intree": mi.get("intree", "") == "Y",
            }
    return kos


def git_has_commit(repo: Path | None, short_hash: str, cache: dict[tuple[str, str], bool]) -> bool:
    if not short_hash or repo is None or not (repo / ".git").exists():
        return False
    key = (str(repo), short_hash)
    if key not in cache:
        proc = subprocess.run(
            ["git", "-C", str(repo), "cat-file", "-t", short_hash],
            capture_output=True,
            text=True,
        )
        cache[key] = proc.returncode == 0 and proc.stdout.strip() == "commit"
    return cache[key]


def extract_git_hashes(vermagic: str, scmversion: str) -> tuple[str, str]:
    vm_m = re.search(r"-g([0-9a-f]{7,16})", vermagic)
    scm_m = re.search(r"g([0-9a-f]{7,16})", scmversion)
    return (vm_m.group(1) if vm_m else "", scm_m.group(1) if scm_m else "")


def index_makefile_modules(root: Path, subdirs: list[str]) -> dict[str, list[tuple[str, list[str]]]]:
    """Index normalized module name -> [(makefile_rel, [source_files_rel])]."""
    index: dict[str, list[tuple[str, list[str]]]] = defaultdict(list)
    for sub in subdirs:
        base = root / sub
        if not base.exists():
            continue
        for mk in sorted(base.rglob("*")):
            if mk.name not in ("Makefile", "Kbuild"):
                continue
            rel_mk = mk.relative_to(root).as_posix()
            if rel_mk.startswith(("out/", ".git/", "scripts/", "tools/")):
                continue
            try:
                raw = mk.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            joined = re.sub(r"\\\n[ \t]*", " ", raw)
            # Strip inline comments cleanly
            lines = [ln.split("#", 1)[0] for ln in joined.splitlines()]
            composite: dict[str, list[str]] = defaultdict(list)
            for ln in lines:
                cm = re.match(
                    r"^\s*([A-Za-z0-9_.-]+)-(?:y|objs|m|\$\([^)]+\))\s*(?:\+|:)?=\s*(.+)$",
                    ln,
                )
                if cm:
                    stem = cm.group(1)
                    for tok in cm.group(2).split():
                        if tok.endswith(".o") and "$" not in tok:
                            composite[stem].append(tok[:-2])
            for ln in lines:
                om = re.match(r"^\s*obj-(?:\$\([^)]+\)|m|y)\s*(?:\+|:)?=\s*(.+)$", ln)
                if not om:
                    continue
                for tok in om.group(1).split():
                    if not tok.endswith(".o") or "$" in tok:
                        continue
                    stem = tok[:-2]
                    srcs: list[str] = []
                    if stem in composite:
                        for obj_stem in composite[stem]:
                            for ext in (".c", ".S"):
                                cand = mk.parent / (obj_stem + ext)
                                if cand.exists():
                                    srcs.append(cand.relative_to(root).as_posix())
                                    break
                    else:
                        for ext in (".c", ".S"):
                            cand = mk.parent / (stem + ext)
                            if cand.exists():
                                srcs.append(cand.relative_to(root).as_posix())
                                break
                    index[stem.replace("-", "_")].append((rel_mk, sorted(set(srcs))))
    return index


def compare_shadow_files(
    this_repo: Path,
    external_repo: Path | None,
    candidate_rel_files: list[str],
) -> tuple[list[str], str]:
    """Return (shadow_files_in_this_repo, shadow_status)."""
    if not candidate_rel_files:
        return [], "NONE"
    shadows: list[str] = []
    diverged = 0
    identical = 0
    for rel in candidate_rel_files:
        p_this = this_repo / rel
        if not p_this.is_file():
            continue
        shadows.append(rel)
        if external_repo is not None:
            p_ext = external_repo / rel
            if p_ext.is_file():
                if p_this.read_bytes() == p_ext.read_bytes():
                    identical += 1
                else:
                    diverged += 1
    if not shadows:
        return [], "NONE"
    if diverged > 0:
        return sorted(set(shadows)), "DIVERGED"
    if identical > 0:
        return sorted(set(shadows)), "IDENTICAL"
    return sorted(set(shadows)), "PRESENT_UNCOMPARED"


def pick_best_makefile_hit(hits: list[tuple[str, list[str]]]) -> tuple[str, list[str]]:
    if not hits:
        return "", []
    # Prefer entry with non-empty resolved sources
    for mk_rel, srcs in hits:
        if srcs:
            return mk_rel, srcs
    return hits[0]


def classify_module(
    *,
    name: str,
    info: dict[str, Any],
    this_repo: Path,
    msm_kernel: Path | None,
    common_repo: Path | None,
    k515_core_kos: dict[str, str],
    k515_core_idx: dict[str, list[tuple[str, list[str]]]],
    k515_oplus_idx: dict[str, list[tuple[str, list[str]]]],
    k515_qcom_idx: dict[str, list[tuple[str, list[str]]]],
    msmk_idx: dict[str, list[tuple[str, list[str]]]],
    common_idx: dict[str, list[tuple[str, list[str]]]],
    git_cache: dict[tuple[str, str], bool],
) -> dict[str, Any]:
    norm = norm_mod_name(name)
    vm = info["vermagic"]
    scm = info["scmversion"]
    intree = info["intree"]
    vm_h, scm_h = extract_git_hashes(vm, scm)

    in_this = git_has_commit(this_repo, vm_h, git_cache) or git_has_commit(this_repo, scm_h, git_cache)
    in_msmk = git_has_commit(msm_kernel, vm_h, git_cache) or git_has_commit(msm_kernel, scm_h, git_cache)
    in_common = git_has_commit(common_repo, vm_h, git_cache)

    origin = "unknown"
    built_from_this_repo = False
    true_source_repo = "external"
    true_makefile = ""
    true_sources: list[str] = []
    shadow_files: list[str] = []
    shadow_status = "NONE"
    qcom_mk, qcom_srcs = pick_best_makefile_hit(k515_qcom_idx.get(norm, []))

    if in_this:
        built_from_this_repo = True
        true_source_repo = "kernel_sm8250_5.15"
        if intree or name in k515_core_kos:
            origin = "this_repo_core"
            true_makefile, true_sources = pick_best_makefile_hit(k515_core_idx.get(norm, []))
        elif qcom_mk or qcom_srcs:
            origin = "this_repo_qcom"
            true_makefile, true_sources = qcom_mk, qcom_srcs
            core_mk, core_srcs = pick_best_makefile_hit(k515_core_idx.get(norm, []))
            if core_srcs:
                shadow_files = core_srcs
                shadow_status = "QCOM_OVERRIDE"
        else:
            origin = "this_repo_oplus"
            if norm in OPLUS_EXPLICIT_SOURCES:
                true_makefile, true_sources = OPLUS_EXPLICIT_SOURCES[norm]
            else:
                true_makefile, true_sources = pick_best_makefile_hit(k515_oplus_idx.get(norm, []))
            # Check if an uncompiled upstream shadow exists in core tree for this oplus/ module
            core_mk, core_srcs = pick_best_makefile_hit(k515_core_idx.get(norm, []))
            if core_srcs:
                shadow_files = core_srcs
                shadow_status = "OPLUS_OVERRIDE"
    elif name == "kernelsu.ko":
        origin = "upstream_lkm"
        true_source_repo = "upstream:KernelSU"
    elif in_msmk or "8b939bbf6d30" in vm:
        origin = "msm_kernel"
        true_source_repo = "kernel_platform/msm-kernel"
        true_makefile, true_sources = pick_best_makefile_hit(msmk_idx.get(norm, []))
        if not true_sources and name == "oplus_mdmrst.ko":
            true_makefile = "drivers/soc/Makefile"
            true_sources = ["drivers/soc/oplus/mdmrst/"]
        shadow_files, shadow_status = compare_shadow_files(this_repo, msm_kernel, true_sources)
    elif in_common or "5f6c469e916c" in vm:
        if intree:
            origin = "common_intree"
            true_source_repo = "kernel_platform/common"
            true_makefile, true_sources = pick_best_makefile_hit(common_idx.get(norm, []))
            if not true_sources:
                true_makefile, true_sources = pick_best_makefile_hit(k515_core_idx.get(norm, []))
            shadow_files, shadow_status = compare_shadow_files(this_repo, common_repo, true_sources)
        else:
            msmk_mk, msmk_srcs = pick_best_makefile_hit(msmk_idx.get(norm, []))
            if msmk_mk or msmk_srcs:
                origin = "common_msm_src"
                true_source_repo = "kernel_platform/msm-kernel"
                true_makefile, true_sources = msmk_mk, msmk_srcs
                shadow_files, shadow_status = compare_shadow_files(this_repo, msm_kernel, true_sources)
            else:
                origin = "common_oot"
                true_source_repo = "external:qcom_or_oplus_oot"
                # Categorize common_oot sub-origin cleanly
                if name.endswith("_dlkm.ko"):
                    true_source_repo = "external:vendor/qcom/opensource/audio-kernel"
                elif name.startswith(("cnss_", "qca_cld3_", "wlan_firmware_")):
                    true_source_repo = "external:vendor/qcom/opensource/wlan"
                elif name == "btpower.ko":
                    true_source_repo = "external:vendor/qcom/opensource/bt-kernel"
                elif name.startswith(("oplus_", "oplusboot", "buildvariant", "device_info", "boot_mode", "touchpanel_")):
                    true_source_repo = "external:oplus/kernel"
                elif name in ("fx3_reboot_mode.ko", "qcom_dma_heap_probe.ko"):
                    true_source_repo = "external:sm8250_legacy_oot"

    rec = {
        "name": name,
        "built_from_this_repo": built_from_this_repo,
        "origin": origin,
        "vermagic": vm,
        "vermagic_commit": vm_h,
        "scmversion": scm,
        "scm_commit": scm_h,
        "intree": intree,
        "true_source_repo": true_source_repo,
        "true_makefile": true_makefile,
        "true_sources": true_sources,
        "shadow_files_in_this_repo": shadow_files,
        "shadow_status": shadow_status,
    }
    if not built_from_this_repo and (qcom_mk or qcom_srcs):
        rec["qcom_migration_makefile"] = qcom_mk
        rec["qcom_migration_sources"] = qcom_srcs
    return rec


def build_provenance(
    *,
    target: str,
    boot_img: Path,
    vendor_img: Path,
    extract_erofs: Path,
    this_repo: Path,
    msm_kernel: Path | None,
    common_repo: Path | None,
    findx3_boot: Path | None = None,
    findx3_vendor: Path | None = None,
) -> dict[str, Any]:
    boot_kos = extract_boot_kos(boot_img)
    vendor_kos = extract_vendor_kos(vendor_img, extract_erofs)

    out_core = this_repo / "out/core"
    k515_core_kos: dict[str, str] = {}
    if out_core.is_dir():
        for ko in out_core.rglob("*.ko"):
            rel = ko.relative_to(out_core).as_posix()
            if not rel.startswith("oplus-modules-"):
                k515_core_kos[ko.name] = rel

    core_subs = ["drivers", "net", "mm", "fs", "kernel", "sound", "crypto", "block", "lib", "arch"]
    k515_core_idx = index_makefile_modules(this_repo, core_subs)
    k515_oplus_idx = index_makefile_modules(this_repo, ["oplus"])
    k515_qcom_idx = index_makefile_modules(this_repo, ["qcom"])
    msmk_idx = index_makefile_modules(msm_kernel, core_subs) if (msm_kernel and msm_kernel.is_dir()) else {}
    common_idx = index_makefile_modules(common_repo, core_subs) if (common_repo and common_repo.is_dir()) else {}

    git_cache: dict[tuple[str, str], bool] = {}
    all_names = sorted(set(boot_kos) | set(vendor_kos))

    modules: list[dict[str, Any]] = []
    shadow_index: dict[str, dict[str, Any]] = {}

    for name in all_names:
        in_boot = name in boot_kos
        in_vendor = name in vendor_kos
        primary = boot_kos[name] if in_boot else vendor_kos[name]
        rec = classify_module(
            name=name,
            info=primary,
            this_repo=this_repo,
            msm_kernel=msm_kernel,
            common_repo=common_repo,
            k515_core_kos=k515_core_kos,
            k515_core_idx=k515_core_idx,
            k515_oplus_idx=k515_oplus_idx,
            k515_qcom_idx=k515_qcom_idx,
            msmk_idx=msmk_idx,
            common_idx=common_idx,
            git_cache=git_cache,
        )
        partitions: list[str] = []
        partition_paths: dict[str, str] = {}
        partition_sha256: dict[str, str] = {}
        if in_boot:
            partitions.append("boot")
            partition_paths["boot"] = boot_kos[name]["path"]
            partition_sha256["boot"] = boot_kos[name]["sha256"]
        if in_vendor:
            partitions.append("vendor")
            partition_paths["vendor"] = vendor_kos[name]["path"]
            partition_sha256["vendor"] = vendor_kos[name]["sha256"]
        rec["partitions"] = partitions
        rec["partition_paths"] = partition_paths
        rec["partition_sha256"] = partition_sha256
        rec["size_bytes"] = primary["size_bytes"]
        modules.append(rec)

        # Populate shadow_index from detected shadow files
        for sf in rec["shadow_files_in_this_repo"]:
            if rec["origin"] == "this_repo_qcom":
                kind = "SHADOW_QCOM_OVERRIDE"
            elif rec["built_from_this_repo"]:
                kind = "SHADOW_OPLUS_OVERRIDE"
            else:
                kind = "SHADOW_EXTERNAL_MODULE"
            shadow_index[sf] = {
                "kind": kind,
                "module": name,
                "origin": rec["origin"],
                "shadow_status": rec["shadow_status"],
                "true_source_repo": rec["true_source_repo"],
                "true_sources": rec["true_sources"],
                "vermagic": rec["vermagic"],
                "scmversion": rec["scmversion"],
            }

    # Merge explicit counterpart / runtime-override shadow rules
    mod_by_name = {m["name"]: m for m in modules}
    for rule in EXPLICIT_SHADOW_RULES:
        sp = rule["shadow_path"]
        m = mod_by_name.get(rule["module"])
        if not m:
            continue
        rule_kind = rule["kind"]
        if rule_kind == "SHADOW_EXTERNAL_MODULE" and m["origin"] == "this_repo_qcom":
            rule_kind = "SHADOW_QCOM_OVERRIDE"
        if rule_kind == "SHADOW_RUNTIME_OVERRIDDEN":
            sh_status = "RUNTIME_OVERRIDDEN"
        elif m["origin"] == "this_repo_qcom":
            sh_status = "QCOM_OVERRIDE"
        elif m["built_from_this_repo"]:
            sh_status = "OPLUS_OVERRIDE"
        else:
            sh_status = "COUNTERPART_DIVERGED"
        shadow_index[sp] = {
            "kind": rule_kind,
            "module": m["name"],
            "origin": m["origin"],
            "shadow_status": sh_status,
            "true_source_repo": m["true_source_repo"],
            "true_sources": m["true_sources"],
            "vermagic": m["vermagic"],
            "scmversion": m["scmversion"],
            "reason": rule["reason"],
        }

    # Summary counters
    origin_counts = Counter(m["origin"] for m in modules)
    boot_this = sum(1 for n in boot_kos if mod_by_name[n]["built_from_this_repo"])
    vendor_this = sum(1 for n in vendor_kos if mod_by_name[n]["built_from_this_repo"])
    unique_this = sum(1 for m in modules if m["built_from_this_repo"])
    overlap = sorted(set(boot_kos) & set(vendor_kos))

    def head_sha(repo: Path | None) -> str:
        if repo is None or not (repo / ".git").exists():
            return ""
        p = subprocess.run(["git", "-C", str(repo), "rev-parse", "HEAD"], capture_output=True, text=True)
        return p.stdout.strip() if p.returncode == 0 else ""

    qcom_staged = sorted(m["name"] for m in modules if m.get("qcom_migration_sources"))
    summary = {
        "unique_total": len(modules),
        "unique_built_from_this_repo": unique_this,
        "unique_external": len(modules) - unique_this,
        "boot_total": len(boot_kos),
        "boot_built_from_this_repo": boot_this,
        "boot_external": len(boot_kos) - boot_this,
        "vendor_total": len(vendor_kos),
        "vendor_built_from_this_repo": vendor_this,
        "vendor_external": len(vendor_kos) - vendor_this,
        "boot_vendor_overlap": overlap,
        "by_origin": dict(sorted(origin_counts.items())),
        "qcom_migrated_awaiting_image_pack": qcom_staged,
        "shadow_trap_entries": len(shadow_index),
    }

    cross_target: dict[str, Any] = {}
    if findx3_boot and findx3_vendor and findx3_boot.is_file() and findx3_vendor.is_file():
        fb = extract_boot_kos(findx3_boot)
        fv = extract_vendor_kos(findx3_vendor, extract_erofs)
        f_all = sorted(set(fb) | set(fv))
        f_this = 0
        f_origin_diffs: list[dict[str, Any]] = []
        for fn in f_all:
            finfo = fb[fn] if fn in fb else fv[fn]
            frec = classify_module(
                name=fn,
                info=finfo,
                this_repo=this_repo,
                msm_kernel=msm_kernel,
                common_repo=common_repo,
                k515_core_kos=k515_core_kos,
                k515_core_idx=k515_core_idx,
                k515_oplus_idx=k515_oplus_idx,
                k515_qcom_idx=k515_qcom_idx,
                msmk_idx=msmk_idx,
                common_idx=common_idx,
                git_cache=git_cache,
            )
            if frec["built_from_this_repo"]:
                f_this += 1
            km = mod_by_name.get(fn)
            if km and km["origin"] != frec["origin"]:
                f_origin_diffs.append(
                    {
                        "name": fn,
                        "kebab_origin": km["origin"],
                        "findx3_origin": frec["origin"],
                        "findx3_vermagic": frec["vermagic"],
                    }
                )
        cross_target["findx3"] = {
            "boot_image": findx3_boot.name,
            "boot_sha256": sha256_file(findx3_boot),
            "vendor_image": findx3_vendor.name,
            "vendor_sha256": sha256_file(findx3_vendor),
            "unique_total": len(f_all),
            "boot_total": len(fb),
            "vendor_total": len(fv),
            "unique_built_from_this_repo": f_this,
            "unique_external": len(f_all) - f_this,
            "only_in_kebab": sorted(set(all_names) - set(f_all)),
            "only_in_findx3": sorted(set(f_all) - set(all_names)),
            "origin_differences_vs_kebab": f_origin_diffs,
        }

    return {
        "schema": SCHEMA,
        "version": VERSION,
        "target": target,
        "baseline": {
            "repo_head": head_sha(this_repo),
            "msm_kernel_ref_commit": "8b939bbf6d3011c609584555ff690bd1f53af696",
            "common_ref_commit": head_sha(common_repo) or "5f6c469e916c",
            "boot_image": boot_img.name,
            "boot_sha256": sha256_file(boot_img),
            "vendor_image": vendor_img.name,
            "vendor_sha256": sha256_file(vendor_img),
        },
        "summary": summary,
        "modules": modules,
        "shadow_traps": dict(sorted(shadow_index.items())),
        "cross_target": cross_target,
    }


def render_markdown(doc: dict[str, Any]) -> str:
    s = doc["summary"]
    b = doc["baseline"]
    lines: list[str] = []
    lines.append("# SM8250 实机 5.15 `.ko` 模块来源清单与影子源码防误判指南")
    lines.append("")
    lines.append("> **机器可校验数据源**：`tools/sm8250/module_provenance.json`（schema `sm8250.module-provenance` v1）")
    lines.append(
        "> **审计铁律**：在修改或审计任何内核源码文件前，先运行 "
        "`python3 -B tools/sm8250/module_provenance.py check <path...>`；"
        "凡返回 `SHADOW_*`（退出码 `2`）的本仓上游文件，严禁作为实机运行逻辑依据。"
    )
    lines.append("")
    lines.append("## 1. 基线快照与汇总统计")
    lines.append("")
    lines.append(f"- **主审计目标**：`{doc['target']}`（`boot` = `{b['boot_image']}` `sha256:{b['boot_sha256'][:12]}`；`vendor` = `{b['vendor_image']}` `sha256:{b['vendor_sha256'][:12]}`）")
    lines.append(f"- **本仓参考 HEAD**：`{b['repo_head'][:12]}`（`out/core/.config` 为纯 GKI 核心，tree-in `.ko` 仅 `zram.ko` + `zsmalloc.ko` 2 个）")
    lines.append(f"- **下游参考基线**：`msm-kernel` `8b939bbf6d30` / `common` `{b['common_ref_commit'][:12]}`")
    lines.append("")
    lines.append("| 维度 | 总数 | 本仓编译 (`kernel_sm8250_5.15`) | 非本仓编译 | 非本仓占比 |")
    lines.append("|---|---:|---:|---:|---:|")
    lines.append(
        f"| **唯一 `.ko` 总计**（`boot`∩`vendor`: `{', '.join(s['boot_vendor_overlap'])}`） | **{s['unique_total']}** | **{s['unique_built_from_this_repo']}** | **{s['unique_external']}** | **{s['unique_external'] * 100.0 / s['unique_total']:.1f}%** |"
    )
    lines.append(
        f"| Boot Ramdisk（含 `kernelsu.ko`） | {s['boot_total']} | {s['boot_built_from_this_repo']} | {s['boot_external']} | {s['boot_external'] * 100.0 / s['boot_total']:.1f}% |"
    )
    lines.append(
        f"| Vendor `lib/modules/5.15/` | {s['vendor_total']} | {s['vendor_built_from_this_repo']} | {s['vendor_external']} | {s['vendor_external'] * 100.0 / s['vendor_total']:.1f}% |"
    )
    lines.append("")
    lines.append("### 按真实构建来源细分（191 唯一模块）")
    lines.append("")
    lines.append("| `origin` 分类 | 说明 | 数量 |")
    lines.append("|---|---|---:|")
    order = [
        "this_repo_core",
        "this_repo_oplus",
        "this_repo_qcom",
        "msm_kernel",
        "common_intree",
        "common_msm_src",
        "common_oot",
        "upstream_lkm",
    ]
    for key in order:
        cnt = s["by_origin"].get(key, 0)
        if cnt:
            lines.append(f"| `{key}` | {ORIGIN_LABELS[key]} | {cnt} |")
    lines.append("")
    if s.get("qcom_migrated_awaiting_image_pack"):
        staged_list = ", ".join(f"`{n}`" for n in s["qcom_migrated_awaiting_image_pack"])
        lines.append(
            f"- **已迁入 `qcom/` 待打包替换（{len(s['qcom_migrated_awaiting_image_pack'])} 个）**："
            f"{staged_list}（当前固定基线镜像仍为 donor 二进制；打包新镜像并重新执行 `generate` 后将自动归类为 `this_repo_qcom`）。"
        )
        lines.append("")

    fx3 = doc.get("cross_target", {}).get("findx3")
    if fx3:
        lines.append("### Find X3 (`findx3`) 交叉对比差异")
        lines.append("")
        lines.append(
            f"- `findx3` 基线（`{fx3['boot_image']}` + `{fx3['vendor_image']}`）共 **{fx3['unique_total']}** 个唯一 `.ko`："
            f"本仓编译 **{fx3['unique_built_from_this_repo']}**，非本仓 **{fx3['unique_external']}**。"
        )
        if fx3["origin_differences_vs_kebab"]:
            diffs = ", ".join(
                f"`{d['name']}` (`kebab={d['kebab_origin']}` vs `findx3={d['findx3_origin']}`)"
                for d in fx3["origin_differences_vs_kebab"]
            )
            lines.append(f"- **来源滞后差异**：{diffs}")
        if fx3["only_in_kebab"]:
            lines.append(f"- 仅 `kebab` 存在（{len(fx3['only_in_kebab'])}）：`{', '.join(fx3['only_in_kebab'])}`")
        lines.append("")

    lines.append("## 2. 影子源码防误判检查用法")
    lines.append("")
    lines.append("```sh")
    lines.append("# 1. 审计或改代码前检查单个/多个路径（命中影子陷阱返回退出码 2）")
    lines.append("python3 -B tools/sm8250/module_provenance.py check \\")
    lines.append("  drivers/clk/qcom/gcc-sm8250.c \\")
    lines.append("  drivers/pci/controller/dwc/pcie-qcom.c \\")
    lines.append("  oplus/cnss2/pci.c")
    lines.append("")
    lines.append("# 2. 按模块名反查实机 .ko 的真实来源与 vermagic")
    lines.append("python3 -B tools/sm8250/module_provenance.py check --module gcc-sm8250.ko pci_msm_drv.ko cnss2.ko")
    lines.append("")
    lines.append("# 3. 检查 git diff / 工作区改动是否误触未编译影子文件")
    lines.append("python3 -B tools/sm8250/module_provenance.py check --git-diff HEAD~1..HEAD")
    lines.append("")
    lines.append("# 4. 列出全部高危影子源码陷阱")
    lines.append("python3 -B tools/sm8250/module_provenance.py check --list-traps")
    lines.append("```")
    lines.append("")

    lines.append(f"## 3. 影子源码陷阱速查（共 {len(doc['shadow_traps'])} 条）")
    lines.append("")
    lines.append("以下本仓路径存在源码文件，但**实机实际运行的是外部 `.ko` 或 `oplus/` 模块**（审计这些路径会直接产生类似 P0-4 `gcc-sm8250.c` 的误判）：")
    lines.append("")
    lines.append("| 本仓影子路径 | 陷阱类型 | 实机实际模块 | 真实源码仓库 / 位置 |")
    lines.append("|---|---|---|---|")
    for sp, info in sorted(doc["shadow_traps"].items()):
        ts = ", ".join(info.get("true_sources", [])[:3])
        if len(info.get("true_sources", [])) > 3:
            ts += f" (+{len(info['true_sources']) - 3})"
        real_loc = f"`{info['true_source_repo']}`" + (f": `{ts}`" if ts else "")
        lines.append(f"| `{sp}` | `{info['kind']}` | `{info['module']}` | {real_loc} |")
    lines.append("")

    lines.append(f"## 4. 全部 {s['unique_total']} 个实机 `.ko` 完整来源清单")
    lines.append("")

    grouped: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for m in doc["modules"]:
        grouped[m["origin"]].append(m)

    for key in order:
        mods = grouped.get(key, [])
        if not mods:
            continue
        lines.append(f"### 4.{order.index(key) + 1} `{key}` — {ORIGIN_LABELS[key]}（{len(mods)} 个）")
        lines.append("")
        lines.append("| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |")
        lines.append("|---|---|---|---|---|---|")
        for m in mods:
            parts = "+".join(m["partitions"])
            vmc = m["vermagic_commit"] or "-"
            scm = m["scmversion"] or "-"
            src_str = m["true_source_repo"]
            if m["true_sources"]:
                first = m["true_sources"][0]
                more = f" (+{len(m['true_sources']) - 1})" if len(m["true_sources"]) > 1 else ""
                src_str = f"`{m['true_source_repo']}:{first}`{more}"
            elif m["true_makefile"]:
                src_str = f"`{m['true_source_repo']}:{m['true_makefile']}`"
            else:
                src_str = f"`{m['true_source_repo']}`"
            sh = m["shadow_status"]
            if m["shadow_files_in_this_repo"]:
                sh = f"`{sh}` ({len(m['shadow_files_in_this_repo'])})"
            lines.append(f"| `{m['name']}` | {parts} | `{vmc}` | `{scm}` | {src_str} | {sh} |")
        lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def normalize_rel_path(raw_path: str, repo: Path) -> str:
    p = Path(raw_path)
    if p.is_absolute():
        try:
            p = p.resolve().relative_to(repo.resolve())
        except ValueError:
            return raw_path
    return PurePosixPath(p.as_posix().lstrip("./")).as_posix()


def check_single_path(
    rel_path: str,
    manifest: dict[str, Any],
    repo: Path,
    kdir: Path | None,
) -> dict[str, Any]:
    traps: dict[str, dict[str, Any]] = manifest.get("shadow_traps", {})
    modules: list[dict[str, Any]] = manifest.get("modules", [])

    # 1. Exact or directory-prefix match against shadow_traps
    for sp, info in traps.items():
        if sp.endswith("/"):
            matched = rel_path == sp.rstrip("/") or rel_path.startswith(sp)
        else:
            matched = rel_path == sp
        if matched:
            return {
                "path": rel_path,
                "verdict": info["kind"],
                "exit_code": 2,
                "module": info["module"],
                "origin": info["origin"],
                "true_source_repo": info["true_source_repo"],
                "true_sources": info.get("true_sources", []),
                "vermagic": info.get("vermagic", ""),
                "reason": info.get("reason")
                or (
                    f"{rel_path} is an uncompiled shadow file in this repo; "
                    f"live device runs {info['module']} from {info['true_source_repo']}."
                ),
            }

    # 2. Active oplus/ or qcom/ module source in this repo
    if rel_path.startswith("oplus/"):
        matching_mods = [
            m["name"]
            for m in modules
            if m["origin"] == "this_repo_oplus"
            and (
                rel_path in m.get("true_sources", [])
                or (
                    m.get("true_makefile")
                    and rel_path.startswith(str(PurePosixPath(m["true_makefile"]).parent) + "/")
                )
            )
        ]
        return {
            "path": rel_path,
            "verdict": "ACTIVE_THIS_REPO_KO",
            "exit_code": 0,
            "modules": sorted(set(matching_mods)),
            "reason": (
                f"Active OOT source under oplus/ ({', '.join(sorted(set(matching_mods))) or 'oplus module tree'})."
            ),
        }

    if rel_path.startswith("qcom/"):
        deployed_exact = [
            m["name"]
            for m in modules
            if m["origin"] == "this_repo_qcom" and rel_path in m.get("true_sources", [])
        ]
        deployed_mods = deployed_exact or [
            m["name"]
            for m in modules
            if m["origin"] == "this_repo_qcom"
            and m.get("true_makefile")
            and rel_path.startswith(str(PurePosixPath(m["true_makefile"]).parent) + "/")
        ]
        if deployed_mods:
            return {
                "path": rel_path,
                "verdict": "ACTIVE_THIS_REPO_QCOM_KO",
                "exit_code": 0,
                "modules": sorted(set(deployed_mods)),
                "reason": (
                    f"Active QCOM DLKM source under qcom/ deployed as this_repo_qcom "
                    f"({', '.join(sorted(set(deployed_mods)))})."
                ),
            }
        staged_exact = [
            m["name"]
            for m in modules
            if m.get("qcom_migration_sources") and rel_path in m.get("qcom_migration_sources", [])
        ]
        staged_mods = staged_exact or [
            m["name"]
            for m in modules
            if m.get("qcom_migration_makefile")
            and rel_path.startswith(str(PurePosixPath(m["qcom_migration_makefile"]).parent) + "/")
        ]
        if staged_mods:
            return {
                "path": rel_path,
                "verdict": "STAGED_THIS_REPO_QCOM_KO",
                "exit_code": 0,
                "modules": sorted(set(staged_mods)),
                "reason": (
                    f"Migrated QCOM DLKM source under qcom/ ({', '.join(sorted(set(staged_mods)))}); "
                    "buildable via './build.sh qcom-modules' (pinned baseline image still holds donor .ko until repacked)."
                ),
            }
        return {
            "path": rel_path,
            "verdict": "ACTIVE_THIS_REPO_QCOM_KO",
            "exit_code": 0,
            "modules": [],
            "reason": "Shared QCOM DLKM build infrastructure or private header under qcom/.",
        }

    # 3. Active tree-in .ko from this repo (zram / zsmalloc)
    for m in modules:
        if m["origin"] == "this_repo_core" and rel_path in m.get("true_sources", []):
            return {
                "path": rel_path,
                "verdict": "ACTIVE_THIS_REPO_KO",
                "exit_code": 0,
                "module": m["name"],
                "origin": m["origin"],
                "reason": f"Compiled in-tree into deployed {m['name']} from out/core.",
            }

    # 4. Non-C/S files (tooling, boards, docs, build scripts)
    if rel_path.startswith(("tools/", "boards/", "Documentation/", "docs/")) or not rel_path.endswith((".c", ".S")):
        return {
            "path": rel_path,
            "verdict": "NON_SOURCE_OR_TOOLING",
            "exit_code": 0,
            "reason": "Header, config, doc, or tooling path (not a direct .o/.ko shadow trap).",
        }

    # 5. Check out/core/<path>.o for active vmlinux compilation
    if kdir is not None and kdir.is_dir():
        obj = kdir / (rel_path[:-2] + ".o")
        if obj.is_file():
            return {
                "path": rel_path,
                "verdict": "ACTIVE_CORE_VMLINUX",
                "exit_code": 0,
                "object_file": obj.relative_to(kdir).as_posix(),
                "reason": "Compiled into out/core vmlinux (verified via .o presence).",
            }
        return {
            "path": rel_path,
            "verdict": "UNCOMPILED_NOT_DEPLOYED",
            "exit_code": 1,
            "reason": (
                "No matching .o in out/core and not mapped to any deployed .ko; "
                "do not assume this file runs on device without checking runtime modules."
            ),
        }

    return {
        "path": rel_path,
        "verdict": "UNVERIFIED_NO_KDIR",
        "exit_code": 1,
        "reason": "Not in shadow_traps and --kdir out/core unavailable to confirm vmlinux .o compilation.",
    }


def check_module_name(mod_name: str, manifest: dict[str, Any]) -> dict[str, Any]:
    target_norm = norm_mod_name(mod_name)
    for m in manifest.get("modules", []):
        if norm_mod_name(m["name"]) == target_norm:
            res = {
                "query": mod_name,
                "found": True,
                "name": m["name"],
                "built_from_this_repo": m["built_from_this_repo"],
                "origin": m["origin"],
                "origin_label": ORIGIN_LABELS.get(m["origin"], m["origin"]),
                "partitions": m["partitions"],
                "vermagic": m["vermagic"],
                "scmversion": m["scmversion"],
                "true_source_repo": m["true_source_repo"],
                "true_sources": m["true_sources"],
                "shadow_files_in_this_repo": m["shadow_files_in_this_repo"],
                "shadow_status": m["shadow_status"],
            }
            if m.get("qcom_migration_sources"):
                res["qcom_migration_sources"] = m["qcom_migration_sources"]
            return res
    return {
        "query": mod_name,
        "found": False,
        "reason": "Module not present in pinned 191-module deployed inventory.",
    }


def cmd_generate(args: argparse.Namespace) -> int:
    repo = Path(args.repo).resolve()
    msm_kernel = Path(args.msm_kernel).resolve() if args.msm_kernel else None
    common_repo = Path(args.common).resolve() if args.common else None
    doc = build_provenance(
        target=args.target,
        boot_img=Path(args.boot).resolve(),
        vendor_img=Path(args.vendor).resolve(),
        extract_erofs=Path(args.extract_erofs).resolve(),
        this_repo=repo,
        msm_kernel=msm_kernel,
        common_repo=common_repo,
        findx3_boot=Path(args.findx3_boot).resolve() if args.findx3_boot else None,
        findx3_vendor=Path(args.findx3_vendor).resolve() if args.findx3_vendor else None,
    )
    json_out = Path(args.json_out)
    json_out.write_text(json.dumps(doc, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    if args.md_out:
        md_out = Path(args.md_out)
        md_out.write_text(render_markdown(doc), encoding="utf-8")
    s = doc["summary"]
    print(
        f"Generated {json_out} ({s['unique_total']} unique .ko: "
        f"{s['unique_built_from_this_repo']} this_repo, {s['unique_external']} external, "
        f"{s['shadow_trap_entries']} shadow traps)"
    )
    return 0


def cmd_check(args: argparse.Namespace) -> int:
    manifest_path = Path(args.manifest)
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    repo = Path(args.repo).resolve()
    kdir = Path(args.kdir).resolve() if args.kdir else (repo / "out/core")
    if not kdir.is_dir():
        kdir = None

    if args.summary:
        if args.json:
            print(json.dumps(manifest["summary"], indent=2, ensure_ascii=False))
        else:
            s = manifest["summary"]
            print(
                f"Target={manifest['target']} unique={s['unique_total']} "
                f"this_repo={s['unique_built_from_this_repo']} external={s['unique_external']} "
                f"shadow_traps={s['shadow_trap_entries']}"
            )
            for k, v in s["by_origin"].items():
                print(f"  {k:18s}: {v:3d}  ({ORIGIN_LABELS.get(k, k)})")
        return 0

    if args.list_traps:
        traps = manifest.get("shadow_traps", {})
        if args.json:
            print(json.dumps(traps, indent=2, ensure_ascii=False))
        else:
            print(f"Total shadow-source traps: {len(traps)}")
            for sp, info in sorted(traps.items()):
                print(f"  [{info['kind']:25s}] {sp:52s} -> {info['module']} ({info['true_source_repo']})")
        return 0

    paths_to_check: list[str] = [normalize_rel_path(p, repo) for p in args.paths]
    if args.git_diff:
        diff_cmd = ["git", "-C", str(repo), "diff", "--name-only", args.git_diff]
        proc = subprocess.run(diff_cmd, check=True, capture_output=True, text=True)
        paths_to_check.extend(
            normalize_rel_path(ln.strip(), repo) for ln in proc.stdout.splitlines() if ln.strip()
        )

    mod_results = [check_module_name(m, manifest) for m in (args.module or [])]
    path_results = [check_single_path(p, manifest, repo, kdir) for p in paths_to_check]

    if not mod_results and not path_results:
        print("error: provide source paths, --module, --git-diff, --list-traps, or --summary", file=sys.stderr)
        return 2

    max_rc = 0
    for r in path_results:
        if r["exit_code"] > max_rc:
            max_rc = r["exit_code"]
    for mr in mod_results:
        if not mr["found"]:
            max_rc = max(max_rc, 1)

    if args.json:
        print(
            json.dumps(
                {"paths": path_results, "modules": mod_results, "exit_code": max_rc},
                indent=2,
                ensure_ascii=False,
            )
        )
        return max_rc

    for r in path_results:
        print(f"[{r['verdict']}] {r['path']}")
        print(f"  {r['reason']}")
        if r.get("vermagic"):
            print(f"  deployed: {r['module']} | origin={r['origin']} | vermagic={r['vermagic']}")
        if r.get("true_sources"):
            preview = ", ".join(r["true_sources"][:4])
            if len(r["true_sources"]) > 4:
                preview += f" (+{len(r['true_sources']) - 4} more)"
            print(f"  true_src: {r['true_source_repo']}: {preview}")

    for mr in mod_results:
        if not mr["found"]:
            print(f"[NOT_FOUND] {mr['query']}: {mr['reason']}")
            continue
        tag = "THIS_REPO" if mr["built_from_this_repo"] else "EXTERNAL"
        print(
            f"[{tag}:{mr['origin']}] {mr['name']} ({'+'.join(mr['partitions'])}) -> {mr['true_source_repo']}"
        )
        print(f"  vermagic={mr['vermagic']} | scm={mr['scmversion'] or '-'}")
        if mr["true_sources"]:
            print(f"  sources={', '.join(mr['true_sources'][:4])}")
        if mr.get("qcom_migration_sources"):
            print(
                f"  qcom_migrated (awaiting repack): {', '.join(mr['qcom_migration_sources'][:4])}"
            )
        if mr["shadow_files_in_this_repo"]:
            print(
                f"  WARNING shadow files in this repo ({mr['shadow_status']}): "
                f"{', '.join(mr['shadow_files_in_this_repo'][:4])}"
            )

    return max_rc


def cmd_verify_images(args: argparse.Namespace) -> int:
    manifest = json.loads(Path(args.manifest).read_text(encoding="utf-8"))
    boot_kos = extract_boot_kos(Path(args.boot).resolve())
    vendor_kos = extract_vendor_kos(Path(args.vendor).resolve(), Path(args.extract_erofs).resolve())
    expected = {m["name"]: m for m in manifest["modules"]}

    findings: list[str] = []
    seen_names = set(boot_kos) | set(vendor_kos)
    for missing in sorted(set(expected) - seen_names):
        findings.append(f"MISSING: {missing}")
    for extra in sorted(seen_names - set(expected)):
        findings.append(f"EXTRA: {extra}")

    for name in sorted(seen_names & set(expected)):
        exp = expected[name]
        for part, table in (("boot", boot_kos), ("vendor", vendor_kos)):
            if part in exp["partition_sha256"]:
                if name not in table:
                    findings.append(f"MISSING_IN_{part.upper()}: {name}")
                elif table[name]["sha256"] != exp["partition_sha256"][part]:
                    findings.append(
                        f"SHA_CHANGED_{part.upper()}: {name} "
                        f"expected={exp['partition_sha256'][part][:12]} "
                        f"actual={table[name]['sha256'][:12]} "
                        f"vermagic={table[name]['vermagic']}"
                    )

    if findings:
        print(f"DRIFT DETECTED ({len(findings)} findings):")
        for f in findings:
            print(" ", f)
        return 1
    print(f"OK: {len(seen_names)} unique .ko modules match {args.manifest} 100%.")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    p_gen = sub.add_parser("generate", help="Generate provenance JSON and Markdown from images")
    p_gen.add_argument("--target", default="kebab", choices=["kebab", "findx3"])
    p_gen.add_argument("--boot", required=True, help="Boot v2 image path")
    p_gen.add_argument("--vendor", required=True, help="Vendor EROFS image path")
    p_gen.add_argument("--extract-erofs", required=True, help="Path to extract.erofs binary")
    p_gen.add_argument("--repo", default=str(DEFAULT_REPO), help="kernel_sm8250_5.15 repo root")
    p_gen.add_argument("--msm-kernel", default="", help="Optional kernel_platform/msm-kernel repo root")
    p_gen.add_argument("--common", default="", help="Optional kernel_platform/common repo root")
    p_gen.add_argument("--findx3-boot", default="", help="Optional Find X3 boot image for cross-target delta")
    p_gen.add_argument("--findx3-vendor", default="", help="Optional Find X3 vendor image for cross-target delta")
    p_gen.add_argument("--json-out", default=str(DEFAULT_MANIFEST))
    p_gen.add_argument("--md-out", default=str(DEFAULT_MARKDOWN))
    p_gen.set_defaults(func=cmd_generate)

    p_chk = sub.add_parser("check", help="Check source paths or module names for shadow-source traps")
    p_chk.add_argument("paths", nargs="*", help="Repo-relative (or absolute) source paths to check")
    p_chk.add_argument("--module", nargs="+", help="One or more .ko module names to inspect")
    p_chk.add_argument("--git-diff", default="", help="Git diff revspec (e.g. HEAD~1..HEAD) to check")
    p_chk.add_argument("--list-traps", action="store_true", help="List all tracked shadow-source traps")
    p_chk.add_argument("--summary", action="store_true", help="Print module provenance summary")
    p_chk.add_argument("--manifest", default=str(DEFAULT_MANIFEST))
    p_chk.add_argument("--repo", default=str(DEFAULT_REPO))
    p_chk.add_argument("--kdir", default="", help="Core KDIR (default: <repo>/out/core)")
    p_chk.add_argument("--json", action="store_true", help="Emit JSON output")
    p_chk.set_defaults(func=cmd_check)

    p_ver = sub.add_parser("verify-images", help="Verify boot+vendor images against provenance manifest")
    p_ver.add_argument("--boot", required=True)
    p_ver.add_argument("--vendor", required=True)
    p_ver.add_argument("--extract-erofs", required=True)
    p_ver.add_argument("--manifest", default=str(DEFAULT_MANIFEST))
    p_ver.set_defaults(func=cmd_verify_images)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
