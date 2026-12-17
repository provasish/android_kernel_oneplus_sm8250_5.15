# Kebab GPUCC 同步隔离验证

对照组与实验组使用同一提交、内核、模块、原厂 DTB/DTBO 和 PCIe 配置。两次迁移使用不同输出目录。仅实验组在 `OPLUS_TARGET=kebab ./build.sh dt-migrate` 命令后追加 `--disable-gpu-coresight --kernel-config <生成该内核的.config路径>`。核对报告中的配置 SHA-256 和合并检查。回退时用对照组产物。

## 离线检查

- 基础和叠加后的设备树都只应新增两个 disabled 状态，路径为 `/soc/tpdm@6900000` 和 `/soc/funnel@6902000`。保留 TPDA 端点、KGSL 的 qdss_gfx、GPUCC 时钟和 RC0 属性。
- 在配套 boot 中核对 GPUCC 驱动的 sync_state 回调和 qcom_cc_sync_state 调用。仅有未定义符号无法证明回调已挂接。

## 实机对照清单

1. 记录序列号、slot、boot ID、构建、充电与屏幕状态。确认两个 AMBA 设备消失，GPUCC 的 KGSL、GMU、SMMU 和 IOMMU 四条链接均 active，state_synced 为 1。比对 GCC 的 available 名单，旧基线 14 条预期减至 12 条，重点核对消失的两个名字。
2. 同一启动内分别记录空闲、持续 GPU 负载、息屏静置后的 clk_summary、GPUCC 的 vdd_cx 和 vdd_mx 请求、GPU 电源域及内核日志。观察 GMU、PLL1 是否被负载实际使用。只有捕获到档位变化才能判定动态升降通过。负载未使用 PLL1 时，单独标记该项未覆盖。
3. 检查空闲时 GPUCC 的 CX 416 和 MX 384 代理请求是否释放。其他控制器可能仍维持高档总票。gpu_cc_ahb_clk 为关键时钟，允许持续开启。CXSD/AOSD 独立记录。
4. 核对渲染、息屏和唤醒。若有新增 clock stuck、GMU、KGSL、GPU fault 或 IOMMU 错误，保留本次启动日志并停止扩大改动。
