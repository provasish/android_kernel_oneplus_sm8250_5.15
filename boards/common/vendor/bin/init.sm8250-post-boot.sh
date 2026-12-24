#!/vendor/bin/sh
# Select the init action before touching any kernel-specific controls.
# The vendor.post_boot.parsed.* prefix has the vendor_mpctl_prop context.
KREL="$(uname -r)" || exit 1
case "$KREL" in
  4.19.*) echo "SKIP stock qcom-post-boot"; exit 0 ;;
  5.15.*)
    script=init.kernel.post_boot-kona.sh
    profile=$(getprop persist.vendor.sm8250.sched_profile)
    case "$profile" in
      A|B|C|UAG) ;;
      "") profile=C ;;
      *) echo "WARN invalid profile $profile"; profile=C ;;
    esac
    ;;
  6.18.*) script=init.kernel.post_boot-kona-6.18.sh; profile=mainline ;;
  *) echo "SKIP unrecognized kernel=$KREL"; exit 0 ;;
esac

if [ "$1" = --select ]; then
  # Keep the selection stable across the two nonblocking init services.
  setprop vendor.post_boot.parsed.sm8250.profile "$profile" || exit 1
  case "$profile" in
    A) mode=baseline ;;
    *) mode=tuned ;;
  esac
  setprop vendor.post_boot.parsed.sm8250.mode "$mode"
  exit $?
fi

if [ "$1" = --apply ]; then
  profile=$(getprop vendor.post_boot.parsed.sm8250.profile) || exit 1
  case "$KREL:$profile" in
    5.15.*:A|5.15.*:B|5.15.*:C|5.15.*:UAG|6.18.*:mainline) ;;
    *) exit 2 ;;
  esac
fi
case "$profile" in
  mainline) set -- ;;
  *) set -- "$profile" ;;
esac
dir=${0%/*}
[ "$dir" != "$0" ] || dir=/vendor/bin
"$dir/$script" "$@"
rc=$?
# parsed releases perfd after setup, even when a node check failed.
# Keep the child status independent of the completion notification.
case "$profile" in
  C) gov=walt ;;
  UAG) gov=uag ;;
  *) gov= ;;
esac
gov_ready=yes
if [ -n "$gov" ]; then
  for p in 0 4 7; do
    [ -d "/sys/devices/system/cpu/cpufreq/policy$p/$gov" ] || gov_ready=no
  done
  if [ "$gov_ready" != no ]; then
    setprop vendor.post_boot.parsed.sm8250.gov "$gov" || { [ "$rc" -ne 0 ] || rc=1; }
  fi
fi
setprop vendor.post_boot.parsed 1 || { [ "$rc" -ne 0 ] || rc=1; }
status=applied
if [ "$rc" -ne 0 ]; then
  status="failed-$rc"
fi
setprop vendor.post_boot.parsed.sm8250.result "$status" || { [ "$rc" -ne 0 ] || rc=1; }
exit "$rc"
