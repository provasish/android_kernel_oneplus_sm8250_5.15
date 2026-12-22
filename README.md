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
   SoC drivers (85 modules across 12 subsystems: `base`, `clk`, `icc`, `spmi`,
   `pci`, `scm`, `usb`, `perf`, `storage`, `pinctrl`, `ipc_rproc`, `misc`)
   built against the shared `out/core` with a minimal isolated `qcom/include/`
   header closure, preserving core GKI headers and `vmlinux.symvers` KMI/CRC
   compatibility. `qcom/wlan/` also houses the standalone QCA6390 Wi-Fi driver
   (`qca_cld3_wlan.ko` `5.2.1.62O`, built via `make -C qcom/wlan`). See
   [qcom/README.md](qcom/README.md) and
   [tools/sm8250/MODULE_PROVENANCE.md](tools/sm8250/MODULE_PROVENANCE.md) for
   subsystem details and shadow-source checks.
3. **In-Tree 5.15 Device Tree (`devicetree/`)**: Standalone Kona v2.1 5.15 DTS
   layout (`devicetree/qcom/` + `devicetree/oplus/<project_id>/`) compiled via
   `./build.sh dtb` (`tools/sm8250/build_dtb.py`) or `make -C devicetree` across
   9 SM8250 projects, replacing the legacy stock-DTB migration path.
4. **OPLUS External Modules (`oplus/`) & Feature Matrix (`OplusKernelEnvConfig.mk`)**:
   `oplus/` provides 62 top-level module directories covering display, KGSL,
   video codec, all 29 Kona audio DLKMs, camera/camera_aux, SMMU, USB/charging,
   touchscreen v2 (Synaptics & Samsung), baseband/CNSS2/QRTR, platform services,
   and OPLUS scheduler/memory/power telemetry modules. `OPLUS_TARGET` selects
   `boards/<target>/board.mk` and `OPLUS_FEATURE_*` toggles control which
   independent loadable kernel modules (`.ko`) are built and staged.
5. **Runtime Hardware Selection**: Differences inside shared drivers (panel,
   fingerprint GPIOs, crash partition, 2S/1S fuel gauge, camera UAPI profile)
   are resolved via Device Tree properties and `oplus_project`.
6. **Enforcing Module Split**:
   - First-stage ramdisk (`/lib/modules/5.15/`): `boards/common/modules.boot.common`
     (138 shared modules covering early boot, display, GPU, audio/DSP, QSEECom,
     video codec, and crash capture) plus feature-gated boot extras (e.g.,
     `boards/features/chg_2s_65w/modules.boot`).
   - Second-stage vendor (`/vendor/lib/modules/5.15/`):
     `boards/common/modules.vendor.common` (48 shared modules covering touch
     base, fingerprint, sensors, Wi-Fi/BT, SDX55M modem, and OPLUS runtime
     telemetry/scheduler extensions) plus feature-gated vendor extras (e.g.,
     `touch_syna`, `touch_sec`) loaded by `vendor_modprobe`.

## Supported Targets

### Profile-Locked `OPLUS_TARGET` Boards (Full Build, Staging & Pack Flow)

| `OPLUS_TARGET` | Device | Project ID | Slots | Crash Partition | Status |
|---|---|---|---|---|---|
| `findx3` | OPPO Find X3 (`PEDM00`) | `20061` | A-only | `oplusreserve5` | Bring-up baseline |
| `kebab` | OnePlus 8T (`KB2000`) | `19805` | A/B | `kernel_log` | Active bring-up |

### Additional In-Tree 5.15 DTS Projects (`devicetree/` & `build_dtb.py`)

`devicetree/Makefile` and `tools/sm8250/build_dtb.py` also build 5.15 DTBs
(`kona-v2.1-<project_id>.dtb`) for 7 additional SM8250 family projects:
`19811` (OnePlus 8 Pro / `instantnoodlep`), `19821` (OnePlus 8 /
`instantnoodle`), `19855` (OnePlus 8 T-Mobile / `instantnoodle_tmo`),
`20809` (OnePlus 8T T-Mobile / `kebab_tmo`), `20828` (OnePlus 9R /
`lemonades`), `21615` (Realme GT Master Explorer Edition / `rmx3366`), and
`21619` (Realme GT Neo 2 / `bitra`).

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

# Build the in-tree 5.15 DTB (kona-v2.1-<project_id>.dtb) and validate against stock DTBO
OPLUS_TARGET=kebab KDIR=/path/to/kernel-out ./build.sh dtb \
  --stock-dir stock/kebab

# Build the default OPLUS loadable modules (or pass --modules / --extra-symvers)
OPLUS_TARGET=kebab KDIR=/path/to/kernel-out ./build.sh modules

# Build all 85 Qualcomm SM8250 SoC DLKMs under qcom/ against the verified core
OPLUS_TARGET=kebab KDIR=/path/to/kernel-out ./build.sh qcom-modules

# Build standalone QCA6390 Wi-Fi driver (qca_cld3_wlan.ko 5.2.1.62O)
make -C qcom/wlan KDIR=/path/to/kernel-out CORE_SRC=$PWD \
  OUT_MODS=/path/to/out/wlan EXTRA_SYMVERS=/path/to/platform-Module.symvers \
  -j$(nproc)

# Stage board-selected native first-stage boot modules and generate a native manifest
OPLUS_TARGET=kebab ./build.sh stage-boot-modules \
  --kernel-out /path/to/kernel-out \
  --artifact-dir /path/to/oplus-artifacts \
  --artifact-dir /path/to/qcom-artifacts \
  --module-root /path/to/staged/modules \
  --manifest /path/to/staged/native.json

# Validate native packing with core Image, vmlinux.symvers, and staged native modules
OPLUS_TARGET=kebab ./build.sh pack-boot --native-modules \
  --stock-dir stock/kebab \
  --stock-boot /path/to/boot.img \
  --kernel-image /path/to/kernel-out/arch/arm64/boot/Image \
  --vmlinux-symvers /path/to/kernel-out/vmlinux.symvers \
  --module-root /path/to/staged/modules \
  --module-manifest /path/to/staged/native.json \
  --strip-debug --validate-only

# Legacy donor/archive mode: check target, DTB, donor boot, and pinned archive lock
OPLUS_TARGET=kebab DTC=/path/to/dtc ./build.sh pack-boot \
  --stock-boot /path/to/boot.img \
  --donor-boot /path/to/pinned-kebab-v61.img \
  --module-root /path/to/lib/modules/5.15 \
  --module-manifest /path/to/kebab-boot-manifest.json \
  --validate-only

# Check whether a source path is active or an uncompiled core-tree shadow file
python3 -B tools/sm8250/module_provenance.py check \
  drivers/clk/qcom/gcc-sm8250.c qcom/clk/gcc-sm8250.c
```

`info` without `OPLUS_TARGET` lists the supported target identities. Passing a
target prints its resolved identity and feature matrix. Stock extraction,
Device Tree builds (`dtb` or legacy `dt-migrate`), native module staging, and
boot packing require an explicit `OPLUS_TARGET`; identity variables in the
environment must agree with the selected board.

`extract-stock` accepts only the complete boot and DTBO containers pinned for
that target in `tools/sm8250/target_profiles.json`. It checks the Boot v2
header, DTB/DTBO counts, selected indices, selected entry hashes and Device
Tree identity before creating `stock/<target>/stock-summary.json`. The summary
binds the selected boot, DTB, DTBO, project, slot topology, and partition
without recording source paths. In particular, the Find X3 padded DTBO is
accepted only at its exact pinned 24 MiB size and hash.

`dtb` compiles the in-tree 5.15 DTS (`devicetree/oplus/<project_id>/`) into
`kona-v2.1-<project_id>.dtb` and writes `dtb-report.json` (verifying overlay
merge against the selected stock DTBO when `--stock-dir` or `--stock-dtbo` is
supplied). `dt-migrate` remains available as a legacy fallback that patches an
extracted stock 4.19 DTB into `kona-5.15-<target>.dtb` and
`migration-report.json`. `pack-boot` automatically selects an unambiguous
native or legacy DTB/report pair (or accepts explicit `--dtb` and
`--dtb-report`) and rechecks stock overlay identity, QTEE readiness, and DTB
hashes before reading the kernel input or writing output.

`pack-boot` supports two mutually exclusive kernel inputs (`--kernel-image` for
a raw arm64 `Image` or `--donor-boot` for a pinned `findx3-r5` / `kebab-v61`
boot donor) and two module-staging modes:

- **Native module mode (`--native-modules`)**: Consumes a board-selected
  first-stage module tree and manifest created by `./build.sh stage-boot-modules`
  from locally built `.ko` artifacts, requires `--kernel-image` and matching
  `--vmlinux-symvers`, enforces full board-list and first-stage symbol CRC
  closure, and supports `--strip-debug` and optional `--ksu-lkm`. See
  [tools/sm8250/MODULE_MANIFEST.md](tools/sm8250/MODULE_MANIFEST.md).
- **Pinned archive mode (default)**: Requires an explicit `--module-root` and
  `--module-manifest` matching the target's pinned 5.15 archive lock, every
  file path, SHA-256, mode, and normalized module-set digest (`relative-path<NUL>lowercase-sha256<NUL>four-digit-octal-permission-mode<LF>`
  sorted bytewise across all regular files under `lib/modules/5.15/`, including
  `fx3_override/`). Module staging follows the manifest verbatim with uid/gid
  `0:0` and no directory-scan fallback.

Use `--validate-only` for host-side preflight without writing an image. Set
`DTC`, `CPP`, and `FDTOVERLAY` when those tools are not on `PATH` (or provide
`KDIR` so `dtc` is resolved from `KDIR/scripts/dtc/dtc`).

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
git-tracked module source copy and output under
`KERNEL_OUT/oplus-modules/<core-identity>/<target>/`; set `MODULES_OUT` to an
absolute directory to choose another output root. By default `oplus/Makefile`
builds the 32 subdirectories in `DEFAULT_OPLUS_SUBDIRS` sequentially while
accumulating `Module.symvers`; pass `--modules` / `OPLUS_MODULES` to build any
subset of the 62 `oplus/` directories and `--extra-symvers` / `EXTRA_SYMVERS`
to supply cross-tree symbol tables (such as `qcom-modules` output). Module
checks cover AArch64 ELF, CFI and ThinLTO command flags, `vermagic`, and
imported CRCs against the core `Module.symvers` plus any supplied extra
symvers. If both `KDIR` and `KERNEL_OUT` are supplied, they must resolve to the
same directory. The module `scmversion` is fixed from the module source HEAD,
independent of Git metadata at the output path.

`qcom-modules` applies the same isolated build and verification contract to
the top-level `qcom/` tree (`verify_module_build.py --tree qcom`): it stages
only git-tracked `qcom/` inputs under
`KERNEL_OUT/qcom-modules/<core-identity>/<target>/` (override root with
`MODULES_OUT`), builds all 12 subsystems (85 modules) in topological order (or
a subset via `--modules` / `QCOM_MODULES`), automatically includes
`qcom/external_donor.symvers` for cross-tree `oplus/` and `device_info`
symbols, and verifies ThinLTO/CFI flags, `vermagic`, `scmversion`, AArch64
ELF headers, and MODVERSIONS CRC closure. The standalone QCA6390 Wi-Fi driver
in `qcom/wlan/` is intentionally outside `DEFAULT_QCOM_SUBDIRS` and is built
separately via `make -C qcom/wlan`.

## Documentation

- [qcom/README.md](qcom/README.md) — Qualcomm SM8250 SoC DLKM tree (85 modules / 12 subsystems + `qcom/wlan/`)
- [tools/sm8250/MODULE_PROVENANCE.md](tools/sm8250/MODULE_PROVENANCE.md) — Live module provenance & shadow-source audit guide
- [tools/sm8250/MODULE_MANIFEST.md](tools/sm8250/MODULE_MANIFEST.md) — Native first-stage staging & pinned module manifest contracts
- [tools/sm8250/EXPORT_VENDOR.md](tools/sm8250/EXPORT_VENDOR.md) — Offline vendor work-package export & read-back verification
- [tools/sm8250/FREEZE_CAPTURE.md](tools/sm8250/FREEZE_CAPTURE.md) — Freeze diagnostics (`oplus_kmsg_wb`) capture & log recovery
- [tools/sm8250/KEBAB_GPU_CORESIGHT.md](tools/sm8250/KEBAB_GPU_CORESIGHT.md) — OnePlus 8T GPUCC / CoreSight isolation verification
- [CONTRIBUTING.md](CONTRIBUTING.md) — Linux kernel commit message conventions and repository rules

Stock images, proprietary firmware blobs, and build outputs are intentionally
excluded via `.gitignore` and must never be committed.
