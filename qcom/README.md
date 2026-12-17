# SM8250 (Kona) Qualcomm SoC DLKM Tree (`qcom/`)

Out-of-tree Qualcomm SoC loadable kernel modules (84 modules across 12
subsystems) built against the shared Linux `5.15.197` GKI core (`out/core`)
without modifying core GKI headers or breaking `vmlinux.symvers` KMI/CRC
compatibility.

## Upstream Provenance & License

- **License**: GPL-2.0-only (`SPDX-License-Identifier: GPL-2.0-only` across all imported sources).
- **Upstream Qualcomm Baseline**: `AU_LINUX_KERNEL.PLATFORM.2.0.R1.00.00.00.004.146`
  (`msm-kernel` commit `8b939bbf6d3011c609584555ff690bd1f53af696`).
- **Private Headers (`qcom/include/`)**: Minimal closure of Qualcomm private
  headers (verified zero references from `out/core` `.*.o.cmd`), prepended via
  `LINUXINCLUDE` only for `qcom/*` builds so core GKI ABI remains untouched.

## Migrated Subsystems (84 / 84 `msm-kernel` Modules)

| Order | Subdir | Count | Modules & Key SM8250 Adaptations |
|---:|---|---:|---|
| 1 | `qcom/base/` | 13 | `qcom_ipc_logging`, `cmd-db`, `smem`, `socinfo`, `qcom_hwspinlock`, `qcom_ipcc`, `qcom_pil_info`, `qcom_ramdump`, `qmi_helpers`, `qcom_aoss`, `qcom_rpmh`, `smp2p`, `oplus_mdmrst` |
| 2 | `qcom/clk/` | 7 | `gdsc-regulator`, `clk-qcom`, `clk-rpmh`, `gcc-sm8250`, `gpucc-sm8250` (`qcom,gpucc-kona` 4.19 DT), `dispcc-sm8250` (`CLK_DONT_HOLD_STATE`), `mdss-pll` (7nm DSI PLL) |
| 3 | `qcom/icc/` | 5 | `icc-debug`, `qnoc-qos`, `icc-bcm-voter`, `icc-rpmh`, `qnoc-kona` |
| 4 | `qcom/spmi/` | 10 | `spmi-pmic-arb`, `regmap-spmi`, `qti-regmap-debugfs`, `qcom-spmi-pmic`, `qcom-vadc-common`, `qcom-spmi-adc5` (v3), `rtc-pm8xxx`, `refgen`, `rpmh-regulator`, `qpnp_power_on` |
| 5 | `qcom/pci/` | 1 | `pci_msm_drv` (`legacy_contract` 4.19 DT, `msifix6` clock/MSI guards, `drv_keep_phy_vreg`) |
| 6 | `qcom/scm/` | 13 | `qcom-scm` (`scm-kexec` + `fx3_shmbridge_nodt`), `secure_buffer` (Kona DMA device), `mdt_loader`, `llcc-qcom`, `crypto-qti-tz`, `crypto-qti-common`, `minidump`, `qcom_va_minidump`, `mem_buf_dev`, `msm_dma_iommu_mapping`, `iommu-logger`, `qcom_iommu_util`, `qcom_dma_heaps` |
| 7 | `qcom/usb/` | 5 | `phy-generic`, `phy-msm-snps-hs`, `phy-msm-ssusb-qmp`, `redriver`, `eud` |
| 8 | `qcom/perf/` | 7 | `qcom-cpufreq-hw`, `qcom_llcc_pmu`, `qcom-pmu-lib`, `qcom-dcvs`, `sched-walt`, `msm_performance`, `msm-tsens-driver` |
| 9 | `qcom/storage/` | 6 | `sg`, `phy-qcom-ufs`, `phy-qcom-ufs-qmp-v4`, `phy-qcom-ufs-qmp-v4-kona`, `ufshcd-crypto-qti`, `ufs_qcom` (`ufs-qcom-ice`) |
| 10 | `qcom/pinctrl/` | 4 | `pinctrl-msm` + `pinctrl-kona` (TLMM reserved-ranges `v30h`), `pinctrl-spmi-gpio` (volkey IRQ dispose), `qcom-pdc` |
| 11 | `qcom/ipc_rproc/` | 10 | `qcom_smd`, `qcom_glink_smem`, `qcom_glink_spss`, `glink_probe` (`e5bi`), `rproc_qcom_common`, `qcom_q6v5` + `qcom_q6v5_pas` (`e5bc`), `qrtr-smd` (`e5bv`), `frpc-adsprpc` (`e5ba`..`e5bv`), `mhi_dev_uci` (`modem-r5`) |
| 12 | `qcom/misc/` | 3 | `msm_geni_serial` (BT UART hang fix), `sensors_ssc` (regulator bring-up), `panel_event_notifier` (NULL guard) |

## Cross-Tree Symvers (`external_donor.symvers`)

Supplies 26 exported symbol CRCs needed by `qcom/` modules from outside `qcom/`:
- **24 symbols from this repo's `oplus/` tree**: `qcom_glink` (8), `mhi` (6), `qcom_sysmon` (4), `qrtr` (4), `pdr_interface` (2).
- **2 symbols from legacy `device_info.ko`**: `register_device_proc`, `register_device_proc_for_ufsplus` (used only by `ufs_qcom.ko`).

## Build Command

```sh
OPLUS_TARGET=kebab KDIR=$PWD/out/core ./build.sh qcom-modules
```
