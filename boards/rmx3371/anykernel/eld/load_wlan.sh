#!/system/bin/sh
# el-diablo wrapper: this kernel loads Wi-Fi and Bluetooth from the boot image,
# so the original script runs only under another kernel
case "$(uname -r)" in *El-Diablo*) exit 0 ;; esac
O=/data/adb/el-diablo/orig/load_wlan.sh
[ -f $O ] && sh $O
exit 0
