#!/system/bin/sh
# el-diablo wrapper: work left for after boot. The camera modules come from the
# boot image; the original script only runs after them.
E=/data/adb/el-diablo
# Magisk and KernelSU may both start this; run it once per boot
mkdir /dev/.eld-cam 2>/dev/null || exit 0
case "$(uname -r)" in *El-Diablo*) k=1 ;; *) k=0 ;; esac
# These need parts of the 4.19 kernel or hardware that is not there (crash
# dumps, a laser sensor, the old modem data port) and restart for ever.
stop_dead() {
  for s in vendor.ss_ramdump vl53l1_daemon_main vendor.dataqti; do setprop ctl.stop $s; done
}
# Stop them now: four exits before the boot is complete make Android undo a
# waiting Play system update, with two extra reboots.
[ $k = 1 ] && stop_dead
i=0; while [ $k = 1 ] && [ ! -d /sys/module/msm_cvp ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
if [ "$1" = wait ]; then
  : # started by the kernel's own init rule after boot: only the storage repair
elif [ -f $E/orig/load_cam.sh ]; then
  sh $E/orig/load_cam.sh
elif [ $k = 1 ]; then
  pkill -f camera.provider; pkill cameraserver
fi
[ $k = 1 ] || exit 0
(
  while [ "$(getprop sys.boot_completed)" != 1 ]; do sleep 2; done
  stop_dead
  # shared storage appears after the first unlock
  i=0; while [ ! -d /data/media/0/Android ] && [ $i -lt 1800 ]; do sleep 2; i=$((i+1)); done
  sh $E/fix_media.sh
) &
# init kills what is left of a service when its first process ends
[ "$1" = wait ] && wait
exit 0
