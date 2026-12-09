# SM8250 (Kona) Linux 5.15 Unified Kernel

Unified Linux `5.15.197` GKI-based kernel tree for Qualcomm SM8250 (Kona)
OPLUS / OnePlus devices with strict Clang CFI (`CONFIG_CFI_CLANG=y`),
ThinLTO, and SELinux Enforcing support.

## Architecture

All supported SM8250 devices share **one core `Image`** and **one
`vmlinux.symvers`** to preserve module CRC/CFI compatibility:

1. **Core Kernel (`arch/`, `drivers/`, `net/`, `kernel/`)**: Board-agnostic
   Linux 5.15.197 GKI base with generic SM8250 fixes only. No per-device
   `#ifdef` forks.
2. **Feature Matrix (`OplusKernelEnvConfig.mk`)**: `OPLUS_TARGET` selects
   `boards/<target>/board.mk` and `OPLUS_FEATURE_*` toggles control which
   independent loadable kernel modules (`.ko`) are built and staged.
3. **Runtime Hardware Selection**: Differences inside shared drivers (panel,
   fingerprint GPIOs, crash partition, 2S/1S fuel gauge) are resolved via
   Device Tree properties and `oplus_project`.
4. **Enforcing Module Split**:
   - First-stage ramdisk (`/lib/modules/5.15/`): minimal early boot,
     display, GPU, audio/DSP, QSEECom, and crash capture.
   - Second-stage vendor (`/vendor/lib/modules/5.15/`): touch, fingerprint,
     sensors, Wi-Fi/BT, SDX55M modem, camera, and board-specific modules
     loaded by `vendor_modprobe`.

## Supported Targets

| `OPLUS_TARGET` | Device | Project ID | Slots | Crash Partition | Status |
|---|---|---|---|---|---|
| `findx3` | OPPO Find X3 (`PEDM00`) | `20061` | A-only | `oplusreserve5` | Bring-up baseline |
| `kebab` | OnePlus 8T (`KB2000`) | `19805` | A/B | `kernel_log` | Active bring-up |

## Quick Start

```bash
# Inspect resolved board & OPLUS_FEATURE_* configuration
OPLUS_TARGET=kebab ./build.sh info

# Extract stock boot.img / dtbo.img locally (gitignored under stock/)
OPLUS_TARGET=kebab ./build.sh extract-stock \
  --boot /path/to/boot.img \
  --dtbo /path/to/dtbo.img

# Build enabled OPLUS loadable modules against the shared kernel tree
OPLUS_TARGET=kebab KDIR=/path/to/kernel-out ./build.sh modules
```

Stock images, proprietary firmware blobs, and build outputs are intentionally
excluded via `.gitignore` and must never be committed. See
[CONTRIBUTING.md](CONTRIBUTING.md) for Linux kernel commit message conventions.
