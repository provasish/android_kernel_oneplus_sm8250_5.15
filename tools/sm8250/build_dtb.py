#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and validate Linux 5.15 SM8250 (Kona) DTB from in-tree devicetree/ DTS."""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEVICETREE_ROOT = REPO_ROOT / "devicetree"

sys.path.insert(0, str(SCRIPT_DIR))
from dt_migrate import (  # noqa: E402
    PSCI_CPUIDLE_DEFAULT_APSS_PARAM,
    check_gpu_coresight_config,
    check_gpu_coresight_nodes,
    gate_migrated_dt,
    parse_dts,
)
from target_identity import (  # noqa: E402
    parse_dts_metadata,
    profile_for,
    require_dts_identity,
    validate_environment,
)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def resolve_tool(explicit: str | None, name: str, fallbacks: tuple[Path, ...] = ()) -> str:
    if explicit:
        p = Path(explicit)
        if not (p.is_file() and os.access(p, os.X_OK)):
            raise SystemExit(f"GATE FAIL: specified {name} is not executable: {explicit}")
        return str(p)
    for cand in fallbacks:
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    found = shutil.which(name)
    if found:
        return found
    raise SystemExit(f"GATE FAIL: required tool '{name}' not found (pass --{name} or add to PATH)")


def build_dtb(
    *,
    board: str,
    out_dtb: Path,
    report_path: Path | None = None,
    dtc_bin: str | None = None,
    cpp_bin: str | None = None,
    fdtoverlay_bin: str | None = None,
    stock_dtbo: Path | None = None,
    enable_psci_cpuidle: bool = False,
    cpuidle_apss_param: int | None = None,
    disable_gpu_coresight: bool = False,
    kernel_config: Path | None = None,
    kdir: Path | None = None,
) -> dict:
    if disable_gpu_coresight != (kernel_config is not None):
        raise ValueError("--disable-gpu-coresight and --kernel-config must be supplied together")
    if disable_gpu_coresight:
        check_gpu_coresight_config(board, kernel_config)
    if cpuidle_apss_param is not None and not enable_psci_cpuidle:
        raise ValueError("--cpuidle-apss-param requires --enable-psci-cpuidle")
    if cpuidle_apss_param is not None and not (0 <= cpuidle_apss_param <= 0xFFFFFFFF):
        raise ValueError(f"cpuidle_apss_param out of u32 range: {cpuidle_apss_param:#x}")
    if out_dtb.suffix != ".dtb":
        raise SystemExit("GATE FAIL: --out-dtb must use the .dtb suffix")

    profile = profile_for(board)
    validate_environment(board, profile)
    project_id = int(profile["project_id"])
    dts_entry = DEVICETREE_ROOT / "oplus" / str(project_id) / f"kona-v2.1-{project_id}.dts"
    if not dts_entry.is_file():
        raise SystemExit(f"GATE FAIL: missing in-tree DTS entry: {dts_entry}")

    dtc_fallbacks = []
    fdt_fallbacks = []
    if kdir:
        dtc_fallbacks.append(kdir / "scripts" / "dtc" / "dtc")
        fdt_fallbacks.append(kdir / "scripts" / "dtc" / "fdtoverlay")
    dtc_fallbacks.append(REPO_ROOT / "out" / "core" / "scripts" / "dtc" / "dtc")
    fdt_fallbacks.append(REPO_ROOT / "out" / "core" / "scripts" / "dtc" / "fdtoverlay")

    dtc = resolve_tool(dtc_bin, "dtc", tuple(dtc_fallbacks))
    cpp = resolve_tool(cpp_bin, "cpp")

    out_dtb.parent.mkdir(parents=True, exist_ok=True)
    pp_dts = out_dtb.with_suffix(".pp.dts")

    cpp_cmd = [
        cpp,
        "-nostdinc",
        "-undef",
        "-D__DTS__",
        "-x",
        "assembler-with-cpp",
        f"-I{DEVICETREE_ROOT / 'include'}",
        f"-I{REPO_ROOT / 'qcom' / 'include'}",
        f"-I{REPO_ROOT / 'include'}",
        f"-I{DEVICETREE_ROOT / 'qcom'}",
    ]
    if enable_psci_cpuidle:
        apss_val = (
            cpuidle_apss_param
            if cpuidle_apss_param is not None
            else PSCI_CPUIDLE_DEFAULT_APSS_PARAM
        )
        cpp_cmd.append("-DSM8250_ENABLE_PSCI_CPUIDLE")
        cpp_cmd.append(f"-DSM8250_CPUIDLE_APSS_PARAM=0x{apss_val:08x}")
    if disable_gpu_coresight:
        cpp_cmd.append("-DSM8250_DISABLE_GPU_CORESIGHT")
    cpp_cmd.extend([str(dts_entry), "-o", str(pp_dts)])

    subprocess.run(cpp_cmd, check=True)
    subprocess.run(
        [dtc, "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(out_dtb), str(pp_dts)],
        check=True,
    )

    output_dts = subprocess.check_output(
        [dtc, "-I", "dtb", "-O", "dts", str(out_dtb)],
        stderr=subprocess.DEVNULL,
        text=True,
    )
    metadata = parse_dts_metadata(output_dts)
    require_dts_identity(metadata, profile["stock"]["dtb"]["metadata"], "built DTB")
    root = parse_dts(output_dts)
    gate_migrated_dt(root, expect_psci_cpuidle=enable_psci_cpuidle)
    if disable_gpu_coresight:
        check_gpu_coresight_nodes(root, merged=False)

    fdt_status = "SKIPPED"
    merged_size = None
    stock_dtbo_sha = None
    if stock_dtbo is not None:
        if stock_dtbo.is_symlink() or not stock_dtbo.is_file():
            raise SystemExit(f"GATE FAIL: stock DTBO missing or symlink: {stock_dtbo}")
        fdtoverlay = resolve_tool(fdtoverlay_bin, "fdtoverlay", tuple(fdt_fallbacks))
        merged = out_dtb.with_name(out_dtb.stem + ".merged.dtb")
        subprocess.run([fdtoverlay, "-i", str(out_dtb), "-o", str(merged), str(stock_dtbo)], check=True)
        merged_dts = subprocess.check_output(
            [dtc, "-I", "dtb", "-O", "dts", str(merged)],
            stderr=subprocess.DEVNULL,
            text=True,
        )
        merged_root = parse_dts(merged_dts)
        if disable_gpu_coresight:
            check_gpu_coresight_nodes(merged_root, merged=True)
        fdt_status = "PASS"
        merged_size = merged.stat().st_size
        stock_dtbo_sha = sha256_file(stock_dtbo)

    report = {
        "schema_version": 2,
        "source_mode": "in-tree-dts",
        "target": board,
        "project_id": project_id,
        "ab_slots": profile["ab_slots"],
        "partition": profile["partition"],
        "dts_entry": str(dts_entry.relative_to(REPO_ROOT)),
        "out_dtb": str(out_dtb),
        "out_dtb_size": out_dtb.stat().st_size,
        "out_dtb_sha256": sha256_file(out_dtb),
        "out_dtb_metadata": metadata,
        "psci_cpuidle": {
            "enabled": enable_psci_cpuidle,
            **(
                {
                    "apss_off_param": f"0x{(cpuidle_apss_param if cpuidle_apss_param is not None else PSCI_CPUIDLE_DEFAULT_APSS_PARAM):08x}"
                }
                if enable_psci_cpuidle
                else {}
            ),
        },
        "gpu_coresight_disabled": disable_gpu_coresight,
        "kernel_config_sha256": sha256_file(kernel_config) if kernel_config else None,
        "fdtoverlay_check": fdt_status,
        "stock_dtbo_sha256": stock_dtbo_sha,
        "merged_dtb_size": merged_size,
    }
    if report_path is not None:
        if report_path.is_symlink():
            raise SystemExit(f"GATE FAIL: report path must not be a symlink: {report_path}")
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--board", required=True, choices=("findx3", "kebab"))
    ap.add_argument("--out-dtb", type=Path, help="defaults to out/<board>/dtb/kona-v2.1-<project_id>.dtb")
    ap.add_argument("--report", type=Path, help="defaults to dtb-report.json next to --out-dtb")
    ap.add_argument("--dtc", type=str)
    ap.add_argument("--cpp", type=str)
    ap.add_argument("--fdtoverlay", type=str)
    ap.add_argument("--stock-dtbo", type=Path, help="optional stock DTBO for fdtoverlay verification")
    ap.add_argument("--kdir", type=Path, help="optional core build O= directory for scripts/dtc lookup")
    ap.add_argument("--enable-psci-cpuidle", action="store_true")
    ap.add_argument("--cpuidle-apss-param", type=str, default=None)
    ap.add_argument("--disable-gpu-coresight", action="store_true")
    ap.add_argument("--kernel-config", type=Path)
    args = ap.parse_args()

    profile = profile_for(args.board)
    project_id = int(profile["project_id"])
    out_dtb = args.out_dtb or (REPO_ROOT / "out" / args.board / "dtb" / f"kona-v2.1-{project_id}.dtb")
    report_path = args.report or (out_dtb.parent / "dtb-report.json")
    apss_param = int(args.cpuidle_apss_param, 0) if args.cpuidle_apss_param is not None else None

    report = build_dtb(
        board=args.board,
        out_dtb=out_dtb,
        report_path=report_path,
        dtc_bin=args.dtc,
        cpp_bin=args.cpp,
        fdtoverlay_bin=args.fdtoverlay,
        stock_dtbo=args.stock_dtbo,
        enable_psci_cpuidle=args.enable_psci_cpuidle,
        cpuidle_apss_param=apss_param,
        disable_gpu_coresight=args.disable_gpu_coresight,
        kernel_config=args.kernel_config,
        kdir=args.kdir,
    )
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"error: {error}", file=sys.stderr)
        sys.exit(2)
