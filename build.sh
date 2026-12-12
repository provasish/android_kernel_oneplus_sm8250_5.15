#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Unified build & packaging entry point for SM8250 (Kona) Linux 5.15.
#
# Examples:
#   OPLUS_TARGET=findx3 ./build.sh info
#   OPLUS_TARGET=kebab  ./build.sh info
#   CLANG_PATH=/path/to/clang-r450784e/bin KERNEL_OUT=/tmp/sm8250-core \
#     JOBS=10 ./build.sh core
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
  core              Build shared arm64 Image and modules in a fresh KERNEL_OUT
  modules           Build enabled oplus/ kernel modules against shared KDIR
  extract-stock     Unpack stock boot.img and dtbo.img into stock/<target>/
  dt-migrate        Migrate stock 4.19 DTB to 5.15 and verify with fdtoverlay
  pack-boot         Assemble 5.15 boot.img from stock ramdisk + migrated DTB
  help              Show this message

Environment overrides:
  OPLUS_TARGET, KDIR, CLANG_PATH, KERNEL_OUT, JOBS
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

cmd_core() {
	if [[ $# -ne 0 ]]; then
		echo "error: core does not accept positional arguments" >&2
		return 2
	fi
	if [[ -z "${CLANG_PATH:-}" ]]; then
		echo "error: CLANG_PATH must point to clang-r450784e/bin" >&2
		return 2
	fi
	if [[ ! -d "$CLANG_PATH" ]]; then
		echo "error: CLANG_PATH is not a directory: $CLANG_PATH" >&2
		return 2
	fi
	local clang_path
	clang_path="$(cd "$CLANG_PATH" && pwd -P)"
	if [[ ! "$clang_path" =~ ^/[A-Za-z0-9_./+-]+$ ]]; then
		echo "error: CLANG_PATH contains unsupported characters: $clang_path" >&2
		return 2
	fi
	export PATH="$clang_path:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
	for tool in clang clang++ ld.lld llvm-ar llvm-nm llvm-objcopy llvm-objdump \
		llvm-readelf llvm-strip; do
		if [[ ! -x "$clang_path/$tool" ]]; then
			echo "error: missing toolchain executable: $clang_path/$tool" >&2
			return 2
		fi
	done
	local clang_version
	clang_version="$("$clang_path/clang" --version | head -n 1)"
	if [[ "$clang_version" != *"14.0.7"* || "$clang_version" != *"r450784e"* ]]; then
		echo "error: expected clang 14.0.7 (r450784e), got: $clang_version" >&2
		return 2
	fi
	local target_triple
	target_triple="$("$clang_path/clang" --target=aarch64-linux-gnu -print-target-triple)"
	if [[ "$target_triple" != aarch64-* ]]; then
		echo "error: clang does not provide an AArch64 target: $target_triple" >&2
		return 2
	fi
	for tool in make git python3 perl openssl bc flex bison pahole \
		sha256sum awk sed find tee date head grep cat; do
		if ! command -v "$tool" >/dev/null 2>&1; then
			echo "error: required host tool is missing: $tool" >&2
			return 2
		fi
	done
	if [[ ! "$JOBS" =~ ^[1-9][0-9]*$ ]]; then
		echo "error: JOBS must be a positive integer: $JOBS" >&2
		return 2
	fi

	local requested_out="${KERNEL_OUT:-$ROOT_DIR/out/core}"
	if [[ "$requested_out" != /* ]]; then
		requested_out="$ROOT_DIR/$requested_out"
	fi
	if [[ ! "$requested_out" =~ ^/[A-Za-z0-9_./+-]+$ ]]; then
		echo "error: KERNEL_OUT contains shell-sensitive characters: $requested_out" >&2
		return 2
	fi
	local dirty
	dirty="$(git -C "$ROOT_DIR" status --porcelain --untracked-files=all)"
	if [[ -n "$dirty" ]]; then
		echo "error: source worktree must be clean before building core" >&2
		printf '%s\n' "$dirty" >&2
		return 2
	fi
	mkdir -p "$requested_out"
	local out_dir
	out_dir="$(cd "$requested_out" && pwd -P)"
	if [[ ! "$out_dir" =~ ^/[A-Za-z0-9_./+-]+$ ]]; then
		echo "error: resolved KERNEL_OUT contains shell-sensitive characters: $out_dir" >&2
		return 2
	fi
	case "$out_dir" in
	"$ROOT_DIR"|"$ROOT_DIR/"*)
		case "$out_dir" in
		"$ROOT_DIR/out"|"$ROOT_DIR/out/"*) ;;
		*)
			echo "error: in-tree O= is allowed only under $ROOT_DIR/out" >&2
			return 2
			;;
		esac
		;;
	esac
	if [[ -n "$(find "$out_dir" -mindepth 1 -maxdepth 1 -print -quit)" ]]; then
		echo "error: KERNEL_OUT must be empty; select a fresh directory: $out_dir" >&2
		return 2
	fi
	local build_log="$out_dir/build.log"
	exec > >(tee "$build_log") 2>&1
	export ARCH=arm64 LLVM=1 LLVM_IAS=1 CROSS_COMPILE=aarch64-linux-gnu-
	local source_commit source_branch source_epoch build_timestamp
	local kernel_version build_start_epoch build_end_epoch build_elapsed_seconds
	source_commit="$(git -C "$ROOT_DIR" rev-parse HEAD)"
	source_branch="$(git -C "$ROOT_DIR" branch --show-current)"
	source_epoch="$(git -C "$ROOT_DIR" show -s --format=%ct HEAD)"
	build_timestamp="$(date -u -d "@$source_epoch" '+%a %b %e %T UTC %Y')"
	kernel_version="$(make -s -C "$ROOT_DIR" kernelversion)"
	build_start_epoch="$(date +%s)"
	export SOURCE_DATE_EPOCH="$source_epoch"
	export KBUILD_BUILD_TIMESTAMP="$build_timestamp"
	export KBUILD_BUILD_USER=sm8250-builder
	export KBUILD_BUILD_HOST=kernel-build
	export KBUILD_BUILD_VERSION=1

	local defconfig="$ROOT_DIR/arch/arm64/configs/vendor/sm8250_515_defconfig"
	local defconfig_sha256
	defconfig_sha256="$(sha256sum "$defconfig" | awk '{print $1}')"
	echo "=== SM8250 shared core build ==="
	echo "source=$ROOT_DIR"
	echo "source_commit=$source_commit"
	echo "source_branch=$source_branch"
	echo "kernel_version=$kernel_version"
	echo "out=$out_dir"
	echo "build_log=$build_log"
	echo "path=$PATH"
	echo "clang_path=$clang_path"
	echo "clang_version=$clang_version"
	echo "target_triple=$target_triple"
	echo "ld_lld_version=$("$clang_path/ld.lld" --version)"
	echo "llvm_ar_version=$("$clang_path/llvm-ar" --version | head -n 1)"
	echo "llvm_nm_version=$("$clang_path/llvm-nm" --version | head -n 1)"
	echo "jobs=$JOBS"
	echo "defconfig_sha256=$defconfig_sha256"
	echo "SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH"
	echo "KBUILD_BUILD_TIMESTAMP=$KBUILD_BUILD_TIMESTAMP"
	echo "KBUILD_BUILD_USER=$KBUILD_BUILD_USER"
	echo "KBUILD_BUILD_HOST=$KBUILD_BUILD_HOST"
	cat > "$out_dir/build-metadata.txt" <<EOF
source_root=$ROOT_DIR
source_commit=$source_commit
source_branch=$source_branch
source_worktree_clean=true
kernel_version=$kernel_version
out=$out_dir
build_log=$build_log
path=$PATH
kernel_defconfig=vendor/sm8250_515_defconfig
defconfig_sha256=$defconfig_sha256
clang_path=$clang_path
clang_version=$clang_version
target_triple=$target_triple
arch=$ARCH
llvm=1
llvm_ias=1
cross_compile=$CROSS_COMPILE
jobs=$JOBS
source_date_epoch=$SOURCE_DATE_EPOCH
kbuild_build_timestamp=$KBUILD_BUILD_TIMESTAMP
kbuild_build_user=$KBUILD_BUILD_USER
kbuild_build_host=$KBUILD_BUILD_HOST
kbuild_build_version=$KBUILD_BUILD_VERSION
kmi_whitelist_expected_sha256=820d01975a373c60537c8a80ea48c24a859794360948e634619db93b07dfd02c
build_targets=Image modules
EOF

	local make_args=(
		make -C "$ROOT_DIR" O="$out_dir" ARCH=arm64 LLVM=1 LLVM_IAS=1
		CROSS_COMPILE=aarch64-linux-gnu- -j"$JOBS"
	)
	printf '\n=== vendor/sm8250_515_defconfig ===\n'
	"${make_args[@]}" vendor/sm8250_515_defconfig
	python3 "$ROOT_DIR/tools/sm8250/prepare_kmi_whitelist.py" --out-dir "$out_dir"
	printf '\n=== olddefconfig ===\n'
	"${make_args[@]}" olddefconfig
	for key in TRIM_UNUSED_KSYMS MODVERSIONS CFI_CLANG LTO_CLANG_THIN MODULES MODULE_SIG_ALL; do
		if ! grep -Fxq "CONFIG_${key}=y" "$out_dir/.config"; then
			echo "error: CONFIG_${key} must remain enabled in $out_dir/.config" >&2
			return 2
		fi
	done
	local expected_whitelist="CONFIG_UNUSED_KSYMS_WHITELIST=\"$out_dir/abi_symbollist.raw\""
	if ! grep -Fxq "$expected_whitelist" "$out_dir/.config"; then
		echo "error: O= whitelist path was not retained in .config" >&2
		return 2
	fi
	local config_sha256 whitelist_sha256
	config_sha256="$(sha256sum "$out_dir/.config" | awk '{print $1}')"
	whitelist_sha256="$(sha256sum "$out_dir/abi_symbollist.raw" | awk '{print $1}')"
	cat >> "$out_dir/build-metadata.txt" <<EOF
config_sha256=$config_sha256
kmi_whitelist_sha256=$whitelist_sha256
EOF
	echo "config_sha256=$config_sha256"
	echo "kmi_whitelist_sha256=$whitelist_sha256"

	printf '\n=== Image modules ===\n'
	"${make_args[@]}" Image modules
	build_end_epoch="$(date +%s)"
	build_elapsed_seconds="$((build_end_epoch - build_start_epoch))"
	local source_commit_after dirty_after
	source_commit_after="$(git -C "$ROOT_DIR" rev-parse HEAD)"
	dirty_after="$(git -C "$ROOT_DIR" status --porcelain --untracked-files=all)"
	if [[ "$source_commit_after" != "$source_commit" || -n "$dirty_after" ]]; then
		echo "error: source commit or clean state changed during the build" >&2
		printf 'start_commit=%s\nend_commit=%s\n' "$source_commit" "$source_commit_after" >&2
		printf '%s\n' "$dirty_after" >&2
		return 1
	fi

	local artifact
	for artifact in \
		arch/arm64/boot/Image \
		vmlinux \
		vmlinux.symvers \
		Module.symvers \
		include/config/kernel.release; do
		if [[ ! -s "$out_dir/$artifact" ]]; then
			echo "error: expected core artifact is missing or empty: $out_dir/$artifact" >&2
			return 1
		fi
	done
	{
		cd "$out_dir"
		sha256sum \
			arch/arm64/boot/Image \
			vmlinux \
			vmlinux.symvers \
			Module.symvers \
			include/config/kernel.release \
			.config \
			abi_symbollist.raw > SHA256SUMS
	}
	cat >> "$out_dir/build-metadata.txt" <<EOF
kernel_release=$(cat "$out_dir/include/config/kernel.release")
source_commit_after=$source_commit_after
source_worktree_clean_after_build=true
build_elapsed_seconds=$build_elapsed_seconds
completed_utc=$(date -u '+%Y-%m-%dT%H:%M:%SZ')
module_signing_key=generated under O=/certs; local build artifact only
EOF
	echo "kernel_release=$(cat "$out_dir/include/config/kernel.release")"
	echo "build_elapsed_seconds=$build_elapsed_seconds"
	echo "artifacts=$out_dir"
	echo "SHA256SUMS=$out_dir/SHA256SUMS"
	cat "$out_dir/SHA256SUMS"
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
core)          cmd_core "$@" ;;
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
