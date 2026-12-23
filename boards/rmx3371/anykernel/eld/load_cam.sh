#!/system/bin/sh
# el-diablo wrapper: work left for after boot. The camera modules come from the
# boot image; the original script only runs after them.
E=/data/adb/el-diablo
# Magisk and KernelSU may both start this; run it once per boot
mkdir /dev/.eld-cam 2>/dev/null || exit 0
case "$(uname -r)" in *El-Diablo*) k=1 ;; *) k=0 ;; esac
i=0; while [ $k = 1 ] && [ ! -d /sys/module/msm_cvp ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
if [ -f $E/orig/load_cam.sh ]; then
  sh $E/orig/load_cam.sh
elif [ $k = 1 ]; then
  pkill -f camera.provider; pkill cameraserver
fi
[ $k = 1 ] || exit 0
(
  while [ "$(getprop sys.boot_completed)" != 1 ]; do sleep 2; done
  # These need parts of the 4.19 kernel or hardware that is not there (crash
  # dumps, a laser sensor, the old modem data port) and restart for ever.
  for s in vendor.ss_ramdump vl53l1_daemon_main vendor.dataqti; do setprop ctl.stop $s; done
  # shared storage appears after the first unlock
  i=0; while [ ! -d /data/media/0/Android ] && [ $i -lt 1800 ]; do sleep 2; i=$((i+1)); done
  sh $E/fix_media.sh
) &
exit 0
