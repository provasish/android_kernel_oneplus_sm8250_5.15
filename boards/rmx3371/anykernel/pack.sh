#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Pack a recovery-flashable AnyKernel3 zip for RMX3371 / RE54E4L1.
# Builds nothing and flashes nothing. See README.md next to this script.
set -euo pipefail

usage() {
	echo "usage: ${0##*/} --ak3 DIR --image FILE --dtb FILE --modules DIR --out FILE.zip [--strip LLVM_STRIP] [--variant ksu|noksu]" >&2
	exit 2
}

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ak3='' image='' dtb='' modules='' out='' strip='' variant=ksu
while [ $# -gt 0 ]; do
	[ $# -ge 2 ] || usage
	case "$1" in
	--ak3) ak3=$2 ;;
	--image) image=$2 ;;
	--dtb) dtb=$2 ;;
	--modules) modules=$2 ;;
	--out) out=$2 ;;
	--strip) strip=$2 ;;
	--variant) variant=$2 ;;
	*) usage ;;
	esac
	shift 2
done
[ -n "$ak3" ] && [ -n "$image" ] && [ -n "$dtb" ] && [ -n "$modules" ] && [ -n "$out" ] || usage
case "$variant" in ksu|noksu) ;; *) usage ;; esac
for f in "$ak3/tools/ak3-core.sh" "$ak3/META-INF/com/google/android/update-binary" "$image" "$dtb"; do
	[ -s "$f" ] || { echo "error: missing $f" >&2; exit 1; }
done
[ -d "$modules" ] || { echo "error: no such directory: $modules" >&2; exit 1; }
[ ! -e "$out" ] || { echo "error: $out already exists" >&2; exit 1; }
for t in depmod zip; do
	command -v $t >/dev/null || { echo "error: $t not found" >&2; exit 1; }
done
out=$(realpath -m "$out")

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
z=$work/zip
early=$z/ramdisk/lib/modules/5.15
late=$z/ramdisk/eld
mkdir -p "$early" "$late" "$z/patch" "$(dirname "$out")"
: > "$z/patch/placeholder"

cp -r "$ak3/META-INF" "$ak3/tools" "$ak3/LICENSE" "$z/"
cp "$here/anykernel.sh" "$here/banner" "$z/"
cp -r "$here/eld" "$z/"
if [ "$variant" = noksu ]; then
	: > "$z/eld/noksu"
	sed -i 's/^kernel\.string=.*/& (no KernelSU)/' "$z/anykernel.sh"
fi
cp "$image" "$z/Image"
cp "$dtb" "$z/dtb"
cp "$here/modules.load" "$early/"
cp "$here/modules.list" "$late/"

# copy_modules LIST DIR: the first word of each line is a module file name
copy_modules() {
	local ko missing=0
	while read -r ko _; do
		case "$ko" in ''|'#'*) continue ;; esac
		if [ ! -s "$modules/$ko" ]; then
			echo "error: missing module: $ko" >&2; missing=1; continue
		fi
		if [ -n "$strip" ]; then
			"$strip" --strip-debug -o "$2/$ko" "$modules/$ko"
		else
			cp "$modules/$ko" "$2/$ko"
		fi
	done < "$1"
	[ $missing -eq 0 ]
}
copy_modules "$here/modules.load" "$early"
copy_modules "$here/modules.list" "$late"

# depmod wants a full module tree; only modules.dep is needed on the phone.
# msm_kgsl reads the speed bin through nvmem, which depmod cannot see.
mkdir -p "$work/dep/lib/modules"
cp -r "$early" "$work/dep/lib/modules/5.15"
depmod -b "$work/dep" 5.15 2>/dev/null
sed -E '/^msm_kgsl\.ko:/s/$/ nvmem_qfprom.ko/' \
	"$work/dep/lib/modules/5.15/modules.dep" > "$early/modules.dep"

find "$z" -type d -exec chmod 755 {} +
find "$z" -type f -exec chmod 644 {} +
chmod 755 "$z/anykernel.sh"

(cd "$z" && zip -qr9 "$work/out.zip" .)
mv "$work/out.zip" "$out"
echo "packed: $out ($(grep -c . "$early/modules.dep") early modules, $(find "$late" -name '*.ko' | wc -l) late modules)"
