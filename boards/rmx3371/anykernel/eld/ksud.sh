#!/system/bin/sh
# el-diablo stand-in for ksud, used until the KernelSU app installs the real one.
# The kernel starts /data/adb/ksud at each boot stage; without that file the
# el-diablo helper would never run. It runs only that script, and not if
# another root tool already ran it.
# leave init's process group like the real ksud does; otherwise init kills the
# background work below as soon as this script ends
for c in /acct /dev/cg2_bpf /sys/fs/cgroup /dev/memcg/apps; do
  [ "$c" = /dev/memcg/apps ] && [ "$(getprop ro.config.per_app_memcg)" = false ] && continue
  [ -e $c/cgroup.procs ] && echo $$ > $c/cgroup.procs
done 2>/dev/null
case "$1" in
  services)
    [ -d /dev/.eld-cam ] || sh /data/adb/service.d/load_cam.sh >/dev/null 2>&1 </dev/null & ;;
esac
exit 0
