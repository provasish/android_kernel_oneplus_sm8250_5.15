# sourced by anykernel.sh after write_boot; must never fail the flash
# Wi-Fi, Bluetooth and camera modules are in the boot image. Only the helper
# that repairs shared-storage access and stops useless services is put on /data.
eld_install() {
  A=/data/adb; E=$A/el-diablo
  # Without KernelSU nothing may start the helper after boot, so do the storage
  # repair right here. It skips storage that is still encrypted.
  if [ -f $home/eld/noksu ] && [ -d /data/media/0/Android ]; then
    ui_print " " "Checking photo storage access..."
    sh $home/eld/fix_media.sh /data/media $home/eld/fixed
    ui_print "$(sed 's/^el-diablo: //' $home/eld/fixed 2>/dev/null)"
  fi
  if [ ! -d $A ]; then
    ui_print " " "Wi-Fi, Bluetooth and camera are in the kernel." "/data/adb not readable here: the photo-saving" "helper was not installed. If photos do not save," "start Android once, then flash this zip again."
    return 0
  fi
  ui_print " " "Installing the storage helper..."
  rm -rf $E.new
  mkdir -p $E.new/orig $A/post-fs-data.d $A/service.d && cp $home/eld/fix_media.sh $E.new/ || {
    rm -rf $E.new; ui_print "copy to /data failed, helper not installed"; return 0; }
  # keep the scripts that were there before the first install
  [ -d $E/orig ] && cp $E/orig/* $E.new/orig/ 2>/dev/null
  for s in post-fs-data.d/load_wlan.sh service.d/load_cam.sh; do
    [ -f $A/$s ] && ! grep -q 'el-diablo wrapper' $A/$s && cp $A/$s $E.new/orig/
  done
  rm -rf $E; mv $E.new $E || { ui_print "install to /data failed"; return 0; }
  cp $home/eld/load_wlan.sh $A/post-fs-data.d/load_wlan.sh
  cp $home/eld/load_cam.sh $A/service.d/load_cam.sh
  # no KernelSU app set up: add a stand-in so the helper still runs
  if [ -f $home/eld/noksu ]; then
    : # only Magisk could run the helper then
  elif [ ! -e $A/ksud ] || grep -q 'el-diablo stand-in' $A/ksud 2>/dev/null; then
    cp $home/eld/ksud.sh $A/ksud && chown 0:0 $A/ksud && chmod 755 $A/ksud && chcon u:object_r:adb_data_file:s0 $A/ksud 2>/dev/null
  fi
  chown -R 0:0 $E $A/post-fs-data.d/load_wlan.sh $A/service.d/load_cam.sh
  find $E -type d -exec chmod 755 {} +; find $E -type f -exec chmod 644 {} +
  chmod 755 $A/post-fs-data.d/load_wlan.sh $A/service.d/load_cam.sh
  chcon -R u:object_r:adb_data_file:s0 $E $A/post-fs-data.d/load_wlan.sh $A/service.d/load_cam.sh 2>/dev/null
  sync; ui_print "Done. Old scripts kept."
  return 0
}
eld_install
