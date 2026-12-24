### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers

### AnyKernel setup
# begin properties
properties() { '
kernel.string=El-Diablo by provasish
do.devicecheck=1
do.modules=0
do.systemless=1
do.cleanup=1
do.cleanuponabort=0
device.name1=RMX3371
device.name2=RE54E4L1
device.name3=spartan
device.name4=
device.name5=
supported.versions=
supported.patchlevels=
'; } # end properties

### AnyKernel install
# begin attributes
attributes() {
set_perm_recursive 0 0 755 644 $ramdisk/*;
set_perm_recursive 0 0 750 750 $ramdisk/init* $ramdisk/sbin;
} # end attributes


## boot shell variables
block=/dev/block/bootdevice/by-name/boot;
is_slot_device=auto;
ramdisk_compression=auto;
patch_vbmeta_flag=auto;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh && attributes;

# boot install
dump_boot; # use split_boot to skip ramdisk unpack, e.g. for devices with init_boot ramdisk

# magiskboot can mistake data inside the installed kernel (seen with 6.18) for
# an appended device tree and would append it to the new kernel as well. The
# device trees of this zip are in the dtb section, so nothing is appended here.
rm -f $split_img/kernel_dtb;

# 5.15 needs these on the command line (same set as tools/sm8250/pack_boot.py)
# drop the 4.19 serial console options first; they can fault in 5.15
patch_cmdline "androidboot.console=ttyMSM0" "";
patch_cmdline "console=ttyMSM0" "";
patch_cmdline "earlycon=msm_geni_serial" "";
patch_cmdline "video=vfb:" "";
patch_cmdline "msm_rtb.filter=" "";
patch_cmdline "firmware_class.path=" "firmware_class.path=/vendor/firmware,/vendor/firmware_mnt/image,/odm/firmware";
patch_cmdline "sm8250.ufs_no_pm=" "sm8250.ufs_no_pm=1";
patch_cmdline "sm8250.selinux_lazy_label=" "sm8250.selinux_lazy_label=1";
patch_cmdline "androidboot.boot_devices=" "androidboot.boot_devices=soc/1d84000.ufshc";
patch_cmdline "sm8250.odm_manifest_dsds=" "sm8250.odm_manifest_dsds=1";
patch_cmdline "printk.devkmsg=" "printk.devkmsg=on";
patch_cmdline "log_buf_len=" "log_buf_len=1M";
patch_cmdline "panic=5" "panic=5";
patch_cmdline "oplus_kmsg_wb.crash_log=" "";
patch_cmdline "oplus_kmsg_wb.freeze_diag=" "";
patch_cmdline "initcall_debug" "";
patch_cmdline "msm_drm.splash_trace=" "";

vbmeta_disable_verification;

write_boot;


. $home/eld/install.sh;
