# AnyKernel3 zip for RMX3371 / RE54E4L1

Everything needed to pack the recovery-flashable zip, except the built kernel,
the modules and AnyKernel3 itself.

| File | Purpose |
|---|---|
| `anykernel.sh`, `banner` | AnyKernel3 setup: device check and kernel command line |
| `modules.load` | Modules the first-stage init loads from the boot ramdisk, in order |
| `modules.list` | Wi-Fi, Bluetooth, camera, extra heat sensor, scheduler and deep sleep modules, loaded by `kernel/eld_modules.c` once `/data` is mounted |
| `eld/install.sh` | Puts the helper scripts on `/data/adb` while flashing |
| `eld/fix_media.sh` | Repairs shared-storage access, so photos and screenshots can be saved |
| `eld/load_cam.sh` | Runs after boot: stops services this kernel cannot support, then runs `fix_media.sh` |
| `eld/load_wlan.sh` | Runs an older Wi-Fi script only when another kernel is booted |
| `eld/ksud.sh` | Starts the helper when the KernelSU app is not installed |
| `pack.sh` | Puts it all together |

## Packing

`./build.sh rmx3371-zip` builds everything and does this step too, see
[../README.md](../README.md). By hand:

```sh
git clone https://github.com/provasish/AnyKernel3
boards/rmx3371/anykernel/pack.sh \
	--ak3 AnyKernel3 \
	--image out/arch/arm64/boot/Image \
	--dtb dtb \
	--modules all-modules \
	--strip llvm-strip \
	--out RMX3371-El-Diablo-AK3.zip
```

- `--dtb` is one file with the 21623 and 21733 device trees one after the other.
- `--modules` is one directory with every `.ko` named in the two lists. A
  missing module stops the packing.
- `--strip` is optional and removes debug data, which keeps the boot image small.
- `--variant noksu` marks a zip whose Image has no KernelSU. Its installer runs
  `fix_media.sh` while flashing and leaves `ksud.sh` out.
- `depmod` and `zip` have to be installed.
- The kernel release must contain `El-Diablo`; the helper scripts check for it.
