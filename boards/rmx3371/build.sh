#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build the RMX3371 / RE54E4L1 kernel and pack a recovery-flashable zip:
# core Image, every module, both device trees (21623 + 21733), AnyKernel3.
# With or without KernelSU. Flashes nothing.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
AK3_URL=https://github.com/provasish/AnyKernel3

usage() {
	cat <<EOF
Usage: ${0##*/} [--ksu | --no-ksu | --both] [options]

  --ksu            KernelSU built in (default)
  --no-ksu         no KernelSU
  --both           one zip of each

  --out DIR        build directory (default: out/rmx3371 in the kernel tree)
  --clang DIR      directory that holds clang (default: \$CLANG_PATH, then
                   ../clang-r416183b1/bin next to the kernel tree, then PATH)
  --ak3 DIR        AnyKernel3 checkout (default: \$AK3, then ../AnyKernel3,
                   then a fresh clone of $AK3_URL)
  --tag TEXT       extra text for the zip name, for example test45
  --config FILE    extra kernel config lines, may be given more than once
  --clean          delete this script's earlier build output first
  -j N             parallel jobs (default: number of CPUs)
  -h, --help       this text

The zips go to DIR/zip. An existing zip is never overwritten.
EOF
}

die() { echo "error: $*" >&2; exit 1; }
say() { echo; echo "=== $* ($(date +%H:%M:%S))"; }

variants=(ksu) out='' clang='' ak3=${AK3:-} tag='' clean=0 jobs=${JOBS:-$(nproc)}
extra_configs=()
while [ $# -gt 0 ]; do
	case "$1" in
	--ksu) variants=(ksu) ;;
	--no-ksu|--noksu) variants=(noksu) ;;
	--both) variants=(ksu noksu) ;;
	--clean) clean=1 ;;
	--out|--clang|--ak3|--tag|--config|-j)
		[ $# -ge 2 ] || die "$1 needs a value"
		case "$1" in
		--out) out=$2 ;;
		--clang) clang=$2 ;;
		--ak3) ak3=$2 ;;
		--tag) tag=$2 ;;
		--config) extra_configs+=("$(realpath -e "$2")") ;;
		-j) jobs=$2 ;;
		esac
		shift ;;
	-j*) jobs=${1#-j} ;;
	-h|--help) usage; exit 0 ;;
	*) usage >&2; die "unknown option: $1" ;;
	esac
	shift
done
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || die "bad job count: $jobs"
[[ "$tag" =~ ^[A-Za-z0-9._-]*$ ]] || die "bad tag: $tag"
OUT=$(realpath -m "${out:-$ROOT/out/rmx3371}")
[[ "$OUT" =~ ^/[A-Za-z0-9_./+-]+$ ]] || die "unusable build path (no spaces please): $OUT"

### tools
if [ -z "$clang" ]; then
	clang=${CLANG_PATH:-}
	[ -n "$clang" ] || { [ -x "$ROOT/../clang-r416183b1/bin/clang" ] && clang=$ROOT/../clang-r416183b1/bin; } || true
fi
if [ -n "$clang" ]; then
	[ -x "$clang/clang" ] || clang=$clang/bin
	[ -x "$clang/clang" ] || die "no clang in ${clang%/bin}"
	PATH=$(cd "$clang" && pwd):$PATH
fi
for t in clang ld.lld llvm-strip make python3 git tar bc bison flex cpp depmod zip; do
	command -v $t >/dev/null || die "$t not found"
done
clang_version=$(clang --version | head -1)
case "$clang_version" in
*r416183b*) ;;
*) echo "warning: tested only with clang r416183b1, this is: $clang_version" >&2 ;;
esac
[ -s "$ROOT/drivers/kernelsu/Kconfig" ] ||
	die "KernelSU sources are missing (needed for both kinds of build). Run: git submodule update --init KernelSU"
G=(git -c safe.directory='*' -C "$ROOT")
"${G[@]}" rev-parse HEAD >/dev/null || die "$ROOT is not a git checkout"

### KernelSU changes, only in place during the build
KSU_PATCH=$HERE/kernelsu-init-rules.diff
ksu_patch() { patch -s -p1 -d "$ROOT/KernelSU" "$@" -i "$KSU_PATCH"; }
ksu_patch -R -f --dry-run >/dev/null 2>&1 && ksu_patch -R # left by a killed run
ksu_patch -f --dry-run >/dev/null || die "$KSU_PATCH does not apply"
trap 'ksu_patch -R -f || echo "error: could not undo $KSU_PATCH" >&2' EXIT
ksu_patch
# do not call the kernel "dirty" because of it
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=submodule.KernelSU.ignore GIT_CONFIG_VALUE_0=dirty

### output directory
marker=$OUT/.rmx3371-build
if [ -d "$OUT" ] && [ ! -e "$marker" ] && [ -n "$(ls -A "$OUT")" ]; then
	die "$OUT is not empty and was not made by this script"
fi
mkdir -p "$OUT/log" "$OUT/zip"; : > "$marker"
if [ $clean = 1 ]; then
	rm -rf "${OUT:?}"/{core-ksu,core-noksu,src,mods-ksu,mods-noksu,ko-ksu,ko-noksu,dtb,log}
	mkdir -p "$OUT/log"
fi
if [ -z "$ak3" ]; then
	ak3=$ROOT/../AnyKernel3
	[ -d "$ak3" ] || ak3=$OUT/AnyKernel3
	[ -d "$ak3" ] || git clone -q --depth 1 "$AK3_URL" "$ak3"
fi
[ -s "$ak3/tools/ak3-core.sh" ] || die "no AnyKernel3 in $ak3"

zipname() { # variant
	local n=KSU; [ "$1" = ksu ] || n=noKSU
	echo "$OUT/zip/RMX3371-$kver-El-Diablo${tag:+-$tag}-$n-AK3.zip"
}
kver=$(make -s -C "$ROOT" kernelversion)
for v in "${variants[@]}"; do
	[ ! -e "$(zipname "$v")" ] || die "$(zipname "$v") already exists; use --tag or move it away"
done

MK=(ARCH=arm64 LLVM=1 LLVM_IAS=1 CROSS_COMPILE=aarch64-linux-gnu-)

# quiet LOGFILE COMMAND...: keep the output in a file, show the errors only
quiet() {
	local log=$1; shift
	"$@" > "$log" 2>&1 && return 0
	{ grep -nE 'error:|Error [0-9]|undefined' "$log" || tail -15 "$log"; } | head -20 >&2
	echo "error: failed, full log: $log" >&2
	return 1
}

### core
kernel_config() { # variant
	local o=$OUT/core-$1 f line
	mkdir -p "$o"
	# exported symbols that must survive CONFIG_TRIM_UNUSED_KSYMS
	python3 -B - "$ROOT" "$o/abi_symbollist.raw" <<-'EOF'
	import hashlib, pathlib, sys
	root, out = map(pathlib.Path, sys.argv[1:])
	sys.path.insert(0, str(root / "tools/sm8250"))
	import prepare_kmi_whitelist as kmi
	names = kmi.read_symbols(root, kmi.read_kmi_paths(root / "build.config.gki.aarch64"))
	data = ("\n".join(names) + "\n").encode()
	if hashlib.sha256(data).hexdigest() != kmi.EXPECTED_SHA256:
	    sys.exit("error: the exported symbol list changed")
	# new names of listed functions since 5.15.227, used by our modules
	names += ["netif_napi_add_weight", "timer_delete", "timer_delete_sync"]
	data = ("\n".join(sorted(set(names))) + "\n").encode()
	if not out.exists() or out.read_bytes() != data:
	    out.write_bytes(data)
	EOF
	cp "$ROOT/arch/arm64/configs/vendor/sm8250_515_defconfig" "$o/.config.new"
	local parts=("$HERE/configs/common.config" "$HERE/configs/$1.config" ${extra_configs[@]+"${extra_configs[@]}"})
	cat "${parts[@]}" >> "$o/.config.new"
	echo "CONFIG_UNUSED_KSYMS_WHITELIST=\"$o/abi_symbollist.raw\"" >> "$o/.config.new"
	mv "$o/.config.new" "$o/.config"
	quiet "$OUT/log/config-$1.log" make -C "$ROOT" O="$o" "${MK[@]}" olddefconfig
	# Kconfig drops what it does not accept without a word, so look
	for f in "${parts[@]}"; do
		while read -r line; do
			case "$line" in
			CONFIG_*=n) ! grep -q "^${line%=n}=" "$o/.config" || die "config not accepted: $line" ;;
			CONFIG_*) grep -qxF "$line" "$o/.config" || die "config not accepted: $line" ;;
			'# CONFIG_'*' is not set')
				line=${line#\# }; ! grep -q "^${line%% *}=" "$o/.config" || die "config not accepted: # $line" ;;
			esac
		done < "$f"
	done
}

build_core() { # variant
	local o=$OUT/core-$1
	say "core kernel, $1"
	kernel_config "$1"
	# KernelSU looks for the installed headers when its Makefile is read
	quiet "$OUT/log/headers-$1.log" make -C "$ROOT" O="$o" "${MK[@]}" -j"$jobs" headers
	quiet "$OUT/log/core-$1.log" make -C "$ROOT" O="$o" "${MK[@]}" -j"$jobs" Image modules
	# when the exported symbol list changed, the first run recompiles the
	# exporting files too late for its own link of vmlinux
	quiet "$OUT/log/core-$1.2.log" make -C "$ROOT" O="$o" "${MK[@]}" -j"$jobs" Image modules
	case "$(cat "$o/include/config/kernel.release")" in
	*El-Diablo*) ;;
	*) die "the kernel release must contain El-Diablo, the helper scripts look for it" ;;
	esac
	echo "$(cat "$o/include/config/kernel.release"), $(stat -c %s "$o/arch/arm64/boot/Image") bytes"
}

### modules
# Every directory that has a module named in anykernel/modules.{load,list}
QCOM_DIRS=(base clk icc ipc_rproc misc pci perf pinctrl scm spmi storage usb)
OPLUS_DIRS=(arm_smmu audio aw8697 baseband boot_mode btpower camera camera_aux
	cdsp_boot charging cmdline_parser cnss2 device_info display dwc3_msm fw_update
	goodix_fp hans horae_shell_temp kgsl kmsg_wb mhi msm_vidc oplus_project
	qcom_ipc qrtr qseecom reboot_mode rq_stats sched_assist sensor
	sm8250_bt_wakeup_fix sm8250_pdc_wakeup sm8250_sleep_stats smcinvoke
	smp2p_sleepstate synx_cvp touchpanel_common touchscreen_v2 tp_custom
	usb_mtp usbpd)

# module_dir PASS KIND DIR: build one directory of the source copy
module_dir() {
	local pass=$1 kind=$2 d=$3 n=$2-$3 extra='' s
	local dest=$MODS/$n
	local common=(KDIR="$KO" CORE_SRC="$ROOT" OUT_MODS="$dest" "${MK[@]}" KBUILD_MODPOST_WARN=1)
	rm -rf "${dest:?}"; mkdir -p "$dest"
	# the second pass knows what every other directory exports
	if [ "$pass" = 2 ]; then
		for s in "$MODS"/symvers/*.symvers; do
			[ "$s" = "$MODS/symvers/$n.symvers" ] || extra+=" $s"
		done
	fi
	case $kind in
	qcom) quiet "$OUT/log/$n.$pass.log" make -j"$MJ" -C "$SRC/qcom" "${common[@]}" DONOR_SYMVERS= \
		KCFLAGS=-Wno-unknown-warning-option \
		OPLUS_TARGET=rmx3371 OPLUS_PROJECT_ID=21623 \
		QCOM_MODULES="$d" EXTRA_SYMVERS="$extra" all ;;
	oplus) quiet "$OUT/log/$n.$pass.log" make -j"$MJ" -C "$SRC/oplus" "${common[@]}" \
		KCFLAGS=-Wno-unknown-warning-option \
		OPLUS_TARGET=rmx3371 OPLUS_PROJECT_ID=21623 OPLUS_FEATURE_KMSG_WB=yes \
		OPLUS_MODULES="$d" EXTRA_SYMVERS="$extra" all ;;
	net) # the core has no cfg80211, so it is built as a module of its own
		quiet "$OUT/log/$n.$pass.log" make -j"$MJ" -C "$ROOT" O="$KO" M="$SRC/net/wireless" "${MK[@]}" \
			KBUILD_MODPOST_WARN=1 KBUILD_EXTRA_SYMBOLS="$extra" \
			CONFIG_CFG80211=m CONFIG_CFG80211_WEXT=y \
			KCFLAGS="-Wno-unknown-warning-option -DCONFIG_CFG80211_MODULE=1 -DCONFIG_CFG80211_WEXT=1 -DCONFIG_CFG80211_REQUIRE_SIGNED_REGDB=0" \
			modules &&
		cp "$SRC/net/wireless/cfg80211.ko" "$SRC/net/wireless/Module.symvers" "$dest/" ;;
	wlan) quiet "$OUT/log/$n.$pass.log" make -j"$MJ" -C "$SRC/qcom/wlan" "${common[@]}" \
		EXTRA_SYMVERS="$extra" ;;
	esac || return 1
}

module_pass() { # number
	local pass=$1 running=0 bad=0 job
	local list=(wlan:wlan)
	for job in audio camera display kgsl touchscreen_v2 cnss2; do list+=("oplus:$job"); done
	for job in "${OPLUS_DIRS[@]}"; do
		case " ${list[*]} " in *" oplus:$job "*) ;; *) list+=("oplus:$job") ;; esac
	done
	for job in "${QCOM_DIRS[@]}"; do list+=("qcom:$job"); done
	list+=(net:wireless)
	for job in "${list[@]}"; do
		if [ $running -ge "$MP" ]; then wait -n || bad=1; running=$((running - 1)); fi
		[ $bad = 0 ] || break
		module_dir "$pass" "${job%%:*}" "${job#*:}" &
		running=$((running + 1))
	done
	while [ $running -gt 0 ]; do wait -n || bad=1; running=$((running - 1)); done
	[ $bad = 0 ] || die "module build failed"
}

build_modules() { # variant
	local f n
	KO=$OUT/core-$1 SRC=$OUT/src MODS=$OUT/mods-$1
	MP=4; [ "$jobs" -ge 4 ] || MP=1
	MJ=$(((jobs + MP - 1) / MP + 1))
	say "modules, $1"
	# Built in a copy, so no object files end up in the kernel tree. Objects of
	# another core must not be reused, the Makefiles would not notice.
	if [ -e "$SRC" ] && ! cmp -s "$OUT/src.core" <(cat "$KO/vmlinux.symvers" "$KO/include/generated/autoconf.h"); then
		rm -rf "${SRC:?}"
	fi
	mkdir -p "$SRC"
	# leave out files that are deleted but not committed yet
	local paths=(OplusKernelEnvConfig.mk boards oplus qcom net/wireless)
	LC_ALL=C comm -z -23 <("${G[@]}" ls-files -z -- "${paths[@]}" | LC_ALL=C sort -zu) \
		<("${G[@]}" ls-files -dz -- "${paths[@]}" | LC_ALL=C sort -zu) |
		tar -C "$ROOT" --null -T - -cf - | tar -C "$SRC" -xf -
	cat "$KO/vmlinux.symvers" "$KO/include/generated/autoconf.h" > "$OUT/src.core"

	rm -rf "${MODS:?}"; mkdir -p "$MODS/symvers"
	module_pass 1
	# Some directories need each other's symbols. Collect them all, then link
	# again so that every import carries its version.
	for f in "$MODS"/*/Module.symvers; do
		n=$(basename "$(dirname "$f")"); [ ! -s "$f" ] || cp "$f" "$MODS/symvers/$n.symvers"
	done
	module_pass 2
	rm -rf "${OUT:?}/ko-$1"; mkdir -p "$OUT/ko-$1"
	find "$MODS" -name '*.ko' -exec cp -t "$OUT/ko-$1" {} +
	cp "$KO/drivers/block/zram/zram.ko" "$KO/mm/zsmalloc.ko" "$OUT/ko-$1/"
	echo "$(find "$OUT/ko-$1" -name '*.ko' | wc -l) modules built"
}

### device trees
build_dtb() { # variant
	local p
	say "device trees"
	rm -rf "${OUT:?}/dtb"; mkdir -p "$OUT/dtb"
	for p in 21623 21733; do
		quiet "$OUT/log/dtb-$p.log" python3 -B "$ROOT/tools/sm8250/build_dtb.py" --project $p \
			--dtc "$OUT/core-$1/scripts/dtc/dtc" \
			--out-dtb "$OUT/dtb/$p.dtb" --report "$OUT/dtb/$p.json"
	done
	cat "$OUT/dtb/21623.dtb" "$OUT/dtb/21733.dtb" > "$OUT/dtb/dtb"
}

first=${variants[0]}
for v in "${variants[@]}"; do build_core "$v"; done
modules_of=()
for v in "${variants[@]}"; do
	# KernelSU exports nothing, so the second core can normally share the modules
	if [ "$v" != "$first" ] && cmp -s "$OUT/core-$v/vmlinux.symvers" "$OUT/core-$first/vmlinux.symvers"; then
		echo "same exported symbols: $v uses the modules built for $first"
		modules_of+=("$first")
	else
		build_modules "$v"; modules_of+=("$v")
	fi
done
build_dtb "$first"

say "packing"
i=0
for v in "${variants[@]}"; do
	zip=$(zipname "$v")
	rm -f "$zip.unchecked"
	"$HERE/anykernel/pack.sh" --ak3 "$ak3" --image "$OUT/core-$v/arch/arm64/boot/Image" \
		--dtb "$OUT/dtb/dtb" --modules "$OUT/ko-${modules_of[$i]}" --variant "$v" \
		--strip "$(command -v llvm-strip)" --out "$zip.unchecked"
	python3 -B "$HERE/check_zip.py" "$zip.unchecked" --symvers "$OUT/core-$v/vmlinux.symvers" --variant "$v" ||
		die "the zip did not pass the checks, left as $zip.unchecked"
	mv "$zip.unchecked" "$zip"
	i=$((i + 1))
done
say "done"
for v in "${variants[@]}"; do sha256sum "$(zipname "$v")"; done
