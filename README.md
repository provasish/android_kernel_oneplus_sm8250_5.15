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
2. **Qualcomm SoC DLKM Tree (`qcom/`)**: Out-of-tree Qualcomm SM8250 (Kona)
   SoC drivers (84 modules across 12 subsystems: `base`, `clk`, `icc`, `spmi`,
   `pci`, `scm`, `usb`, `perf`, `storage`, `pinctrl`, `ipc_rproc`, `misc`)
   built against the shared `out/core` with a minimal isolated `qcom/include/`
   header closure, preserving core GKI headers and `vmlinux.symvers` KMI/CRC
   compatibility. See [qcom/README.md](qcom/README.md) and
   [tools/sm8250/MODULE_PROVENANCE.md](tools/sm8250/MODULE_PROVENANCE.md) for
   subsystem details and shadow-source checks.
3. **Feature Matrix (`OplusKernelEnvConfig.mk`)**: `OPLUS_TARGET` selects
   `boards/<target>/board.mk` and `OPLUS_FEATURE_*` toggles control which
   independent loadable kernel modules (`.ko`) are built and staged.
4. **Runtime Hardware Selection**: Differences inside shared drivers (panel,
   fingerprint GPIOs, crash partition, 2S/1S fuel gauge) are resolved via
   Device Tree properties and `oplus_project`.
5. **Enforcing Module Split**:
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

# Check target, migrated DTB, kernel, and boot module locks without writing an image
OPLUS_TARGET=kebab DTC=/path/to/dtc ./build.sh pack-boot \
  --stock-boot /path/to/boot.img \
  --donor-boot /path/to/pinned-kebab-v61.img \
  --module-root /path/to/lib/modules/5.15 \
  --module-manifest /path/to/kebab-boot-manifest.json \
  --validate-only

# Or replace --donor-boot with --kernel-image /path/to/Image.
# Both modes require the same explicit module root and manifest.

# Build the target's enabled OPLUS loadable modules against its verified core
OPLUS_TARGET=kebab KDIR=/path/to/kernel-out ./build.sh modules

# Build all 84 Qualcomm SM8250 SoC DLKMs under qcom/ against the verified core
OPLUS_TARGET=kebab KDIR=/path/to/kernel-out ./build.sh qcom-modules

# Check whether a source path is active or an uncompiled core-tree shadow file
python3 -B tools/sm8250/module_provenance.py check \
  drivers/clk/qcom/gcc-sm8250.c qcom/clk/gcc-sm8250.c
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
accepted only at its exact pinned 24 MiB size and hash. The kernel donor path
is pinned per target (`findx3-r5` or `kebab-v61`); alternatively,
`--kernel-image` accepts a raw arm64 Image with the expected magic at offset
56. The two kernel inputs are mutually exclusive. Both require an explicit
`--module-root` and `--module-manifest`: the lock must identify the selected
target's pinned 5.15 archive and boot partition, and every file path, SHA-256,
and mode must match. The profile also pins each archive's kernel segment and
release string, module/load/dep counts, and normalized module-set digest. The
module-set digest covers every regular file below
`lib/modules/5.15/`, including metadata and `fx3_override/`: sort relative
UTF-8 paths bytewise, then hash the concatenation of records in the form
`relative-path<NUL>lowercase-sha256<NUL>four-digit-octal-permission-mode<LF>`.

`dt-migrate` consumes that summary and the extracted selected DTB/DTBO. Its
report records the target, project, slots, partition, stock identity digest,
input hashes, and migrated DTB hash. `pack-boot` rechecks those fields and
the actual migrated DTB before reading the kernel input or writing output.
Module staging follows the manifest's exact paths, load order, and dependency
file bytes; it preserves file modes and source archive uid/gid 0:0, including
`fx3_override/` entries at their original paths. There is no directory-scan
fallback, shared `.ko` override, or load-list truncation. Use `--validate-only`
for host-side preflight; it does not write an image. Set `DTC` and
`FDTOVERLAY` when those tools are not on `PATH`.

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

`qcom-modules` applies the same isolated build and verification contract to
the top-level `qcom/` tree (`verify_module_build.py --tree qcom`): it stages
only git-tracked `qcom/` inputs under
`KERNEL_OUT/qcom-modules/<core-identity>/<target>/` (override root with
`MODULES_OUT`), builds all 12 subsystems in topological order (or a subset
via `--modules` / `QCOM_MODULES`), automatically includes
`qcom/external_donor.symvers` for cross-tree `oplus/` and `device_info`
symbols, and verifies ThinLTO/CFI flags, `vermagic`, `scmversion`, AArch64
ELF headers, and MODVERSIONS CRC closure.

Stock images, proprietary firmware blobs, and build outputs are intentionally
excluded via `.gitignore` and must never be committed. See
[CONTRIBUTING.md](CONTRIBUTING.md) for Linux kernel commit message conventions.
