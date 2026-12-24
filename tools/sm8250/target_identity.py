#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Shared target, stock-input, and migration identity checks for SM8250."""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


PROFILE_PATH = Path(__file__).with_name("target_profiles.json")
BOARD_VARIABLES = {
    "OPLUS_BOARD_NAME": "board_name",
    "OPLUS_PROJECT_ID": "project_id",
    "OPLUS_AB_SLOTS": "ab_slots",
    "OPLUS_DTB_IDX": "dtb_index",
    "OPLUS_DTBO_IDX": "dtbo_index",
    "OPLUS_KMSG_WB_PART": "partition",
    "OPLUS_PANEL_FAMILY": "panel_family",
}
FEATURE_NAMES = (
    "OPLUS_FEATURE_SELINUX_ENFORCING",
    "OPLUS_FEATURE_KSU",
    "OPLUS_FEATURE_KMSG_WB",
    "OPLUS_FEATURE_HYBRIDSWAP",
    "OPLUS_FEATURE_TOUCH_SYNA",
    "OPLUS_FEATURE_TOUCH_SEC",
    "OPLUS_FEATURE_TOUCH_FOCAL",
    "OPLUS_FEATURE_CHG_2S_65W",
    "OPLUS_FEATURE_CHG_1S_30W",
    "OPLUS_FEATURE_WIRELESS_CHG",
    "OPLUS_FEATURE_TRI_STATE_KEY",
    "OPLUS_FEATURE_PM8008",
    "OPLUS_FEATURE_PXLW_IRIS5",
)
BOARD_CONFIG_NAMES = (
    "OPLUS_CAMERA_UAPI_PROFILE",
    "OPLUS_VENDOR_INIT_RC",
)


def fail(message):
    raise ValueError(message)


def load_profiles():
    try:
        data = json.loads(PROFILE_PATH.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        fail("cannot load target profile {}: {}".format(PROFILE_PATH, error))
    if data.get("schema_version") != 1 or not isinstance(data.get("targets"), dict):
        fail("unsupported or malformed target profile schema")
    if set(data["targets"]) != {"findx3", "kebab", "rmx3371"}:
        fail("target profile must define exactly findx3, kebab and rmx3371")
    return data["targets"]


def _board_mk_values(root, target):
    path = root / "boards" / target / "board.mk"
    if not path.is_file():
        fail("board configuration is missing: {}".format(path))
    values = {}
    pattern = re.compile(r"^\s*(OPLUS_[A-Z0-9_]+)\s*\?=\s*(\S+)\s*$")
    for line in path.read_text(encoding="utf-8").splitlines():
        match = pattern.match(line)
        if match:
            key, value = match.groups()
            values[key] = value
    return values


def profile_for(target, root=None):
    profiles = load_profiles()
    if target not in profiles:
        fail("unknown OPLUS_TARGET/board: {}".format(target))
    profile = profiles[target]
    root = root or Path(__file__).resolve().parents[2]
    expected = {
        "OPLUS_BOARD_NAME": str(profile["board_name"]),
        "OPLUS_PROJECT_ID": str(profile["project_id"]),
        "OPLUS_AB_SLOTS": str(profile["ab_slots"]),
        "OPLUS_DTB_IDX": str(profile["stock"]["dtb"]["index"]),
        "OPLUS_DTBO_IDX": str(profile["stock"]["dtbo"]["index"]),
        "OPLUS_KMSG_WB_PART": str(profile["partition"]),
        "OPLUS_PANEL_FAMILY": str(profile["panel_family"]),
    }
    board_values = _board_mk_values(root, target)
    for key, value in expected.items():
        if board_values.get(key) != value:
            fail(
                "{} disagrees with the verified target profile for {} "
                "(board.mk={!r}, profile={!r})".format(
                    key, target, board_values.get(key), value
                )
            )
    return profile


def validate_environment(target, profile=None):
    if os.environ.get("OPLUS_TARGET") not in (None, "", target):
        fail(
            "OPLUS_TARGET environment conflicts with explicit board {}".format(target)
        )
    profile = profile or profile_for(target)
    values = {
        "OPLUS_BOARD_NAME": profile["board_name"],
        "OPLUS_PROJECT_ID": profile["project_id"],
        "OPLUS_AB_SLOTS": profile["ab_slots"],
        "OPLUS_DTB_IDX": profile["stock"]["dtb"]["index"],
        "OPLUS_DTBO_IDX": profile["stock"]["dtbo"]["index"],
        "OPLUS_KMSG_WB_PART": profile["partition"],
        "OPLUS_PANEL_FAMILY": profile["panel_family"],
    }
    for variable, field in BOARD_VARIABLES.items():
        if variable not in os.environ:
            continue
        expected = str(values[variable])
        if os.environ[variable] != expected:
            fail(
                "{}={} conflicts with {} profile value {!r}".format(
                    variable, os.environ[variable], target, expected
                )
            )
    return profile


def parse_dts_metadata(dts_text):
    result = {}
    prefixes = (
        "model",
        "oplus,dtsi_no",
        "qcom,msm-id",
        "qcom,board-id",
    )
    for line in dts_text.splitlines()[:80]:
        value = line.strip()
        for key in prefixes:
            if value.startswith(key + " ="):
                result[key] = value.split("=", 1)[1].strip().rstrip(";").strip('"')
    return result


def require_dts_identity(actual, expected, label):
    if not isinstance(actual, dict):
        fail("{} metadata is missing".format(label))
    for key, value in expected.items():
        if actual.get(key) != value:
            fail(
                "{} identity mismatch at {}: expected {!r}, found {!r}".format(
                    label, key, value, actual.get(key)
                )
            )


def stock_identity_payload(summary):
    keys = (
        "target",
        "device_model",
        "board_name",
        "project_id",
        "ab_slots",
        "partition",
        "boot_container",
        "dtb",
        "dtbo_container",
        "dtbo",
    )
    return {key: summary[key] for key in keys}


def stock_identity_sha256(summary):
    encoded = json.dumps(
        stock_identity_payload(summary),
        sort_keys=True,
        separators=(",", ":"),
        ensure_ascii=True,
    ).encode("ascii")
    return hashlib.sha256(encoded).hexdigest()


def _validate_component(component, allowed, label):
    if not isinstance(component, dict):
        fail("{} container identity is missing".format(label))
    match = next(
        (
            item
            for item in allowed
            if component.get("id") == item["id"]
            and component.get("sha256") == item["sha256"]
            and component.get("size") == item["size"]
        ),
        None,
    )
    if match is None:
        fail("{} container is not in the verified target profile".format(label))


def archive_for(target):
    profile = profile_for(target)
    archives = profile.get("packaging_donors", [])
    if not isinstance(archives, list) or len(archives) != 1:
        fail("target {} must have exactly one pinned packaging archive".format(target))
    archive = archives[0]
    required = ("source_id", "sha256", "size", "kernel_sha256", "kernel_release",
                "ko_count", "modules_load_count", "modules_dep_count", "module_set")
    if not isinstance(archive, dict) or any(key not in archive for key in required):
        fail("target {} has an incomplete packaging archive identity".format(target))
    module_set = archive["module_set"]
    if not isinstance(module_set, dict) or any(
        key not in module_set for key in ("regular_file_count", "sha256", "canonicalization")
    ):
        fail("target {} has an incomplete normalized module-set identity".format(target))
    return dict(archive)


def validate_packaging_donor(path, target):
    path = Path(path)
    if path.is_symlink() or not path.is_file():
        fail("packaging donor is missing or is a symlink: {}".format(path))
    archive = archive_for(target)
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    sha256 = digest.hexdigest()
    size = path.stat().st_size
    if archive["sha256"] != sha256 or archive["size"] != size:
        fail("packaging donor does not match the pinned {} archive {}".format(
            target, archive["source_id"]
        ))
    return archive


def validate_stock_summary(path, target=None, check_environment=True):
    path = Path(path)
    if path.is_symlink() or not path.is_file():
        fail("stock summary is missing or is a symlink: {}".format(path))
    try:
        summary = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        fail("cannot read stock summary {}: {}".format(path, error))
    if not isinstance(summary, dict):
        fail("stock summary must be a JSON object")
    board = target or summary.get("target")
    if board not in ("findx3", "kebab"):
        fail("stock summary has an unknown target")
    profile = profile_for(board)
    if check_environment:
        validate_environment(board, profile)
    if summary.get("schema_version") != 1:
        fail("unsupported stock summary schema")
    if summary.get("target") != board:
        fail("stock summary target does not match the requested board")
    if summary.get("device_model") != profile["device_model"]:
        fail("stock summary device model does not match the target profile")
    if summary.get("board_name") != profile["board_name"]:
        fail("stock summary board name does not match the target profile")
    if summary.get("project_id") != profile["project_id"]:
        fail("stock summary project ID does not match the target profile")
    if summary.get("ab_slots") != profile["ab_slots"]:
        fail("stock summary slot topology does not match the target profile")
    if summary.get("partition") != profile["partition"]:
        fail("stock summary partition label does not match the target profile")

    stock = profile["stock"]
    _validate_component(summary.get("boot_container"), stock["boot_images"], "boot")
    _validate_component(summary.get("dtbo_container"), stock["dtbo_images"], "DTBO")
    if summary["boot_container"].get("header_version") != 2:
        fail("stock summary boot header version does not match Boot v2")
    if summary["boot_container"].get("page_size") != 4096:
        fail("stock summary boot page size is not the pinned 4096 bytes")
    if summary["dtbo_container"].get("entry_count") != stock["dtbo"]["count"]:
        fail("stock summary DTBO container entry count does not match the profile")
    for label in ("dtb", "dtbo"):
        actual = summary.get(label)
        expected = stock[label]
        if not isinstance(actual, dict):
            fail("stock summary {} selection is missing".format(label))
        for key in ("index", "count", "sha256", "size", "metadata"):
            if actual.get(key) != expected[key]:
                fail("stock summary {} {} mismatch".format(label, key))
        require_dts_identity(actual.get("metadata"), expected["metadata"], label)
    expected_id = stock_identity_sha256(summary)
    if summary.get("stock_identity_sha256") != expected_id:
        fail("stock summary identity digest mismatch")
    return summary, profile


def validate_migration_report(path, target, stock_summary, dtb_path=None, dtc=None):
    path = Path(path)
    if path.is_symlink() or not path.is_file():
        fail("migration report is missing or is a symlink: {}".format(path))
    try:
        report = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        fail("cannot read migration report {}: {}".format(path, error))
    if not isinstance(report, dict):
        fail("migration report must be a JSON object")
    schema_version = report.get("schema_version")
    if schema_version not in (1, 2):
        fail("unsupported migration report schema")
    if report.get("target") != target:
        fail("migration report target does not match the requested board")
    for key in ("project_id", "ab_slots", "partition"):
        if report.get(key) != stock_summary[key]:
            fail("migration report {} does not match the stock identity".format(key))
    if schema_version == 1:
        if report.get("fdtoverlay_check") != "PASS":
            fail("migration report does not record a passing stock-DTBO overlay check")
        if report.get("stock_identity_sha256") != stock_summary["stock_identity_sha256"]:
            fail("migration report belongs to a different stock identity")
        if report.get("input_dtb_sha256") != stock_summary["dtb"]["sha256"]:
            fail("migration report input DTB does not match the selected stock DTB")
        if report.get("input_dtbo_sha256") != stock_summary["dtbo"]["sha256"]:
            fail("migration report input DTBO does not match the selected stock overlay")
    else:
        if report.get("source_mode") != "in-tree-dts":
            fail("schema v2 DTB report must declare source_mode=in-tree-dts")
        # A standalone `build_dtb.py` invocation may omit the stock DTBO and
        # therefore records SKIPPED.  That artifact is useful for DT-only
        # development, but it is not a packable release input.  pack-boot
        # reaches this validator with the real DTB and stock identity, so a v2
        # report must prove that the target DTBO was actually applied.
        if report.get("fdtoverlay_check") != "PASS":
            fail("schema v2 DTB report must record a passing stock-DTBO overlay check")
        stock_dtbo = stock_summary.get("dtbo")
        if not isinstance(stock_dtbo, dict) or not isinstance(stock_dtbo.get("sha256"), str):
            fail("stock summary is missing the selected DTBO hash")
        if report.get("stock_dtbo_sha256") != stock_dtbo["sha256"]:
            fail("DTB report stock DTBO hash does not match the selected stock DTBO")
    output_hash = report.get("out_dtb_sha256")
    if not isinstance(output_hash, str) or not re.fullmatch(r"[0-9a-f]{64}", output_hash):
        fail("migration report output DTB hash is missing or malformed")
    if dtb_path is not None:
        dtb_path = Path(dtb_path)
        if dtb_path.is_symlink() or not dtb_path.is_file():
            fail("migrated DTB is missing or is a symlink: {}".format(dtb_path))
        digest = hashlib.sha256(dtb_path.read_bytes()).hexdigest()
        if digest != output_hash:
            fail("migrated DTB hash does not match its migration report")
        dtc = dtc or shutil.which("dtc")
        if not dtc or not os.access(dtc, os.X_OK):
            fail("dtc not found; set --dtc or add dtc to PATH")
        try:
            dts = subprocess.check_output(
                [dtc, "-I", "dtb", "-O", "dts", str(dtb_path)],
                stderr=subprocess.PIPE,
                text=True,
            )
        except subprocess.CalledProcessError as error:
            detail = error.stderr.strip() if isinstance(error.stderr, str) else ""
            fail("dtc could not decode migrated DTB: {}".format(detail))
        metadata = parse_dts_metadata(dts)
        expected = profile_for(target)["stock"]["dtb"]["metadata"]
        require_dts_identity(metadata, expected, "migrated DTB")
        require_dts_identity(report.get("out_dtb_metadata"), expected, "migration report")
        # Keep the pack gate coupled to the same structural checks used by
        # DTB/migration builders.  A matching hash and identity alone can
        # still describe an old DTB which lacks the runtime-required bridge.
        try:
            from dt_migrate import check_gpu_coresight_nodes, gate_migrated_dt, parse_dts

            root = parse_dts(dts)
            psci = report.get("psci_cpuidle")
            expect_psci = bool(psci.get("enabled")) if isinstance(psci, dict) else False
            gate_migrated_dt(root, expect_psci_cpuidle=expect_psci)
            if report.get("gpu_coresight_disabled"):
                check_gpu_coresight_nodes(root, merged=False)
        except SystemExit as error:
            fail(str(error))
        except (KeyError, TypeError, ValueError) as error:
            fail("migrated DTB structural gate failed: {}".format(error))
    return report


def print_profiles():
    for target, profile in sorted(load_profiles().items()):
        print(
            "{}: model={} project={} slots={} partition={} dtb={} dtbo={}".format(
                target,
                profile["device_model"],
                profile["project_id"],
                profile["ab_slots"],
                profile["partition"],
                profile["stock"]["dtb"]["index"],
                profile["stock"]["dtbo"]["index"],
            )
        )


def _feature_defaults(target):
    root = Path(__file__).resolve().parents[2]
    values = {}
    for path in (root / "OplusKernelEnvConfig.mk", root / "boards" / target / "board.mk"):
        if not path.is_file():
            fail("feature configuration is missing: {}".format(path))
        for line in path.read_text(encoding="utf-8").splitlines():
            match = re.match(r"^\s*(OPLUS_FEATURE_[A-Z0-9_]+)\s*\?=\s*(\S+)\s*$", line)
            if match:
                name, value = match.groups()
                values[name] = value
    for name in FEATURE_NAMES:
        value = os.environ.get(name, values.get(name))
        if value not in ("yes", "no"):
            fail("{} must resolve to yes or no (found {!r})".format(name, value))
        values[name] = value
    return values


def print_target_info(target):
    profile = validate_environment(target)
    print("=== SM8250 5.15 Resolved Configuration ===")
    for name, value in (
        ("OPLUS_TARGET", target),
        ("OPLUS_BOARD_NAME", profile["board_name"]),
        ("OPLUS_PROJECT_ID", profile["project_id"]),
        ("OPLUS_AB_SLOTS", profile["ab_slots"]),
        ("OPLUS_DTB_IDX", profile["stock"]["dtb"]["index"]),
        ("OPLUS_DTBO_IDX", profile["stock"]["dtbo"]["index"]),
        ("OPLUS_KMSG_WB_PART", profile["partition"]),
        ("OPLUS_PANEL_FAMILY", profile["panel_family"]),
    ):
        print("{}={}".format(name, value))
    board_values = _board_mk_values(Path(__file__).resolve().parents[2], target)
    for name in BOARD_CONFIG_NAMES:
        value = os.environ.get(name, board_values.get(name))
        if value:
            print("{}={}".format(name, value))
    for name, value in _feature_defaults(target).items():
        print("{}={}".format(name, value))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--list", action="store_true", help="list read-only target profiles")
    parser.add_argument("--target", choices=("findx3", "kebab", "rmx3371"))
    parser.add_argument("--check-environment", action="store_true")
    parser.add_argument("--info", action="store_true", help="print resolved identity and feature matrix")
    args = parser.parse_args()
    if args.list:
        print_profiles()
        return
    if not args.target:
        parser.error("--target is required unless --list is used")
    profile = profile_for(args.target)
    if args.check_environment:
        validate_environment(args.target, profile)
    if args.info:
        print_target_info(args.target)
        return
    print(json.dumps(profile, indent=2, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        print("error: {}".format(error), file=sys.stderr)
        sys.exit(2)
