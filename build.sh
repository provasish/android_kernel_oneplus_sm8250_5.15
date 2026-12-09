#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Unified build & packaging entry point for SM8250 (Kona) Linux 5.15.
#
# Examples:
#   OPLUS_TARGET=findx3 ./build.sh info
#   OPLUS_TARGET=kebab  ./build.sh info
#   OPLUS_TARGET=kebab  ./build.sh modules
#   OPLUS_TARGET=kebab  ./build.sh extract-stock --boot /path/to/boot.img --dtbo /path/to/dtbo.img

set -euo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
OPLUS_TARGET="${OPLUS_TARGET:-findx3}"
JOBS="${JOBS:-$(nproc --all)}"

usage() {
	cat <<EOF
Usage: OPLUS_TARGET=<board> $0 <command> [args]

Supported OPLUS_TARGET boards:
  findx3    OPPO Find X3 (PEDM00, Project 20061, A-only)
  kebab     OnePlus 8T (KB2000, Project 19805, A/B)

Commands:
  info              Print resolved target and OPLUS_FEATURE_* matrix
  modules           Build enabled oplus/ kernel modules against shared KDIR
  extract-stock     Unpack stock boot.img and dtbo.img into stock/<target>/
  dt-migrate        Migrate stock 4.19 DTB to 5.15 and verify with fdtoverlay
  pack-boot         Assemble 5.15 boot.img from stock ramdisk + migrated DTB
  help              Show this message

Environment overrides:
  OPLUS_TARGET, KDIR, CLANG_PATH, JOBS
  OPLUS_FEATURE_SELINUX_ENFORCING, OPLUS_FEATURE_KSU, OPLUS_FEATURE_KMSG_WB
  OPLUS_FEATURE_TOUCH_SYNA, OPLUS_FEATURE_TOUCH_SEC
  OPLUS_FEATURE_CHG_2S_65W, OPLUS_FEATURE_CHG_1S_30W, OPLUS_FEATURE_WIRELESS_CHG
  OPLUS_FEATURE_TRI_STATE_KEY, OPLUS_FEATURE_PM8008
EOF
}

eval_env() {
	make -s --no-print-directory -f - <<EOF
include ${ROOT_DIR}/OplusKernelEnvConfig.mk
print-env:
	@echo "OPLUS_TARGET=\$(OPLUS_TARGET)"
	@echo "OPLUS_BOARD_NAME=\$(OPLUS_BOARD_NAME)"
	@echo "OPLUS_PROJECT_ID=\$(OPLUS_PROJECT_ID)"
	@echo "OPLUS_AB_SLOTS=\$(OPLUS_AB_SLOTS)"
	@echo "OPLUS_DTB_IDX=\$(OPLUS_DTB_IDX)"
	@echo "OPLUS_DTBO_IDX=\$(OPLUS_DTBO_IDX)"
	@echo "OPLUS_KMSG_WB_PART=\$(OPLUS_KMSG_WB_PART)"
	@echo "OPLUS_PANEL_FAMILY=\$(OPLUS_PANEL_FAMILY)"
	@echo "OPLUS_FEATURE_SELINUX_ENFORCING=\$(OPLUS_FEATURE_SELINUX_ENFORCING)"
	@echo "OPLUS_FEATURE_KSU=\$(OPLUS_FEATURE_KSU)"
	@echo "OPLUS_FEATURE_KMSG_WB=\$(OPLUS_FEATURE_KMSG_WB)"
	@echo "OPLUS_FEATURE_TOUCH_SYNA=\$(OPLUS_FEATURE_TOUCH_SYNA)"
	@echo "OPLUS_FEATURE_TOUCH_SEC=\$(OPLUS_FEATURE_TOUCH_SEC)"
	@echo "OPLUS_FEATURE_CHG_2S_65W=\$(OPLUS_FEATURE_CHG_2S_65W)"
	@echo "OPLUS_FEATURE_CHG_1S_30W=\$(OPLUS_FEATURE_CHG_1S_30W)"
	@echo "OPLUS_FEATURE_WIRELESS_CHG=\$(OPLUS_FEATURE_WIRELESS_CHG)"
	@echo "OPLUS_FEATURE_TRI_STATE_KEY=\$(OPLUS_FEATURE_TRI_STATE_KEY)"
	@echo "OPLUS_FEATURE_PM8008=\$(OPLUS_FEATURE_PM8008)"
EOF
}

cmd_info() {
	echo "=== SM8250 5.15 Resolved Configuration ==="
	eval_env
}

cmd_modules() {
	local kdir="${KDIR:-$ROOT_DIR}"
	if [[ -n "${CLANG_PATH:-}" ]]; then
		export PATH="${CLANG_PATH}:$PATH"
	fi
	make -C "${ROOT_DIR}/oplus" KDIR="$kdir" OPLUS_TARGET="$OPLUS_TARGET" -j"$JOBS" all
}

cmd_extract_stock() {
	local boot_img=""
	local dtbo_img=""
	while [[ $# -gt 0 ]]; do
		case "$1" in
		--boot) boot_img="$2"; shift 2 ;;
		--dtbo) dtbo_img="$2"; shift 2 ;;
		*) echo "Unknown arg: $1" >&2; exit 2 ;;
		esac
	done
	if [[ -z "$boot_img" ]]; then
		echo "error: --boot <boot.img> is required" >&2
		exit 2
	fi
	eval "$(eval_env)"
	python3 "${ROOT_DIR}/tools/sm8250/extract_stock.py" \
		--board "$OPLUS_TARGET" \
		--boot "$boot_img" \
		${dtbo_img:+--dtbo "$dtbo_img"} \
		--dtb-idx "$OPLUS_DTB_IDX" \
		--dtbo-idx "$OPLUS_DTBO_IDX" \
		--out "${ROOT_DIR}/stock/${OPLUS_TARGET}"
}

cmd_dt_migrate() {
	eval "$(eval_env)"
	local stock_dir="${ROOT_DIR}/stock/${OPLUS_TARGET}"
	local in_dtb="${stock_dir}/dtb.${OPLUS_DTB_IDX}.dtb"
	local in_dtbo="${stock_dir}/dtbo.${OPLUS_DTBO_IDX}.dtbo"
	local out_dir="${ROOT_DIR}/out/${OPLUS_TARGET}/dtb"
	if [[ ! -f "$in_dtb" ]]; then
		echo "error: missing $in_dtb (run extract-stock first)" >&2
		exit 2
	fi
	python3 "${ROOT_DIR}/tools/sm8250/dt_migrate.py" \
		--in-dtb "$in_dtb" \
		${in_dtbo:+$([[ -f "$in_dtbo" ]] && printf -- "--stock-dtbo %s" "$in_dtbo")} \
		--out-dtb "${out_dir}/kona-5.15-${OPLUS_TARGET}.dtb" \
		--report "${out_dir}/migration-report.json"
}

cmd_pack_boot() {
	local stock_boot=""
	local donor_boot=""
	local out_img=""
	while [[ $# -gt 0 ]]; do
		case "$1" in
		--stock-boot) stock_boot="$2"; shift 2 ;;
		--donor-boot) donor_boot="$2"; shift 2 ;;
		--out)        out_img="$2"; shift 2 ;;
		*) echo "Unknown arg: $1" >&2; exit 2 ;;
		esac
	done
	eval "$(eval_env)"
	local dtb="${ROOT_DIR}/out/${OPLUS_TARGET}/dtb/kona-5.15-${OPLUS_TARGET}.dtb"
	out_img="${out_img:-${ROOT_DIR}/out/${OPLUS_TARGET}/boot-${OPLUS_TARGET}-v1.img}"
	if [[ -z "$stock_boot" || -z "$donor_boot" ]]; then
		echo "error: --stock-boot and --donor-boot are required" >&2
		exit 2
	fi
	python3 "${ROOT_DIR}/tools/sm8250/pack_boot.py" \
		--board "$OPLUS_TARGET" \
		--stock-boot "$stock_boot" \
		--donor-boot "$donor_boot" \
		--dtb "$dtb" \
		--override-dir "${ROOT_DIR}/out/shared-ko" \
		--enforcing "$OPLUS_FEATURE_SELINUX_ENFORCING" \
		--out "$out_img" \
		--report "${out_img%.img}.validation.json"
}

cmd="${1:-help}"
shift || true

case "$cmd" in
info)          cmd_info ;;
modules)       cmd_modules "$@" ;;
extract-stock) cmd_extract_stock "$@" ;;
dt-migrate)    cmd_dt_migrate "$@" ;;
pack-boot)     cmd_pack_boot "$@" ;;
help|-h|--help) usage ;;
*)
	echo "Unknown command: $cmd" >&2
	usage >&2
	exit 2
	;;
esac
