# SM8250 (Kona) Qualcomm SoC DLKM Tree (`qcom/`)

Out-of-tree Qualcomm SM8250 (Kona) SoC loadable kernel modules (**85 modules
across 12 subsystems** — 155 `.c` sources, 89 local `.h` headers, and 96
private headers under `qcom/include/`), built against the shared Linux
`5.15.197` GKI core (`out/core`) with ThinLTO and Clang CFI (`CONFIG_CFI_CLANG=y`).

## Why `qcom/` Is Separate from Core `drivers/` and `include/`

This repository uses the Android 13 / ColorOS 16 GKI 2.0 split architecture:

- **Core tree (`arch/`, `drivers/`, `include/`, `kernel/`, `net/`)** stays on the
  clean `android13-5.15-2026-03_r13` GKI baseline so `vmlinux` and
  `vmlinux.symvers` (8,648 KMI symbols) remain 100% ABI/CRC compatible with
  pre-built vendor modules (e.g., factory `qca_cld3_wlan.ko`, audio DLKMs,
  Oplus BSP modules, and upstream `kernelsu.ko`).
- **Qualcomm SoC DLKMs (`qcom/`)** carry the downstream Qualcomm drivers that
  replace uncompiled upstream shadow files in the core tree. `qcom/include/`
  contains only the minimal 96-header closure verified to have **zero
  references from `out/core` `.*.o.cmd`**, prepended via `LINUXINCLUDE` only
  when compiling `qcom/*`.
- **Rule of thumb for contributors**: Never overwrite core `drivers/` or
  `include/` files with `msm-kernel` versions, and always run
  `python3 -B tools/sm8250/module_provenance.py check <path...>` before
  auditing or editing core-tree drivers so you do not inspect uncompiled
  upstream shadow files.

## Upstream Provenance & Licensing

- **License**: GPL-2.0 (`GPL-2.0-only` / `GPL-2.0` / `GPL-2.0-or-later` across
  all 155 imported `.c` sources; UAPI headers carry `Linux-syscall-note`).
- **Upstream Qualcomm Baseline**: `AU_LINUX_KERNEL.PLATFORM.2.0.R1.00.00.00.004.146`
  (`msm-kernel` commit `8b939bbf6d3011c609584555ff690bd1f53af696`).
- **Additional Imported Open-Source Components**:
  - `qcom/base/oplus_mdmrst.c` from `vendor/oplus/hardware/radio/mdmrst/common/`
  - SM8250 4.19 DT / bring-up adaptations documented per subsystem below.

## Migrated Subsystems (85 / 85 `msm-kernel` & Legacy SoC Modules)

All 85 modules are shared across **OnePlus 8T (`kebab`)** and **OPPO Find X3
(`findx3`)**: **81** deploy to the first-stage boot ramdisk
(`/lib/modules/5.15/`), and **4** deploy to `/vendor/lib/modules/5.15/`
(`mhi_dev_uci.ko`, `msm_geni_serial.ko`, `pci_msm_drv.ko`, `qpnp_power_on.ko`;
`panel_event_notifier.ko` was promoted to the first-stage boot ramdisk).

| Order | Subdir | Count | Partition | Modules & Key SM8250 Adaptations |
|---:|---|---:|---|---|
| 1 | `qcom/base/` | 13 | Boot (13) | `qcom_ipc_logging`, `cmd-db`, `smem`, `socinfo`, `qcom_hwspinlock`, `qcom_ipcc`, `qcom_pil_info`, `qcom_ramdump`, `qmi_helpers`, `qcom_aoss`, `qcom_rpmh`, `smp2p`, `oplus_mdmrst` |
| 2 | `qcom/clk/` | 7 | Boot (7) | `gdsc-regulator`, `clk-qcom`, `clk-rpmh`, `gcc-sm8250`, `gpucc-sm8250` (`qcom,gpucc-kona` 4.19 DT + `gpu_cc_ahb_clk`), `dispcc-sm8250` (`CLK_DONT_HOLD_STATE` handoff release), `mdss-pll` (7nm DSI PLL) |
| 3 | `qcom/icc/` | 5 | Boot (5) | `icc-debug`, `qnoc-qos`, `icc-bcm-voter`, `icc-rpmh`, `qnoc-kona` |
| 4 | `qcom/spmi/` | 10 | Boot (9), Vendor (1: `qpnp_power_on`) | `spmi-pmic-arb`, `regmap-spmi`, `qti-regmap-debugfs`, `qcom-spmi-pmic`, `qcom-vadc-common`, `qcom-spmi-adc5` (v3), `rtc-pm8xxx`, `refgen`, `rpmh-regulator`, `qpnp_power_on` |
| 5 | `qcom/pci/` | 1 | Vendor (1) | `pci_msm_drv` (`legacy_contract` 4.19 DT, `msifix6` clock 8..10 prefix & Root Port MSI pool guards, `drv_keep_phy_vreg` incl. legacy `vreg-1p8` slot) |
| 6 | `qcom/scm/` | 14 | Boot (14) | `qcom-scm` (`scm-kexec` + DT `qtee_shmbridge` w/ `qcom,skip-mem-protection`), `secure_buffer` (Kona DMA device), `mdt_loader`, `llcc-qcom`, `crypto-qti-tz`, `crypto-qti-common`, `minidump`, `qcom_va_minidump`, `mem_buf_dev`, `msm_dma_iommu_mapping`, `iommu-logger`, `qcom_iommu_util`, `qcom_dma_heaps`, `qcom_dma_heap_probe` |
| 7 | `qcom/usb/` | 5 | Boot (5) | `phy-generic`, `phy-msm-snps-hs`, `phy-msm-ssusb-qmp`, `redriver`, `eud` |
| 8 | `qcom/perf/` | 7 | Boot (7) | `qcom-cpufreq-hw`, `qcom_llcc_pmu`, `qcom-pmu-lib`, `qcom-dcvs`, `sched-walt` (`#undef CONFIG_OPLUS_SCHED_GROUP_OPT` matching `kona_GKI.config`), `msm_performance`, `msm-tsens-driver` |
| 9 | `qcom/storage/` | 6 | Boot (6) | `sg`, `phy-qcom-ufs`, `phy-qcom-ufs-qmp-v4`, `phy-qcom-ufs-qmp-v4-kona`, `ufshcd-crypto-qti`, `ufs_qcom` (`ufs-qcom-ice`) |
| 10 | `qcom/pinctrl/` | 4 | Boot (4) | `pinctrl-msm` + `pinctrl-kona` (TLMM reserved-ranges `v30h`), `pinctrl-spmi-gpio` (volkey `irq_dispose_mapping` fix), `qcom-pdc` |
| 11 | `qcom/ipc_rproc/` | 10 | Boot (9), Vendor (1: `mhi_dev_uci`) | `qcom_smd`, `qcom_glink_smem`, `qcom_glink_spss`, `glink_probe` (`e5bi`), `rproc_qcom_common`, `qcom_q6v5` + `qcom_q6v5_pas` (`e5bc`), `qrtr-smd` (`e5bv`), `frpc-adsprpc` (`e5ba`..`e5bv` full chain), `mhi_dev_uci` (`modem-r5`) |
| 12 | `qcom/misc/` | 3 | Boot (2: `panel_event_notifier`, `sensors_ssc`), Vendor (1: `msm_geni_serial`) | `msm_geni_serial` (BT UART hang fix, `-D__DISABLE_TRACE_MMIO__`), `sensors_ssc` (regulator bring-up), `panel_event_notifier` (OPLUS layout + NULL guard) |

> Build order in `qcom/Makefile` is topologically ordered: each subsystem
> appends its generated `Module.symvers` to `KBUILD_EXTRA_SYMBOLS` for
> subsequent subsystems.
>
> **Standalone WLAN driver (`qcom/wlan/`)**: The QCA6390 `qca_cld3_wlan.ko`
> (`5.2.1.62O`) source tree is stored under `qcom/wlan/` and is intentionally
> excluded from `qcom/Makefile`'s `DEFAULT_QCOM_SUBDIRS`; build it directly via
> `make -C qcom/wlan KDIR=... CORE_SRC=... OUT_MODS=... EXTRA_SYMVERS=...`.

## Cross-Tree Symvers (`external_donor.symvers`)

`qcom/external_donor.symvers` provides the 26 exported symbol CRCs required by
`qcom/` modules from outside `qcom/` so `./build.sh qcom-modules` can run
independently without rebuilding `oplus/` first:

- **24 symbols from this repository's `oplus/` tree**: `qcom_glink` (8), `mhi`
  (6), `qcom_sysmon` (4), `qrtr` (4), `pdr_interface` (2).
- **2 symbols from legacy `device_info.ko`**: `register_device_proc` and
  `register_device_proc_for_ufsplus` (used only by `ufs_qcom.ko`).

## Building & Verification

Requires a verified `out/core` built by `./build.sh core` (Android Clang
14.0.7 `r450784e`) and git-tracked `qcom/` sources.

```sh
# 1. Isolated, verified build of all 85 qcom/ DLKMs (kebab or findx3)
OPLUS_TARGET=kebab KDIR=$PWD/out/core \
  MODULES_OUT=$PWD/out/core/qcom-modules-run1 \
  JOBS=$(nproc) ./build.sh qcom-modules

# 2. Build a subset of subsystems (dependencies must already be in --extra-symvers)
OPLUS_TARGET=kebab KDIR=$PWD/out/core \
  MODULES_OUT=$PWD/out/core/qcom-pci-only \
  ./build.sh qcom-modules --modules pci

# 3. Check whether a path is an active qcom/ source or an uncompiled core shadow trap
python3 -B tools/sm8250/module_provenance.py check \
  qcom/clk/gcc-sm8250.c \
  drivers/clk/qcom/gcc-sm8250.c
```

`./build.sh qcom-modules` automatically runs `verify_core_build.py` before and
after compilation, copies only git-tracked `qcom/` inputs into an isolated
staging tree, stamps `.scmversion` from `HEAD`, verifies ThinLTO/CFI flags,
`vermagic`, `scmversion`, AArch64 ELF headers, and full MODVERSIONS CRC
closure via `tools/sm8250/verify_module_build.py --tree qcom`, and writes
unstripped `.ko` artifacts plus `SHA256SUMS` under
`<MODULES_OUT>/<core-identity>/<target>/artifacts/`. Remember to run
`llvm-strip --strip-debug` before packing `.ko` files into boot or vendor
images.

## Pitfalls When Editing `qcom/*/Kbuild`

- **Avoid silent inline-stub degradation**: Because `out/core/.config` is a
  pure GKI config, `CONFIG_QCOM_*` options are unset in core `autoconf.h`.
  Whenever a `qcom/include/` header guards declarations behind
  `IS_ENABLED(CONFIG_FOO)`, define `-DCONFIG_FOO_MODULE=1` in the consuming
  `Kbuild` (otherwise `modpost` will succeed silently while compiling away
  real calls into `static inline` stubs).
- **Keep `TRACE_INCLUDE_PATH` local**: Any tracepoint header copied into
  `qcom/<subsys>/` must use `#define TRACE_INCLUDE_PATH .` so
  `<trace/define_trace.h>` resolves within the out-of-tree subdir.
