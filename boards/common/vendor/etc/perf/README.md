# Multi-Kernel Perf HAL (`vendor.qti.hardware.perf@2.2-service`) Configs

## 1. Binary Verification (`libqti-perfd.so` & `libperfconfig.so`)

Verified read-only on OPPO Find X3 (`PEDM00`, `5.15.197`, SELinux Enforcing):

| Component | Symbol & Offset | Observed Behavior |
| :--- | :--- | :--- |
| `/vendor/lib64/libperfconfig.so` | `TargetConfig::readKernelVersion()` (`0x3530`) | Reads up to 15 bytes from `/proc/sys/kernel/osrelease`, parses with `sscanf(buf, "%d.%d.", &major, &minor)`, and stores `"%d.%d"` (e.g., `"4.19"`, `"5.15"`, `"6.18"`, or `"-1"` on failure) at `TargetConfig::cur_target + 144`. |
| `/vendor/lib64/libqti-perfd.so` | `PerfDataStore::CommonResourcesCB()` (`0x395cc`) | Reads `<Major OpcodeValue="..."/>`, `<Minor OpcodeValue="..." Node="..." Supported="..."/>` only. Does **not** parse `Kernel` or `Target`. |
| `/vendor/lib64/libqti-perfd.so` | `PerfDataStore::TargetResourcesCB()` (`0x3a7c0`) | Reads `<Config>` attributes: `MajorValue`, `MinorValue`, `Node`, **`Kernel`**, `Target`, `Supported`. |
| `/vendor/lib64/libqti-perfd.so` | `PerfDataStore::TargetResourcesCB()` (`0x3aa58..0x3aa80`) | Prefix-matches `Kernel` via `strncmp(cur_target.mKernelVersion, xml_kernel, strlen(xml_kernel)) == 0`. Mismatched `<Config>` entries are skipped without error. |
| `/vendor/lib64/libqti-perfd.so` | `PerfDataStore::TargetResourcesCB()` (`0x3abac..0x3abdc`) | Copies `Node` with `strlcpy(entry->node, node, 150)` (max 149 bytes + NUL) and sets `entry->supported = (Supported != "no")`, defaulting to `true` when `Supported` is omitted. |
| `/vendor/lib64/libqti-perfd.so` | `PerfDataStore::BoostConfigsCB()` (`0x3aefc`, `0x3b298`) | Also reads and filters on the `Kernel` attribute in `perfboostsconfig.xml`. |

Additional runtime observation from `/data/vendor/perfd/default_values` on Find X3 (`5.15`):
- With stock 4.19 `targetresourceconfigs.xml`, only `cpuset` (`0x3/0xF..0x12`), the 4 WALT entries already present in `commonresourceconfigs.xml` (`0x3/0x2E..0x31`), `kgsl-3d0` (`0xA/0x0..0x4,0xA`), and `core_ctl` (`0x4/*`) opened successfully.
- `/sys/module/msm_performance/parameters/` does not exist on 5.15 (only `drivers/platform:scmi-plh` exists under `/sys/module/msm_performance/`).
- `/sys/devices/system/cpu/cpu{0,4,7}/cpufreq/schedutil/` exposes only `rate_limit_us` on 5.15.
- `/sys/devices/system/cpu/bus_dcvs/{LLCC,DDR,L3,DDRQOS}/` expose `available_frequencies`, `boost_freq` (`rw`), `cur_freq` (`ro`), `hw_min_freq` (`ro`), and `hw_max_freq` (`ro`) directly (no `190b6400.qcom,bwmon-llcc/` or `19091000.qcom,bwmon-ddr/` subdirectories).
- `/proc/%d/sched_boost` and `/proc/%d/sched_low_latency` are absent on 5.15.

## 2. Deployment Mechanism & SELinux Analysis

Two mechanisms were verified against `/vendor/etc/selinux/vendor_sepolicy.cil` and `/system/etc/selinux/plat_sepolicy.cil`:

1. **Recommended — Native `Kernel="..."` attribute (Zero SELinux / Zero Init / Zero Mounts)**
   - Merge the `Kernel="4.19"`, `Kernel="5.15"`, and `Kernel="6.18"` `<Config>` blocks into a single `/vendor/etc/perf/targetresourceconfigs.xml` (keeping `commonresourceconfigs.xml` untouched).
   - `libqti-perfd.so` natively ignores `<Config>` entries whose `Kernel` prefix does not match `TargetConfig::readKernelVersion()`.
   - Works identically across all three kernels under Enforcing with **no** `init` script changes, **no** bind-mounts, and **no** SELinux policy changes.

2. **Alternative — `init` `mount --bind` in `on post-fs`**
   - `vendor_sepolicy.cil` allows `(allow init_30_0 vendor_configs_file_30_0 (dir (mounton)))`.
   - `init_30_0` does **not** have `file (mounton)`, `file (create/write)`, or `relabelto` on `vendor_configs_file_30_0`, so a `tmpfs` overlay copied at runtime would fail under Enforcing.
   - A directory bind-mount of a pre-staged directory on read-only EROFS `/vendor` (e.g., `mount --bind /vendor/etc/perf/5.15 /vendor/etc/perf`) would require shipping all sibling XMLs (`commonresourceconfigs.xml`, `targetconfig.xml`, `perfboostsconfig.xml`, `perfconfigstore.xml`, `commonsysnodesconfigs.xml`) inside each kernel subdirectory.
   - Because each standalone XML in `5.15/targetresourceconfigs.xml` and `6.18/targetresourceconfigs.xml` already carries `Kernel="5.15"` / `Kernel="6.18"`, the same files work both if merged (Option 1) or if deployed via directory bind-mount (Option 2).

## 3. Opcode Mapping Across `4.19` / `5.15` / `6.18`

| Major | Minor | 4.19 (stock kona) | 5.15 (verified Find X3 `PEDM00`) | 6.18 (mainline EEVDF) |
| :--- | :--- | :--- | :--- | :--- |
| `0x1` | `0x0` | `/dev/cpu_dma_latency` | `/dev/cpu_dma_latency` | `/dev/cpu_dma_latency` |
| `0x1` | `0x1` | `Supported="no"` | `Supported="no"` | `Supported="no"` |
| `0x1` | `0x2` | `/proc/sys/kernel/sched_busy_hyst_ns` | `/proc/sys/walt/sched_busy_hyst_ns` | `Supported="no"` |
| `0x1` | `0x3..0x5` | `lpm_levels/parameters/*` | `Supported="no"` | `Supported="no"` |
| `0x2` | `0x0..0x1` | `msm_performance/parameters/cpu_{min,max}_freq` | `Supported="no"` (parameters dir absent) | `Supported="no"` (multi-cluster format incompatible with single-int `scaling_{min,max}_freq`) |
| `0x3` | `0x0` | `/proc/sys/kernel/sched_boost` | `/proc/sys/walt/sched_boost` | `Supported="no"` |
| `0x3` | `0x6..0x8` | `/proc/sys/kernel/sched_{init_task_load,upmigrate,downmigrate}` | `/proc/sys/walt/sched_{init_task_load,upmigrate,downmigrate}` | `Supported="no"` |
| `0x3` | `0xF..0x12` | `/dev/cpuset/{top-app,foreground,system-background,background}/cpus` | same (verified live) | same |
| `0x3` | `0x15..0x16` | `/proc/sys/kernel/sched_group_{up,down}migrate` | `/proc/sys/walt/sched_group_{up,down}migrate` | `Supported="no"` |
| `0x3` | `0x18` | `/dev/stune/top-app/schedtune.prefer_idle` | `/dev/cpuctl/top-app/cpu.uclamp.latency_sensitive` | `/dev/cpuctl/top-app/cpu.uclamp.latency_sensitive` |
| `0x3` | `0x1C` | `/dev/stune/top-app/schedtune.boost` | `/dev/cpuctl/top-app/cpu.schedtune.boost` | `/dev/cpuctl/top-app/cpu.uclamp.min` |
| `0x3` | `0x1D..0x1F` | `/proc/sys/kernel/sched_*` | `/proc/sys/walt/sched_*` | `Supported="no"` |
| `0x3` | `0x20,0x2C,0x2D` | `/proc/%d/sched_boost` | `Supported="no"` (absent on 5.15) | `Supported="no"` |
| `0x3` | `0x21,0x23,0x24,0x26..0x29` | `/proc/sys/kernel/sched_*` | `/proc/sys/walt/sched_*` | `Supported="no"` |
| `0x3` | `0x2B` | `Supported="no"` (`PORT_SCHEDTUNE_COMPAT`) | `/dev/cpuctl/top-app/cpu.uclamp.min` | `/dev/cpuctl/top-app/cpu.uclamp.min` |
| `0x3` | `0x2E..0x31` | `/proc/sys/walt/*` | `/proc/sys/walt/*` (verified live) | `Supported="no"` |
| `0x3` | `0x32,0x33,0x36` | `/proc/sys/kernel/walt_*` / `sched_force_lb_enable` | `/proc/sys/walt/*` | `Supported="no"` |
| `0x3` | `0x34` | `/proc/%d/sched_low_latency` | `Supported="no"` (absent on 5.15) | `Supported="no"` |
| `0x3` | `0x37` | `/dev/stune/foreground/schedtune.prefer_idle` | `/dev/cpuctl/foreground/cpu.uclamp.latency_sensitive` | `/dev/cpuctl/foreground/cpu.uclamp.latency_sensitive` |
| `0x3` | `0x3A,0x3B` | `Supported="no"` (`PORT_SCHEDTUNE_COMPAT`) | `/dev/cpuctl/{top-app,foreground}/cpu.uclamp.latency_sensitive` | `/dev/cpuctl/{top-app,foreground}/cpu.uclamp.latency_sensitive` |
| `0x4` | `0x0..0x1` | `core_ctl` (special node) | `core_ctl` (present on cpu0/4/7) | `Supported="no"` |
| `0x5` | `0xF..0x11,0x13` | `schedutil/{hispeed_freq,hispeed_load,pl,rtg_boost_freq}` | `Supported="no"` | `Supported="no"` |
| `0x5` | `0x12` | `schedutil/down_rate_limit_us` | `cpu0/cpufreq/schedutil/rate_limit_us` | `cpu0/cpufreq/schedutil/rate_limit_us` |
| `0x6` | `0x0..0x10` | `soc:qcom,cpu-cpu-llcc-bw/*` | `Supported="no"` | `Supported="no"` |
| `0x6` | `0x11` | `bus_dcvs/LLCC/190b6400.qcom,bwmon-llcc/min_freq` | `bus_dcvs/LLCC/boost_freq` | `Supported="no"` |
| `0x6` | `0x12` | `bus_dcvs/LLCC/190b6400.qcom,bwmon-llcc/max_freq` | `Supported="no"` (`hw_max_freq` is ro) | `Supported="no"` |
| `0x8` | `0x0..0x1` | KSM | `Supported="no"` | `Supported="no"` |
| `0xA` | `0x0..0x4,0xA` | `/sys/class/kgsl/kgsl-3d0/*` | `/sys/class/kgsl/kgsl-3d0/*` (verified live) | `Supported="no"` (DRM/msm) |
| `0xA` | `0x5..0x6` | `soc:qcom,gpubw/{min,max}_freq` | `Supported="no"` | `Supported="no"` |
| `0xB` | `0x2` | `/sys/devices/system/cpu/cpu_boost/input_boost_freq` | `/proc/sys/walt/input_boost/input_boost_freq` | `Supported="no"` |
| `0xB` | `0x3,0x6` | `vm/swap_ratio`, `process_reclaim` | `Supported="no"` | `Supported="no"` |
| `0xC` | `0x0..0xE,0x11` | `soc:qcom,cpu-llcc-ddr-bw/*` | `Supported="no"` | `Supported="no"` |
| `0xC` | `0xF` | `bus_dcvs/DDR/19091000.qcom,bwmon-ddr/min_freq` | `bus_dcvs/DDR/boost_freq` | `Supported="no"` |
| `0xC` | `0x10` | `bus_dcvs/DDR/19091000.qcom,bwmon-ddr/max_freq` | `Supported="no"` (`hw_max_freq` is ro) | `Supported="no"` |
| `0xD` | `0x0..0x15` | `18590000.qcom,devfreq-l3` / `memlat` | `Supported="no"` | `Supported="no"` |
| `0xD` | `0x16..0x18` | `bus_dcvs/{L3,LLCC,DDR}/soc:qcom,memlat:*/min_freq` | `bus_dcvs/{L3,LLCC,DDR}/boost_freq` | `Supported="no"` |
| `0xE` | `0x0..0x5` | `soc:qcom,npu-*` | `Supported="no"` | `Supported="no"` |

(*) **Format caveat for `0x2/0x0..0x1`**: Stock `OptsHandler` formats `cpu_min_freq` / `cpu_max_freq` as multi-cluster `"<cpu>:<freq> ..."` strings for `msm_performance`. Both 5.15 and 6.18 mark them `Supported="no"` to prevent `EINVAL` spam against single-integer `scaling_{min,max}_freq` sysfs files.
