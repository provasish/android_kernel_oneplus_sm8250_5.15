# SM8250 (Kona) Qualcomm SoC DLKM Tree (`qcom/`)

Out-of-tree Qualcomm SoC loadable kernel modules built against the shared Linux
`5.15.197` GKI core (`out/core`) without modifying core GKI headers or breaking
`vmlinux.symvers` KMI/CRC compatibility.

## Upstream Provenance & License

- **License**: GPL-2.0-only (`SPDX-License-Identifier: GPL-2.0-only` across all imported sources).
- **Upstream Qualcomm Baseline**: `AU_LINUX_KERNEL.PLATFORM.2.0.R1.00.00.00.004.146`
  (`msm-kernel` commit `8b939bbf6d3011c609584555ff690bd1f53af696`).
- **Private Headers (`qcom/include/`)**: Minimal closure of 12 Qualcomm headers
  (verified 0 references from `out/core` `.*.o.cmd`), prepended via `LINUXINCLUDE`
  only for `qcom/*` builds so core GKI ABI remains untouched.

## Migrated Modules (Batch 1)

| Subdir | Built `.ko` | Notes / SM8250 Adaptations |
|---|---|---|
| `qcom/clk/` | `clk-qcom.ko`, `clk-rpmh.ko`, `gcc-sm8250.ko`, `gpucc-sm8250.ko` | `clk-qcom`, `clk-rpmh`, `gcc-sm8250` match `msm-kernel@8b939bbf6d30`; `gpucc-sm8250.c` preserves SM8250 4.19 DT `qcom,gpucc-kona` clock table & `gpu_cc_ahb_clk`. |
| `qcom/pci/` | `pci_msm_drv.ko` | `pci-msm.c` + `pci-msm-msi.c` preserve SM8250 4.19 DT `legacy_contract`, clock 8..10 `pcie_` prefix compatibility, and Root Port MSI pool guard (`impl-msifix6`). |

## External Donor Symvers (`external_donor.symvers`)

Temporarily supplies 5 exported symbol CRCs from not-yet-migrated Layer 0/1
donor modules (`gdsc-regulator.ko`, `cmd-db.ko`, `qcom_rpmh.ko`). Entries are
removed as those modules migrate into `qcom/`.

## Build Commands

```sh
# Isolated verified build (after git add/commit of qcom/):
OPLUS_TARGET=kebab KDIR=$PWD/out/core ./build.sh qcom-modules

# Direct build against verified core out/core:
PATH=/path/to/clang-r450784e/bin:$PATH \
  make -C qcom KDIR=$PWD/out/core CORE_SRC=$PWD OUT_MODS=/tmp/qcom-out -j$(nproc) all
```
