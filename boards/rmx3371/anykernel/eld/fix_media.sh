#!/system/bin/sh
# el-diablo: a 4.19 kernel leaves shared-storage items with owner media_rw and a
# group or mode that shuts the media service out. On 5.15 that service has its
# own user and reaches them only through the media_rw group, so photos and
# screenshots cannot be saved there. Give that group its normal access. Nothing
# is moved or deleted, and Android/data and Android/obb are left alone.
R=${1:-/data/media}; n=0
for u in "$R"/[0-9]*; do
  [ -d "$u/Android" ] || continue
  fm() { find "$u" \( -path "$u/Android/data" -o -path "$u/Android/obb" \) -prune -o -user 1023 "$@"; }
  c=$( { fm -type d \( ! -group 1023 -o ! -perm -2070 \) -print; fm -type f \( ! -group 1023 -o ! -perm -0060 \) -print; } 2>/dev/null | wc -l)
  [ "$c" -eq 0 ] && continue
  n=$((n + c))
  fm \( -type d -o -type f \) ! -group 1023 -exec chgrp 1023 {} + 2>/dev/null
  fm -type d ! -perm -2070 -exec chmod g+rwxs {} + 2>/dev/null
  fm -type f ! -perm -0060 -exec chmod g+rw {} + 2>/dev/null
done
echo "el-diablo: shared storage access fixed on $n items" > "${2:-/dev/kmsg}"
# ask for a rescan as the shell user (root is refused); a reboot also rescans
b=/data/adb/ksu/bin/busybox
[ "$n" -gt 0 ] && [ -x $b ] && $b setuidgid 2000 content call --uri content://media --method scan_volume --arg external_primary >/dev/null 2>&1
exit 0
