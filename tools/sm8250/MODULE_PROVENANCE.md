# SM8250 实机 5.15 `.ko` 模块来源清单与影子源码防误判指南

> **机器可校验数据源**：`tools/sm8250/module_provenance.json`（schema `sm8250.module-provenance` v1）
> **审计铁律**：在修改或审计任何内核源码文件前，先运行 `python3 -B tools/sm8250/module_provenance.py check <path...>`；凡返回 `SHADOW_*`（退出码 `2`）的本仓上游文件，严禁作为实机运行逻辑依据。

## 1. 基线快照与汇总统计

- **主审计目标**：`kebab`（`boot` = `boot-kebab-5.15.197-g7b054ef37-sm8250-ksulkm-drv.img` `sha256:7b61e5b9c434`；`vendor` = `vendor-kebab-5.15.197-g7e958cd77-sm8250-drv.img` `sha256:f8698074a9ba`）
- **本仓参考 HEAD**：`502255420f81`（`out/core/.config` 为纯 GKI 核心，tree-in `.ko` 仅 `zram.ko` + `zsmalloc.ko` 2 个）
- **下游参考基线**：`msm-kernel` `8b939bbf6d30` / `common` `5f6c469e916c`

| 维度 | 总数 | 本仓编译 (`kernel_sm8250_5.15`) | 非本仓编译 | 非本仓占比 |
|---|---:|---:|---:|---:|
| **唯一 `.ko` 总计**（`boot`∩`vendor`: `videocc-sm8250.ko`） | **191** | **59** | **132** | **69.1%** |
| Boot Ramdisk（含 `kernelsu.ko`） | 139 | 28 | 111 | 79.9% |
| Vendor `lib/modules/5.15/` | 53 | 32 | 21 | 39.6% |

### 按真实构建来源细分（191 唯一模块）

| `origin` 分类 | 说明 | 数量 |
|---|---|---:|
| `this_repo_core` | 本仓内核树内编译 (kernel_sm8250_5.15 out/core) | 2 |
| `this_repo_oplus` | 本仓外部模块编译 (kernel_sm8250_5.15/oplus/) | 57 |
| `msm_kernel` | 下游 msm-kernel 编译 (kernel_platform/msm-kernel) | 67 |
| `common_intree` | 旧 GKI common 树内编译 (kernel_platform/common intree=Y) | 2 |
| `common_msm_src` | 旧 GKI common 环境编译 / 源码位于 msm-kernel | 17 |
| `common_oot` | 旧 GKI common 环境编译 / 外部 OOT (Audio/WLAN/BT/Oplus BSP) | 45 |
| `upstream_lkm` | 独立上游 LKM (KernelSU) | 1 |

- **已迁入 `qcom/` 待打包替换（84 个）**：`clk-qcom.ko`, `clk-rpmh.ko`, `cmd-db.ko`, `crypto-qti-common.ko`, `crypto-qti-tz.ko`, `dispcc-sm8250.ko`, `eud.ko`, `frpc-adsprpc.ko`, `gcc-sm8250.ko`, `gdsc-regulator.ko`, `glink_probe.ko`, `gpucc-sm8250.ko`, `icc-bcm-voter.ko`, `icc-debug.ko`, `icc-rpmh.ko`, `iommu-logger.ko`, `llcc-qcom.ko`, `mdss-pll.ko`, `mdt_loader.ko`, `mem_buf_dev.ko`, `mhi_dev_uci.ko`, `minidump.ko`, `msm-tsens-driver.ko`, `msm_dma_iommu_mapping.ko`, `msm_geni_serial.ko`, `msm_performance.ko`, `oplus_mdmrst.ko`, `panel_event_notifier.ko`, `pci_msm_drv.ko`, `phy-generic.ko`, `phy-msm-snps-hs.ko`, `phy-msm-ssusb-qmp.ko`, `phy-qcom-ufs-qmp-v4-kona.ko`, `phy-qcom-ufs-qmp-v4.ko`, `phy-qcom-ufs.ko`, `pinctrl-kona.ko`, `pinctrl-msm.ko`, `pinctrl-spmi-gpio.ko`, `qcom-cpufreq-hw.ko`, `qcom-dcvs.ko`, `qcom-pdc.ko`, `qcom-pmu-lib.ko`, `qcom-scm.ko`, `qcom-spmi-adc5.ko`, `qcom-spmi-pmic.ko`, `qcom-vadc-common.ko`, `qcom_aoss.ko`, `qcom_dma_heaps.ko`, `qcom_glink_smem.ko`, `qcom_glink_spss.ko`, `qcom_hwspinlock.ko`, `qcom_iommu_util.ko`, `qcom_ipc_logging.ko`, `qcom_ipcc.ko`, `qcom_llcc_pmu.ko`, `qcom_pil_info.ko`, `qcom_q6v5.ko`, `qcom_q6v5_pas.ko`, `qcom_ramdump.ko`, `qcom_rpmh.ko`, `qcom_smd.ko`, `qcom_va_minidump.ko`, `qmi_helpers.ko`, `qnoc-kona.ko`, `qnoc-qos.ko`, `qpnp_power_on.ko`, `qrtr-smd.ko`, `qti-regmap-debugfs.ko`, `redriver.ko`, `refgen.ko`, `regmap-spmi.ko`, `rpmh-regulator.ko`, `rproc_qcom_common.ko`, `rtc-pm8xxx.ko`, `sched-walt.ko`, `secure_buffer.ko`, `sensors_ssc.ko`, `sg.ko`, `smem.ko`, `smp2p.ko`, `socinfo.ko`, `spmi-pmic-arb.ko`, `ufs_qcom.ko`, `ufshcd-crypto-qti.ko`（当前固定基线镜像仍为 donor 二进制；打包新镜像并重新执行 `generate` 后将自动归类为 `this_repo_qcom`）。

### Find X3 (`findx3`) 交叉对比差异

- `findx3` 基线（`boot-findx3-5.15.197-g264a3b5b9-sm8250-ksulkm.img` + `vendor-findx3-5.15.197-g42ca39869-sm8250.img`）共 **185** 个唯一 `.ko`：本仓编译 **51**，非本仓 **134**。
- **来源滞后差异**：`cnss2.ko` (`kebab=this_repo_oplus` vs `findx3=common_oot`), `mhi.ko` (`kebab=this_repo_oplus` vs `findx3=common_msm_src`)
- 仅 `kebab` 存在（6）：`oplus_bsp_ist_down.ko, oplus_bsp_ist_up.ko, oplus_bsp_tri_key.ko, oplus_fastchg.ko, sm8250_pdc_wakeup.ko, sm8250_sleep_stats.ko`

## 2. 影子源码防误判检查用法

```sh
# 1. 审计或改代码前检查单个/多个路径（命中影子陷阱返回退出码 2）
python3 -B tools/sm8250/module_provenance.py check \
  drivers/clk/qcom/gcc-sm8250.c \
  drivers/pci/controller/dwc/pcie-qcom.c \
  oplus/cnss2/pci.c

# 2. 按模块名反查实机 .ko 的真实来源与 vermagic
python3 -B tools/sm8250/module_provenance.py check --module gcc-sm8250.ko pci_msm_drv.ko cnss2.ko

# 3. 检查 git diff / 工作区改动是否误触未编译影子文件
python3 -B tools/sm8250/module_provenance.py check --git-diff HEAD~1..HEAD

# 4. 列出全部高危影子源码陷阱
python3 -B tools/sm8250/module_provenance.py check --list-traps
```

## 3. 影子源码陷阱速查（共 112 条）

以下本仓路径存在源码文件，但**实机实际运行的是外部 `.ko` 或 `oplus/` 模块**（审计这些路径会直接产生类似 P0-4 `gcc-sm8250.c` 的误判）：

| 本仓影子路径 | 陷阱类型 | 实机实际模块 | 真实源码仓库 / 位置 |
|---|---|---|---|
| `drivers/base/regmap/regmap-spmi.c` | `SHADOW_EXTERNAL_MODULE` | `regmap-spmi.ko` | `kernel_platform/msm-kernel`: `drivers/base/regmap/regmap-spmi.c` |
| `drivers/bus/mhi/host/boot.c` | `SHADOW_OPLUS_OVERRIDE` | `mhi.ko` | `kernel_sm8250_5.15`: `oplus/mhi/boot.c, oplus/mhi/debugfs.c, oplus/mhi/init.c (+2)` |
| `drivers/bus/mhi/host/debugfs.c` | `SHADOW_OPLUS_OVERRIDE` | `mhi.ko` | `kernel_sm8250_5.15`: `oplus/mhi/boot.c, oplus/mhi/debugfs.c, oplus/mhi/init.c (+2)` |
| `drivers/bus/mhi/host/init.c` | `SHADOW_OPLUS_OVERRIDE` | `mhi.ko` | `kernel_sm8250_5.15`: `oplus/mhi/boot.c, oplus/mhi/debugfs.c, oplus/mhi/init.c (+2)` |
| `drivers/bus/mhi/host/main.c` | `SHADOW_OPLUS_OVERRIDE` | `mhi.ko` | `kernel_sm8250_5.15`: `oplus/mhi/boot.c, oplus/mhi/debugfs.c, oplus/mhi/init.c (+2)` |
| `drivers/bus/mhi/host/pci_generic.c` | `SHADOW_OPLUS_OVERRIDE` | `mhi_pci_generic.ko` | `kernel_sm8250_5.15`: `oplus/baseband/mhi_pci/pci_generic.c` |
| `drivers/bus/mhi/host/pm.c` | `SHADOW_OPLUS_OVERRIDE` | `mhi.ko` | `kernel_sm8250_5.15`: `oplus/mhi/boot.c, oplus/mhi/debugfs.c, oplus/mhi/init.c (+2)` |
| `drivers/clk/qcom/camcc-sm8250.c` | `SHADOW_OPLUS_OVERRIDE` | `camcc-sm8250.ko` | `kernel_sm8250_5.15`: `oplus/camera_aux/camcc/camcc-sm8250.c` |
| `drivers/clk/qcom/clk-alpha-pll.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-branch.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-hfpll.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-krait.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-pll.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-rcg.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-rcg2.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-regmap-divider.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-regmap-mux-div.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-regmap-mux.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-regmap-phy-mux.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-regmap.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/clk-rpmh.c` | `SHADOW_EXTERNAL_MODULE` | `clk-rpmh.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-rpmh.c` |
| `drivers/clk/qcom/common.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/dispcc-sm8250.c` | `SHADOW_EXTERNAL_MODULE` | `dispcc-sm8250.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/dispcc-sm8250.c` |
| `drivers/clk/qcom/gcc-sm8250.c` | `SHADOW_EXTERNAL_MODULE` | `gcc-sm8250.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/gcc-sm8250.c` |
| `drivers/clk/qcom/gdsc.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/gpucc-sm8250.c` | `SHADOW_EXTERNAL_MODULE` | `gpucc-sm8250.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/gpucc-sm8250.c` |
| `drivers/clk/qcom/reset.c` | `SHADOW_EXTERNAL_MODULE` | `clk-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/clk/qcom/clk-alpha-pll.c, drivers/clk/qcom/clk-branch.c, drivers/clk/qcom/clk-debug.c (+16)` |
| `drivers/clk/qcom/videocc-sm8250.c` | `SHADOW_OPLUS_OVERRIDE` | `videocc-sm8250.ko` | `kernel_sm8250_5.15`: `oplus/camera_aux/videocc/videocc-sm8250.c` |
| `drivers/cpufreq/qcom-cpufreq-hw.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-cpufreq-hw.ko` | `kernel_platform/msm-kernel`: `drivers/cpufreq/qcom-cpufreq-hw.c` |
| `drivers/firmware/qcom_scm-legacy.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-scm.ko` | `kernel_platform/msm-kernel`: `drivers/firmware/qcom_scm-legacy.c, drivers/firmware/qcom_scm-smc.c, drivers/firmware/qcom_scm.c` |
| `drivers/firmware/qcom_scm-smc.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-scm.ko` | `kernel_platform/msm-kernel`: `drivers/firmware/qcom_scm-legacy.c, drivers/firmware/qcom_scm-smc.c, drivers/firmware/qcom_scm.c` |
| `drivers/firmware/qcom_scm.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-scm.ko` | `kernel_platform/msm-kernel`: `drivers/firmware/qcom_scm-legacy.c, drivers/firmware/qcom_scm-smc.c, drivers/firmware/qcom_scm.c` |
| `drivers/hwspinlock/qcom_hwspinlock.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_hwspinlock.ko` | `kernel_platform/msm-kernel`: `drivers/hwspinlock/qcom_hwspinlock.c` |
| `drivers/iio/adc/qcom-spmi-adc5.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-spmi-adc5.ko` | `kernel_platform/msm-kernel`: `drivers/iio/adc/qcom-spmi-adc5.c` |
| `drivers/iio/adc/qcom-vadc-common.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-vadc-common.ko` | `kernel_platform/msm-kernel`: `drivers/iio/adc/qcom-vadc-common.c` |
| `drivers/interconnect/qcom/bcm-voter.c` | `SHADOW_EXTERNAL_MODULE` | `icc-bcm-voter.ko` | `kernel_platform/msm-kernel`: `drivers/interconnect/qcom/bcm-voter.c` |
| `drivers/interconnect/qcom/icc-rpmh.c` | `SHADOW_EXTERNAL_MODULE` | `icc-rpmh.ko` | `kernel_platform/msm-kernel`: `drivers/interconnect/qcom/icc-rpmh.c` |
| `drivers/interconnect/qcom/sm8250.c` | `SHADOW_EXTERNAL_MODULE` | `qnoc-kona.ko` | `kernel_platform/msm-kernel`: `drivers/interconnect/qcom/kona.c` |
| `drivers/iommu/arm/arm-smmu/` | `SHADOW_OPLUS_OVERRIDE` | `arm_smmu.ko` | `kernel_sm8250_5.15`: `oplus/arm_smmu/arm-smmu-debug.c, oplus/arm_smmu/arm-smmu-impl.c, oplus/arm_smmu/arm-smmu-nvidia.c (+3)` |
| `drivers/iommu/arm/arm-smmu/arm-smmu-impl.c` | `SHADOW_OPLUS_OVERRIDE` | `arm_smmu.ko` | `kernel_sm8250_5.15`: `oplus/arm_smmu/arm-smmu-debug.c, oplus/arm_smmu/arm-smmu-impl.c, oplus/arm_smmu/arm-smmu-nvidia.c (+3)` |
| `drivers/iommu/arm/arm-smmu/arm-smmu-nvidia.c` | `SHADOW_OPLUS_OVERRIDE` | `arm_smmu.ko` | `kernel_sm8250_5.15`: `oplus/arm_smmu/arm-smmu-debug.c, oplus/arm_smmu/arm-smmu-impl.c, oplus/arm_smmu/arm-smmu-nvidia.c (+3)` |
| `drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c` | `SHADOW_OPLUS_OVERRIDE` | `arm_smmu.ko` | `kernel_sm8250_5.15`: `oplus/arm_smmu/arm-smmu-debug.c, oplus/arm_smmu/arm-smmu-impl.c, oplus/arm_smmu/arm-smmu-nvidia.c (+3)` |
| `drivers/iommu/arm/arm-smmu/arm-smmu.c` | `SHADOW_OPLUS_OVERRIDE` | `arm_smmu.ko` | `kernel_sm8250_5.15`: `oplus/arm_smmu/arm-smmu-debug.c, oplus/arm_smmu/arm-smmu-impl.c, oplus/arm_smmu/arm-smmu-nvidia.c (+3)` |
| `drivers/irqchip/qcom-pdc.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-pdc.ko` | `kernel_platform/msm-kernel`: `drivers/irqchip/qcom-pdc.c` |
| `drivers/mailbox/qcom-ipcc.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_ipcc.ko` | `kernel_platform/msm-kernel`: `drivers/mailbox/qcom-ipcc.c` |
| `drivers/mfd/qcom-spmi-pmic.c` | `SHADOW_EXTERNAL_MODULE` | `qcom-spmi-pmic.ko` | `kernel_platform/msm-kernel`: `drivers/mfd/qcom-spmi-pmic.c` |
| `drivers/net/ethernet/qualcomm/rmnet/` | `SHADOW_OPLUS_OVERRIDE` | `rmnet.ko` | `kernel_sm8250_5.15`: `oplus/baseband/rmnet/rmnet_config.c, oplus/baseband/rmnet/rmnet_handlers.c, oplus/baseband/rmnet/rmnet_map_command.c (+2)` |
| `drivers/net/ethernet/qualcomm/rmnet/rmnet_config.c` | `SHADOW_OPLUS_OVERRIDE` | `rmnet.ko` | `kernel_sm8250_5.15`: `oplus/baseband/rmnet/rmnet_config.c, oplus/baseband/rmnet/rmnet_handlers.c, oplus/baseband/rmnet/rmnet_map_command.c (+2)` |
| `drivers/net/ethernet/qualcomm/rmnet/rmnet_handlers.c` | `SHADOW_OPLUS_OVERRIDE` | `rmnet.ko` | `kernel_sm8250_5.15`: `oplus/baseband/rmnet/rmnet_config.c, oplus/baseband/rmnet/rmnet_handlers.c, oplus/baseband/rmnet/rmnet_map_command.c (+2)` |
| `drivers/net/ethernet/qualcomm/rmnet/rmnet_map_command.c` | `SHADOW_OPLUS_OVERRIDE` | `rmnet.ko` | `kernel_sm8250_5.15`: `oplus/baseband/rmnet/rmnet_config.c, oplus/baseband/rmnet/rmnet_handlers.c, oplus/baseband/rmnet/rmnet_map_command.c (+2)` |
| `drivers/net/ethernet/qualcomm/rmnet/rmnet_map_data.c` | `SHADOW_OPLUS_OVERRIDE` | `rmnet.ko` | `kernel_sm8250_5.15`: `oplus/baseband/rmnet/rmnet_config.c, oplus/baseband/rmnet/rmnet_handlers.c, oplus/baseband/rmnet/rmnet_map_command.c (+2)` |
| `drivers/net/ethernet/qualcomm/rmnet/rmnet_vnd.c` | `SHADOW_OPLUS_OVERRIDE` | `rmnet.ko` | `kernel_sm8250_5.15`: `oplus/baseband/rmnet/rmnet_config.c, oplus/baseband/rmnet/rmnet_handlers.c, oplus/baseband/rmnet/rmnet_map_command.c (+2)` |
| `drivers/nfc/nxp-nci/core.c` | `SHADOW_OPLUS_OVERRIDE` | `nxp-nci.ko` | `kernel_sm8250_5.15`: `oplus/nfc/nfc/common.c, oplus/nfc/nfc/common_nxp.c, oplus/nfc/nfc/common_qcom.c (+2)` |
| `drivers/nfc/nxp-nci/firmware.c` | `SHADOW_OPLUS_OVERRIDE` | `nxp-nci.ko` | `kernel_sm8250_5.15`: `oplus/nfc/nfc/common.c, oplus/nfc/nfc/common_nxp.c, oplus/nfc/nfc/common_qcom.c (+2)` |
| `drivers/pci/controller/dwc/pcie-qcom.c` | `SHADOW_RUNTIME_OVERRIDDEN` | `pci_msm_drv.ko` | `kernel_platform/msm-kernel`: `drivers/pci/controller/pci-msm-msi.c, drivers/pci/controller/pci-msm.c` |
| `drivers/pinctrl/qcom/pinctrl-msm.c` | `SHADOW_EXTERNAL_MODULE` | `pinctrl-msm.ko` | `kernel_platform/msm-kernel`: `drivers/pinctrl/qcom/pinctrl-msm.c` |
| `drivers/pinctrl/qcom/pinctrl-sm8250.c` | `SHADOW_EXTERNAL_MODULE` | `pinctrl-kona.ko` | `kernel_platform/msm-kernel`: `drivers/pinctrl/qcom/pinctrl-kona.c` |
| `drivers/pinctrl/qcom/pinctrl-spmi-gpio.c` | `SHADOW_EXTERNAL_MODULE` | `pinctrl-spmi-gpio.ko` | `kernel_platform/msm-kernel`: `drivers/pinctrl/qcom/pinctrl-spmi-gpio.c` |
| `drivers/regulator/qcom-rpmh-regulator.c` | `SHADOW_EXTERNAL_MODULE` | `rpmh-regulator.ko` | `kernel_platform/msm-kernel`: `drivers/regulator/rpmh-regulator.c` |
| `drivers/remoteproc/qcom_common.c` | `SHADOW_EXTERNAL_MODULE` | `rproc_qcom_common.ko` | `kernel_platform/msm-kernel`: `drivers/remoteproc/qcom_common.c, drivers/remoteproc/qcom_tracepoints.c` |
| `drivers/remoteproc/qcom_pil_info.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_pil_info.ko` | `kernel_platform/msm-kernel`: `drivers/remoteproc/qcom_pil_info.c` |
| `drivers/remoteproc/qcom_q6v5.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_q6v5.ko` | `kernel_platform/msm-kernel`: `drivers/remoteproc/qcom_q6v5.c` |
| `drivers/remoteproc/qcom_q6v5_pas.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_q6v5_pas.ko` | `kernel_platform/msm-kernel`: `drivers/remoteproc/qcom_q6v5_pas.c` |
| `drivers/remoteproc/qcom_sysmon.c` | `SHADOW_OPLUS_OVERRIDE` | `qcom_sysmon.ko` | `kernel_sm8250_5.15`: `oplus/qcom_ipc/qcom_sysmon.c` |
| `drivers/rpmsg/qcom_glink_native.c` | `SHADOW_OPLUS_OVERRIDE` | `qcom_glink.ko` | `kernel_sm8250_5.15`: `oplus/qcom_ipc/qcom_glink_memshare.c, oplus/qcom_ipc/qcom_glink_native.c, oplus/qcom_ipc/qcom_glink_ssr.c` |
| `drivers/rpmsg/qcom_glink_smem.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_glink_smem.ko` | `kernel_platform/msm-kernel`: `drivers/rpmsg/qcom_glink_smem.c` |
| `drivers/rpmsg/qcom_glink_ssr.c` | `SHADOW_OPLUS_OVERRIDE` | `qcom_glink.ko` | `kernel_sm8250_5.15`: `oplus/qcom_ipc/qcom_glink_memshare.c, oplus/qcom_ipc/qcom_glink_native.c, oplus/qcom_ipc/qcom_glink_ssr.c` |
| `drivers/rpmsg/qcom_smd.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_smd.ko` | `kernel_platform/msm-kernel`: `drivers/rpmsg/qcom_smd.c` |
| `drivers/rtc/rtc-pm8xxx.c` | `SHADOW_EXTERNAL_MODULE` | `rtc-pm8xxx.ko` | `kernel_platform/msm-kernel`: `drivers/rtc/rtc-pm8xxx.c` |
| `drivers/scsi/sg.c` | `SHADOW_EXTERNAL_MODULE` | `sg.ko` | `kernel_platform/msm-kernel`: `drivers/scsi/sg.c` |
| `drivers/scsi/ufs/ufs-qcom-ice.c` | `SHADOW_EXTERNAL_MODULE` | `ufs_qcom.ko` | `kernel_platform/msm-kernel`: `drivers/scsi/ufs/ufs-qcom-ice.c, drivers/scsi/ufs/ufs-qcom.c` |
| `drivers/scsi/ufs/ufs-qcom.c` | `SHADOW_EXTERNAL_MODULE` | `ufs_qcom.ko` | `kernel_platform/msm-kernel`: `drivers/scsi/ufs/ufs-qcom-ice.c, drivers/scsi/ufs/ufs-qcom.c` |
| `drivers/soc/qcom/cmd-db.c` | `SHADOW_EXTERNAL_MODULE` | `cmd-db.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/cmd-db.c` |
| `drivers/soc/qcom/llcc-qcom.c` | `SHADOW_EXTERNAL_MODULE` | `llcc-qcom.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/llcc-qcom.c` |
| `drivers/soc/qcom/mdt_loader.c` | `SHADOW_EXTERNAL_MODULE` | `mdt_loader.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/mdt_loader.c` |
| `drivers/soc/qcom/pdr_interface.c` | `SHADOW_OPLUS_OVERRIDE` | `pdr_interface.ko` | `kernel_sm8250_5.15`: `oplus/qcom_ipc/pdr_interface.c` |
| `drivers/soc/qcom/qcom_aoss.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_aoss.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/qcom_aoss.c` |
| `drivers/soc/qcom/qmi_encdec.c` | `SHADOW_EXTERNAL_MODULE` | `qmi_helpers.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/qmi_encdec.c, drivers/soc/qcom/qmi_interface.c` |
| `drivers/soc/qcom/qmi_interface.c` | `SHADOW_EXTERNAL_MODULE` | `qmi_helpers.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/qmi_encdec.c, drivers/soc/qcom/qmi_interface.c` |
| `drivers/soc/qcom/rpmh-rsc.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_rpmh.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/rpmh-rsc.c, drivers/soc/qcom/rpmh.c` |
| `drivers/soc/qcom/rpmh.c` | `SHADOW_EXTERNAL_MODULE` | `qcom_rpmh.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/rpmh-rsc.c, drivers/soc/qcom/rpmh.c` |
| `drivers/soc/qcom/smem.c` | `SHADOW_EXTERNAL_MODULE` | `smem.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/smem.c` |
| `drivers/soc/qcom/smp2p.c` | `SHADOW_EXTERNAL_MODULE` | `smp2p.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/smp2p.c` |
| `drivers/soc/qcom/socinfo.c` | `SHADOW_EXTERNAL_MODULE` | `socinfo.ko` | `kernel_platform/msm-kernel`: `drivers/soc/qcom/socinfo.c` |
| `drivers/spmi/spmi-pmic-arb.c` | `SHADOW_EXTERNAL_MODULE` | `spmi-pmic-arb.ko` | `kernel_platform/msm-kernel`: `drivers/spmi/spmi-pmic-arb.c` |
| `drivers/usb/dwc3/dwc3-qcom.c` | `SHADOW_RUNTIME_OVERRIDDEN` | `dwc3-msm.ko` | `kernel_sm8250_5.15`: `oplus/dwc3_msm/debug_ipc.c, oplus/dwc3_msm/dwc3-msm-core.c, oplus/dwc3_msm/dwc3-msm-ops.c` |
| `drivers/usb/phy/phy-generic.c` | `SHADOW_EXTERNAL_MODULE` | `phy-generic.ko` | `kernel_platform/msm-kernel`: `drivers/usb/phy/phy-generic.c` |
| `net/qrtr/af_qrtr.c` | `SHADOW_OPLUS_OVERRIDE` | `qrtr.ko` | `kernel_sm8250_5.15`: `oplus/qrtr/af_qrtr.c, oplus/qrtr/ns.c` |
| `net/qrtr/mhi.c` | `SHADOW_EXTERNAL_MODULE` | `qrtr_mhi.ko` | `kernel_platform/common`: `net/qrtr/mhi.c` |
| `net/qrtr/ns.c` | `SHADOW_OPLUS_OVERRIDE` | `qrtr.ko` | `kernel_sm8250_5.15`: `oplus/qrtr/af_qrtr.c, oplus/qrtr/ns.c` |
| `net/qrtr/smd.c` | `SHADOW_EXTERNAL_MODULE` | `qrtr-smd.ko` | `kernel_platform/msm-kernel`: `net/qrtr/smd.c` |
| `net/wireless/ap.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/chan.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/core.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/debugfs.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/ethtool.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/ibss.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/mesh.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/mlme.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/nl80211.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/ocb.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/of.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/pmsr.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/radiotap.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/reg.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/scan.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/sme.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/sysfs.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/trace.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/util.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/wext-compat.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |
| `net/wireless/wext-sme.c` | `SHADOW_EXTERNAL_MODULE` | `cfg80211.ko` | `kernel_platform/common`: `net/wireless/ap.c, net/wireless/chan.c, net/wireless/core.c (+18)` |

## 4. 全部 191 个实机 `.ko` 完整来源清单

### 4.1 `this_repo_core` — 本仓内核树内编译 (kernel_sm8250_5.15 out/core)（2 个）

| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |
|---|---|---|---|---|---|
| `zram.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:drivers/block/zram/zcomp.c` (+1) | NONE |
| `zsmalloc.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:mm/zsmalloc.c` | NONE |

### 4.2 `this_repo_oplus` — 本仓外部模块编译 (kernel_sm8250_5.15/oplus/)（57 个）

| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |
|---|---|---|---|---|---|
| `arm_smmu.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/arm_smmu/arm-smmu-debug.c` (+5) | `OPLUS_OVERRIDE` (4) |
| `audio_extend_dlkm.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/audio/oppo/driver/audio_extend_drv.c` | NONE |
| `aw8697.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/aw8697/aw8697.c` | NONE |
| `camcc-sm8250.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/camera_aux/camcc/camcc-sm8250.c` | `OPLUS_OVERRIDE` (1) |
| `camera.ko` | vendor | `20f66db4457b` | `gc3b749d10136` | `kernel_sm8250_5.15:oplus/camera/drivers/cam_cdm/cam_cdm_core_common.c` (+208) | NONE |
| `cnss2.ko` | vendor | `8d7cf4db3a07` | `g7e958cd7737b` | `kernel_sm8250_5.15:oplus/cnss2/bus.c` (+9) | NONE |
| `dwc3-msm.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/dwc3_msm/debug_ipc.c` (+2) | NONE |
| `goodix_optical_fp.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/goodix_fp/goodix_optical_fp/gf_netlink.c` (+2) | NONE |
| `haptic_feedback.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/aw8697/haptic_feedback.c` | NONE |
| `leds-qpnp-flash-v2.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/camera_aux/flash_led/leds-qpnp-flash-v2.c` | NONE |
| `machine_dlkm.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/audio/asoc/kona.c` | NONE |
| `mhi.ko` | boot | `8d7cf4db3a07` | `gf964ebfb2a45` | `kernel_sm8250_5.15:oplus/mhi/boot.c` (+4) | `OPLUS_OVERRIDE` (5) |
| `mhi_dev_satellite.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/mhi_satellite/mhi_satellite_upstream.c` | NONE |
| `mhi_pci_generic.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/mhi_pci/pci_generic.c` | `OPLUS_OVERRIDE` (1) |
| `msm-cvp.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/synx_cvp/cvp/cvp_core_hfi.c` (+15) | NONE |
| `msm-vidc.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/msm_vidc/hfi_ar50.c` (+23) | NONE |
| `msm_drm.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/display/msm/dsi/dsi_catalog.c` (+102) | NONE |
| `msm_kgsl.ko` | boot | `8d7cf4db3a07` | `g264a3b5b9309` | `kernel_sm8250_5.15:oplus/kgsl/adreno.c` (+75) | NONE |
| `nxp-nci.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/nfc/nfc/common.c` (+4) | `OPLUS_OVERRIDE` (2) |
| `oplus_bq28z610_bms.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/charging/oplus_gauge_bms/oplus_bq28z610_bms.c` | NONE |
| `oplus_bsp_ist_down.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/tri_state_key/ist_hall_ic/hall_ist8801_down.c` | NONE |
| `oplus_bsp_ist_up.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/tri_state_key/ist_hall_ic/hall_ist8801_up.c` | NONE |
| `oplus_bsp_tp_custom.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/tp_custom/src/touch.c` | NONE |
| `oplus_bsp_tri_key.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/tri_state_key/oplus_tri_key.c` (+3) | NONE |
| `oplus_fastchg.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/charging/oplus_fastchg/oplus_fastchg_core.c` (+2) | NONE |
| `oplus_fp_common.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/goodix_fp/oplus_fp_common/fingerprint_event.c` (+1) | NONE |
| `oplus_kmsg_wb.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/kmsg_wb/oplus_kmsg_wb.c` | NONE |
| `oplus_sensor.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/sensor/src/oplus_pad_als_info.c` (+2) | NONE |
| `pdr_interface.ko` | boot | `8d7cf4db3a07` | `g264a3b5b9309` | `kernel_sm8250_5.15:oplus/qcom_ipc/pdr_interface.c` | `OPLUS_OVERRIDE` (1) |
| `pinctrl_lpi_dlkm.ko` | boot | `8d7cf4db3a07` | `g264a3b5b9309` | `kernel_sm8250_5.15:oplus/audio/soc/pinctrl-lpi.c` | NONE |
| `pm8008-pinctrl-gpio.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/camera_aux/pm8008/pm8008-pinctrl-gpio.c` | NONE |
| `q6_dlkm.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/audio/dsp/adsp_err.c` (+19) | NONE |
| `qcom-i2c-pmic.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/camera_aux/pm8008/qcom-i2c-pmic.c` | NONE |
| `qcom_apr.ko` | boot | `8d7cf4db3a07` | `g264a3b5b9309` | `kernel_sm8250_5.15:oplus/qcom_ipc/apr.c` | NONE |
| `qcom_esoc.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/qcom_esoc/esoc-mdm-4x.c` (+5) | NONE |
| `qcom_glink.ko` | boot | `8d7cf4db3a07` | `g264a3b5b9309` | `kernel_sm8250_5.15:oplus/qcom_ipc/qcom_glink_memshare.c` (+2) | `OPLUS_OVERRIDE` (2) |
| `qcom_pm8008-regulator.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/camera_aux/pm8008/qcom_pm8008-regulator.c` | NONE |
| `qcom_sysmon.ko` | boot | `8d7cf4db3a07` | `g264a3b5b9309` | `kernel_sm8250_5.15:oplus/qcom_ipc/qcom_sysmon.c` | `OPLUS_OVERRIDE` (1) |
| `qpnp-pdphy.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/usbpd/qpnp-pdphy.c` | NONE |
| `qpnp-smb5-main.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/charging/oplus_smb5/battery-profile-loader.c` (+9) | NONE |
| `qrtr.ko` | boot | `8d7cf4db3a07` | `g264a3b5b9309` | `kernel_sm8250_5.15:oplus/qrtr/af_qrtr.c` (+1) | `OPLUS_OVERRIDE` (2) |
| `qseecom.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/qseecom/qseecom_dev.c` (+1) | NONE |
| `rmnet.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/rmnet/rmnet_config.c` (+4) | `OPLUS_OVERRIDE` (5) |
| `rq_stats.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/rq_stats/rq_stats.c` | NONE |
| `sm8250_bt_wakeup_fix.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/sm8250_bt_wakeup_fix/sm8250_bt_wakeup_fix.c` | NONE |
| `sm8250_cdsp_boot.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/cdsp_boot/sm8250_cdsp_boot.c` | NONE |
| `sm8250_cnss_s2idle_fix.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/sm8250_cnss_s2idle_fix/sm8250_cnss_s2idle_fix.c` | NONE |
| `sm8250_esoc_subsys_shim.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/sm8250_esoc_subsys_shim/sm8250_esoc_subsys_shim.c` | NONE |
| `sm8250_mhi_net.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/mhi_net/mhi_net.c` | NONE |
| `sm8250_mhi_pci.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/mhi_pci/pci_generic.c` | NONE |
| `sm8250_pdc_wakeup.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/sm8250_pdc_wakeup/sm8250_pdc_wakeup.c` | NONE |
| `sm8250_rmnet_ctl.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/baseband/sm8250_rmnet_ctl/sm8250_rmnet_ctl.c` | NONE |
| `sm8250_sleep_stats.ko` | vendor | `8d7cf4db3a07` | `g0fa271a157c9` | `kernel_sm8250_5.15:oplus/sm8250_sleep_stats/sm8250_sleep_stats.c` | NONE |
| `smp2p_sleepstate.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/smp2p_sleepstate/smp2p_sleepstate.c` | NONE |
| `synx-driver.ko` | vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/synx_cvp/synx/synx.c` (+2) | NONE |
| `usbpd.ko` | boot | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/usbpd/policy_engine.c` | NONE |
| `videocc-sm8250.ko` | boot+vendor | `20f66db4457b` | `g20f66db4457b` | `kernel_sm8250_5.15:oplus/camera_aux/videocc/videocc-sm8250.c` | `OPLUS_OVERRIDE` (1) |

### 4.4 `msm_kernel` — 下游 msm-kernel 编译 (kernel_platform/msm-kernel)（67 个）

| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |
|---|---|---|---|---|---|
| `clk-qcom.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/clk/qcom/clk-alpha-pll.c` (+18) | `DIVERGED` (15) |
| `clk-rpmh.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/clk/qcom/clk-rpmh.c` | `DIVERGED` (1) |
| `cmd-db.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/cmd-db.c` | `DIVERGED` (1) |
| `dispcc-sm8250.ko` | boot | `8b939bbf6d30` | `g20d270b0c99c` | `kernel_platform/msm-kernel:drivers/clk/qcom/dispcc-sm8250.c` | `DIVERGED` (1) |
| `eud.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/eud.c` | NONE |
| `frpc-adsprpc.ko` | boot | `8b939bbf6d30` | `g9d6b758bf264` | `kernel_platform/msm-kernel:drivers/char/adsprpc.c` (+2) | NONE |
| `gcc-sm8250.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/clk/qcom/gcc-sm8250.c` | `DIVERGED` (1) |
| `gdsc-regulator.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/clk/qcom/gdsc-regulator.c` | NONE |
| `glink_probe.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/glink_probe.c` | NONE |
| `gpucc-sm8250.ko` | boot | `8b939bbf6d30` | `gfb862cc14bb2-dirty` | `kernel_platform/msm-kernel:drivers/clk/qcom/gpucc-sm8250.c` | `DIVERGED` (1) |
| `icc-bcm-voter.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/interconnect/qcom/bcm-voter.c` | `DIVERGED` (1) |
| `icc-debug.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/interconnect/qcom/icc-debug.c` | NONE |
| `icc-rpmh.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/interconnect/qcom/icc-rpmh.c` | `DIVERGED` (1) |
| `llcc-qcom.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/llcc-qcom.c` | `DIVERGED` (1) |
| `mdss-pll.ko` | boot | `8b939bbf6d30` | `g0f4707b7f39f` | `kernel_platform/msm-kernel` | NONE |
| `mdt_loader.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/mdt_loader.c` | `DIVERGED` (1) |
| `mem_buf_dev.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/mem_buf/mem-buf-dev-gh.c` (+3) | NONE |
| `msm-tsens-driver.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/thermal/qcom/msm-tsens.c` (+5) | NONE |
| `msm_dma_iommu_mapping.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/iommu/msm_dma_iommu_mapping.c` | NONE |
| `msm_performance.ko` | boot | `8b939bbf6d30` | `g04caf9a32d6a` | `kernel_platform/msm-kernel:drivers/soc/qcom/msm_performance.c` | NONE |
| `oplus_mdmrst.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/oplus/mdmrst/` | NONE |
| `phy-generic.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/usb/phy/phy-generic.c` | `IDENTICAL` (1) |
| `phy-msm-snps-hs.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/usb/phy/phy-msm-snps-hs.c` | NONE |
| `phy-msm-ssusb-qmp.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/usb/phy/phy-msm-ssusb-qmp.c` | NONE |
| `pinctrl-kona.ko` | boot | `8b939bbf6d30` | `-` | `kernel_platform/msm-kernel:drivers/pinctrl/qcom/pinctrl-kona.c` | NONE |
| `pinctrl-msm.ko` | boot | `8b939bbf6d30` | `-` | `kernel_platform/msm-kernel:drivers/pinctrl/qcom/pinctrl-msm.c` | `DIVERGED` (1) |
| `qcom-cpufreq-hw.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/cpufreq/qcom-cpufreq-hw.c` | `DIVERGED` (1) |
| `qcom-dcvs.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/dcvs/dcvs.c` (+3) | NONE |
| `qcom-pdc.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/irqchip/qcom-pdc.c` | `DIVERGED` (1) |
| `qcom-pmu-lib.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/dcvs/pmu_lib.c` | NONE |
| `qcom-scm.ko` | boot | `8b939bbf6d30` | `g501687be6bb4` | `kernel_platform/msm-kernel:drivers/firmware/qcom_scm-legacy.c` (+2) | `DIVERGED` (3) |
| `qcom-spmi-adc5.ko` | boot | `8b939bbf6d30` | `-` | `kernel_platform/msm-kernel:drivers/iio/adc/qcom-spmi-adc5.c` | `DIVERGED` (1) |
| `qcom-spmi-pmic.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/mfd/qcom-spmi-pmic.c` | `DIVERGED` (1) |
| `qcom-vadc-common.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/iio/adc/qcom-vadc-common.c` | `DIVERGED` (1) |
| `qcom_aoss.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/qcom_aoss.c` | `DIVERGED` (1) |
| `qcom_dma_heaps.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/dma-buf/heaps/../../../mm/oplus_mm/mm_boost_pool/oplus_boost_pool.c` (+11) | NONE |
| `qcom_glink_smem.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/rpmsg/qcom_glink_smem.c` | `DIVERGED` (1) |
| `qcom_glink_spss.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/rpmsg/qcom_glink_spss.c` | NONE |
| `qcom_hwspinlock.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/hwspinlock/qcom_hwspinlock.c` | `DIVERGED` (1) |
| `qcom_ipc_logging.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:kernel/trace/ipc_logging.c` (+1) | NONE |
| `qcom_ipcc.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/mailbox/qcom-ipcc.c` | `IDENTICAL` (1) |
| `qcom_llcc_pmu.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/perf/qcom_llcc_pmu.c` | NONE |
| `qcom_pil_info.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/remoteproc/qcom_pil_info.c` | `DIVERGED` (1) |
| `qcom_q6v5.ko` | boot | `8b939bbf6d30` | `g305726c66d5b` | `kernel_platform/msm-kernel:drivers/remoteproc/qcom_q6v5.c` | `DIVERGED` (1) |
| `qcom_q6v5_pas.ko` | boot | `8b939bbf6d30` | `g5b9d438f1c10` | `kernel_platform/msm-kernel:drivers/remoteproc/qcom_q6v5_pas.c` | `DIVERGED` (1) |
| `qcom_ramdump.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/qcom_ramdump.c` | NONE |
| `qcom_rpmh.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/rpmh-rsc.c` (+1) | `DIVERGED` (2) |
| `qcom_smd.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/rpmsg/qcom_smd.c` | `IDENTICAL` (1) |
| `qcom_va_minidump.ko` | boot | `8b939bbf6d30` | `g04caf9a32d6a` | `kernel_platform/msm-kernel:drivers/soc/qcom/qcom_va_minidump.c` | NONE |
| `qmi_helpers.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/qmi_encdec.c` (+1) | `DIVERGED` (2) |
| `qnoc-kona.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/interconnect/qcom/kona.c` | NONE |
| `qnoc-qos.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/interconnect/qcom/qnoc-qos.c` | NONE |
| `qrtr-smd.ko` | boot | `8b939bbf6d30` | `g9d6b758bf264` | `kernel_platform/msm-kernel:net/qrtr/smd.c` | `DIVERGED` (1) |
| `qti-regmap-debugfs.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/base/regmap/qti-regmap-debugfs.c` | NONE |
| `redriver.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/usb/redriver/redriver.c` | NONE |
| `refgen.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/regulator/refgen.c` | NONE |
| `regmap-spmi.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/base/regmap/regmap-spmi.c` | `IDENTICAL` (1) |
| `rpmh-regulator.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/regulator/rpmh-regulator.c` | NONE |
| `rproc_qcom_common.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/remoteproc/qcom_common.c` (+1) | `DIVERGED` (1) |
| `rtc-pm8xxx.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/rtc/rtc-pm8xxx.c` | `DIVERGED` (1) |
| `sched-walt.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:kernel/sched/walt/boost.c` (+14) | NONE |
| `secure_buffer.ko` | boot | `8b939bbf6d30` | `gb91cde6b45a3` | `kernel_platform/msm-kernel:drivers/soc/qcom/secure_buffer.c` | NONE |
| `sg.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/scsi/sg.c` | `IDENTICAL` (1) |
| `smem.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/smem.c` | `DIVERGED` (1) |
| `smp2p.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/smp2p.c` | `DIVERGED` (1) |
| `socinfo.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/socinfo.c` | `DIVERGED` (1) |
| `spmi-pmic-arb.ko` | boot | `8b939bbf6d30` | `g8b939bbf6d30-dirty` | `kernel_platform/msm-kernel:drivers/spmi/spmi-pmic-arb.c` | `DIVERGED` (1) |

### 4.5 `common_intree` — 旧 GKI common 树内编译 (kernel_platform/common intree=Y)（2 个）

| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |
|---|---|---|---|---|---|
| `cfg80211.ko` | vendor | `5f6c469e916c` | `g5f6c469e916c-dirty` | `kernel_platform/common:net/wireless/ap.c` (+20) | `IDENTICAL` (21) |
| `qrtr_mhi.ko` | vendor | `5f6c469e916c` | `g5f6c469e916c-dirty` | `kernel_platform/common:net/qrtr/mhi.c` | `IDENTICAL` (1) |

### 4.6 `common_msm_src` — 旧 GKI common 环境编译 / 源码位于 msm-kernel（17 个）

| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |
|---|---|---|---|---|---|
| `crypto-qti-common.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/soc/qcom/crypto-qti-common.c` | NONE |
| `crypto-qti-tz.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/soc/qcom/crypto-qti-tz.c` | NONE |
| `iommu-logger.ko` | boot | `5f6c469e916c` | `g5f6c469e916c-dirty` | `kernel_platform/msm-kernel:drivers/iommu/iommu-logger.c` | NONE |
| `mhi_dev_uci.ko` | vendor | `5f6c469e916c` | `gb8beaee00dea-dirty` | `kernel_platform/msm-kernel:drivers/bus/mhi/devices/mhi_uci.c` | NONE |
| `minidump.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/soc/qcom/md_stacktrace.c` (+6) | NONE |
| `msm_geni_serial.ko` | vendor | `5f6c469e916c` | `gc2ceb32c0830-dirty` | `kernel_platform/msm-kernel:drivers/tty/serial/msm_geni_serial.c` | NONE |
| `panel_event_notifier.ko` | vendor | `5f6c469e916c` | `gb67a4111232b-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/panel_event_notifier.c` | NONE |
| `pci_msm_drv.ko` | vendor | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/pci/controller/pci-msm-msi.c` (+1) | NONE |
| `phy-qcom-ufs-qmp-v4-kona.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/phy/qualcomm/phy-qcom-ufs-qmp-v4-kona.c` | NONE |
| `phy-qcom-ufs-qmp-v4.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/phy/qualcomm/phy-qcom-ufs-qmp-v4.c` | NONE |
| `phy-qcom-ufs.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/phy/qualcomm/phy-qcom-ufs.c` | NONE |
| `pinctrl-spmi-gpio.ko` | boot | `5f6c469e916c` | `g1d117f266b0d-dirty` | `kernel_platform/msm-kernel:drivers/pinctrl/qcom/pinctrl-spmi-gpio.c` | `DIVERGED` (1) |
| `qcom_iommu_util.ko` | boot | `5f6c469e916c` | `g5f6c469e916c-dirty` | `kernel_platform/msm-kernel:drivers/iommu/dma-mapping-fast.c` (+5) | NONE |
| `qpnp_power_on.ko` | vendor | `5f6c469e916c` | `gb67a4111232b-dirty` | `kernel_platform/msm-kernel:drivers/input/misc/qpnp-power-on.c` | NONE |
| `sensors_ssc.ko` | boot | `5f6c469e916c` | `gc2ceb32c0830-dirty` | `kernel_platform/msm-kernel:drivers/soc/qcom/sensors_ssc.c` | NONE |
| `ufs_qcom.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/scsi/ufs/ufs-qcom-ice.c` (+1) | `DIVERGED` (2) |
| `ufshcd-crypto-qti.ko` | boot | `5f6c469e916c` | `-` | `kernel_platform/msm-kernel:drivers/scsi/ufs/ufshcd-crypto-qti.c` | NONE |

### 4.7 `common_oot` — 旧 GKI common 环境编译 / 外部 OOT (Audio/WLAN/BT/Oplus BSP)（45 个）

| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |
|---|---|---|---|---|---|
| `adsp_loader_dlkm.ko` | boot | `5f6c469e916c` | `g84f36a1d7aae-dirty` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `ak4376_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `bolero_cdc_dlkm.ko` | boot | `5f6c469e916c` | `g84f36a1d7aae-dirty` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `boot_mode.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:oplus/kernel` | NONE |
| `btpower.ko` | vendor | `5f6c469e916c` | `gc2ceb32c0830-dirty` | `external:vendor/qcom/opensource/bt-kernel` | NONE |
| `buildvariant.ko` | vendor | `5f6c469e916c` | `gb67a4111232b-dirty` | `external:oplus/kernel` | NONE |
| `cnss_nl.ko` | vendor | `5f6c469e916c` | `gf9ca90b15af5-dirty` | `external:vendor/qcom/opensource/wlan` | NONE |
| `cnss_plat_ipc_qmi_svc.ko` | vendor | `5f6c469e916c` | `gf9ca90b15af5-dirty` | `external:vendor/qcom/opensource/wlan` | NONE |
| `cnss_prealloc.ko` | vendor | `5f6c469e916c` | `gf9ca90b15af5-dirty` | `external:vendor/qcom/opensource/wlan` | NONE |
| `cnss_utils.ko` | vendor | `5f6c469e916c` | `gf9ca90b15af5-dirty` | `external:vendor/qcom/opensource/wlan` | NONE |
| `device_info.ko` | boot | `5f6c469e916c` | `-` | `external:oplus/kernel` | NONE |
| `fx3_reboot_mode.ko` | boot | `5f6c469e916c` | `g1d117f266b0d-dirty` | `external:sm8250_legacy_oot` | NONE |
| `hdmi_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `mbhc_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `native_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `oplus_bsp_fw_update.ko` | vendor | `5f6c469e916c` | `gb67a4111232b-dirty` | `external:oplus/kernel` | NONE |
| `oplus_bsp_tp_comon.ko` | vendor | `5f6c469e916c` | `gbd3e45a309d4-dirty` | `external:oplus/kernel` | NONE |
| `oplus_bsp_tp_syna_comnon.ko` | vendor | `5f6c469e916c` | `gb67a4111232b-dirty` | `external:oplus/kernel` | NONE |
| `oplus_bsp_tp_tcm_oncell.ko` | vendor | `5f6c469e916c` | `gb67a4111232b-dirty` | `external:oplus/kernel` | NONE |
| `oplus_hans.ko` | boot | `5f6c469e916c` | `geea28ac8b4ea-dirty` | `external:oplus/kernel` | NONE |
| `oplus_project.ko` | vendor | `5f6c469e916c` | `g1d117f266b0d-dirty` | `external:oplus/kernel` | NONE |
| `oplusboot.ko` | vendor | `5f6c469e916c` | `gb67a4111232b-dirty` | `external:oplus/kernel` | NONE |
| `pinctrl_wcd_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `platform_dlkm.ko` | boot | `5f6c469e916c` | `-` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `q6_notifier_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `q6_pdr_dlkm.ko` | boot | `5f6c469e916c` | `g8c84f57b0e5e-dirty` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `qca_cld3_wlan.ko` | vendor | `5f6c469e916c` | `gf9ca90b15af5-dirty` | `external:vendor/qcom/opensource/wlan` | NONE |
| `qcom_dma_heap_probe.ko` | boot | `5f6c469e916c` | `g1d117f266b0d-dirty` | `external:sm8250_legacy_oot` | NONE |
| `rx_macro_dlkm.ko` | boot | `5f6c469e916c` | `g3b24c902ed4b` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `snd_event_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `stub_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `swr_ctrl_dlkm.ko` | boot | `5f6c469e916c` | `g3b24c902ed4b` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `swr_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `tfa98xx-v6_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `touchpanel_common_driver.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:oplus/kernel` | NONE |
| `tx_macro_dlkm.ko` | boot | `5f6c469e916c` | `g3b24c902ed4b` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `usf_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `va_macro_dlkm.ko` | boot | `5f6c469e916c` | `g573dd7440ad7-dirty` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `wcd938x_dlkm.ko` | boot | `5f6c469e916c` | `g3b24c902ed4b` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `wcd938x_slave_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `wcd9xxx_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `wcd_core_dlkm.ko` | boot | `5f6c469e916c` | `g5004076e57c8-dirty` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `wlan_firmware_service.ko` | vendor | `5f6c469e916c` | `gf9ca90b15af5-dirty` | `external:vendor/qcom/opensource/wlan` | NONE |
| `wsa881x_dlkm.ko` | boot | `5f6c469e916c` | `g99f850efae2e` | `external:vendor/qcom/opensource/audio-kernel` | NONE |
| `wsa_macro_dlkm.ko` | boot | `5f6c469e916c` | `gd29c3ed0ece1` | `external:vendor/qcom/opensource/audio-kernel` | NONE |

### 4.8 `upstream_lkm` — 独立上游 LKM (KernelSU)（1 个）

| `.ko` 模块 | 分区 | `vermagic` commit | `scmversion` | 真实源码位置 | 本仓影子状态 |
|---|---|---|---|---|---|
| `kernelsu.ko` | boot | `5f6c469e916c` | `gfdd2012b8118` | `upstream:KernelSU` | NONE |
