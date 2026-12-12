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
# With no target, list the read-only target identities
./build.sh info

# Inspect one target's identity & OPLUS_FEATURE_* configuration
OPLUS_TARGET=kebab ./build.sh info

# Extract a pinned stock boot.img / dtbo.img pair locally (gitignored)
OPLUS_TARGET=kebab ./build.sh extract-stock \
  --boot /path/to/boot.img \
  --dtbo /path/to/dtbo.img

# Migrate only the selected DTB/DTBO from the verified stock summary
OPLUS_TARGET=kebab DTC=/path/to/dtc FDTOVERLAY=/path/to/fdtoverlay \
  ./build.sh dt-migrate

# Check target and migration identity without writing a boot image
OPLUS_TARGET=kebab DTC=/path/to/dtc ./build.sh pack-boot \
  --stock-boot /path/to/boot.img \
  --donor-boot /path/to/explicit-kernel-donor.img \
  --validate-only

# Build the target's enabled OPLUS loadable modules against its verified core
OPLUS_TARGET=kebab KDIR=/path/to/kernel-out ./build.sh modules
```

`info` without `OPLUS_TARGET` lists the supported target identities. Passing a
target prints its resolved identity and feature matrix. Stock extraction,
Device Tree migration, and boot packing require an explicit `OPLUS_TARGET`;
identity variables in the environment must agree with the selected board.

`extract-stock` accepts only the complete boot and DTBO containers pinned for
that target in `tools/sm8250/target_profiles.json`. It checks the Boot v2
header, DTB/DTBO counts, selected indices, selected entry hashes and Device
Tree identity before creating `stock/<target>/stock-summary.json`. The summary
binds the selected boot, DTB, DTBO, project, slot topology, and partition
without recording source paths. In particular, the Find X3 padded DTBO is
accepted only at its exact pinned 24 MiB size and hash. The current donor boot
inputs are separately pinned per target until the explicit-Image pack path is
available: `findx3-r5` and `kebab-v61`. Each archive also pins its kernel
segment, release string, module/load/dep counts, and normalized module-set
digest. The module-set digest covers every regular file below
`lib/modules/5.15/`, including metadata and `fx3_override/`: sort relative
UTF-8 paths bytewise, then hash the concatenation of records in the form
`relative-path<NUL>lowercase-sha256<NUL>four-digit-octal-permission-mode<LF>`.

`dt-migrate` consumes that summary and the extracted selected DTB/DTBO. Its
report records the target, project, slots, partition, stock identity digest,
input hashes, and migrated DTB hash. `pack-boot` rechecks those fields and
the actual migrated DTB before reading the donor or writing output. Use
`--validate-only` for host-side preflight; it does not write an image. Set
`DTC` and `FDTOVERLAY` when those tools are not on `PATH`.

## Shared Core Kernel Build

`core` builds the board-agnostic arm64 `Image` and configured in-tree
modules. It does not require a stock or donor boot image and does not pack
or flash anything. The script finds the source root from its own location,
so it can be invoked by path from any current working directory.

```bash
CLANG_PATH=/path/to/clang-r450784e/bin \
KERNEL_OUT=/tmp/sm8250-core-run-001 JOBS=10 \
  /path/to/kernel_sm8250_5.15-build/build.sh core
```

`CLANG_PATH` must provide Android Clang 14.0.7 based on r450784e. `KERNEL_OUT`
must be a new, empty output directory; it defaults to `out/core/` in the
source tree. The command requires a clean source worktree and refuses to
reuse an output directory containing files. Use paths without spaces or
shell metacharacters. Build logs, metadata and checksums are written to
`KERNEL_OUT/`.

The build creates `abi_symbollist.raw` in `KERNEL_OUT/` from the KMI lists
declared by `build.config.gki.aarch64`, then points only the output
`.config` at that generated file. The list is checked against 8,648 unique
symbols and SHA-256
`820d01975a373c60537c8a80ea48c24a859794360948e634619db93b07dfd02c`.
The defconfig keeps a relative missing-file placeholder so a manual build
that skips list preparation fails closed.

Expected outputs include `arch/arm64/boot/Image`, `vmlinux`,
`vmlinux.symvers`, `Module.symvers`, `include/config/kernel.release`,
`build.log`, `build-metadata.txt`, and `SHA256SUMS`. Module signing may
generate a local key under `KERNEL_OUT/certs/`; that key and all build
outputs are local artifacts and must not be committed or packaged. The
Image is not claimed to be byte-for-byte reproducible.

`modules` requires an explicit `OPLUS_TARGET`; `KDIR` must name the verified
core `KERNEL_OUT/` from `core`. It checks the core metadata, configuration,
KMI digest, and artifact checksums before compiling. Each target gets a clean
module source copy and output under
`KERNEL_OUT/oplus-modules/<core-identity>/<target>/`; set `MODULES_OUT` to an
absolute directory to choose another output root. The current external-module
selection is `oplus/kmsg_wb` only. Module checks cover AArch64 ELF, CFI and
ThinLTO command flags, `vermagic`, and imported CRCs against the core
`Module.symvers`. If both `KDIR` and `KERNEL_OUT` are supplied, they must
resolve to the same directory. The module `scmversion` is fixed from the
module source HEAD, independent of Git metadata at the output path.

Stock images, proprietary firmware blobs, and build outputs are intentionally
excluded via `.gitignore` and must never be committed. See
[CONTRIBUTING.md](CONTRIBUTING.md) for Linux kernel commit message conventions.
