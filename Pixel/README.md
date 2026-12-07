# 小米 Civi 1S（`zijin` / `k9e`）PixelOS 14 方案 A 调研与构建文档

> 这些文档记录早期调研和首次出包方案。当前代码分支、构建步骤和实机结果见 [项目 README](../README.md)。

## 1. 项目背景与核心结论

- **目标机型**：小米 Civi 1S
  - **公开代号**：`zijin`（注意：切勿与小米 MIX Fold 2 的 `zizhan` 混淆）
  - **内部工程代号**：`k9e`
  - **硬件平台**：高通骁龙 778G+（SM7325-AE，高通 `yupik` / `lahaina` 家族）
- **ROM 选型结论（PixelExperience → PixelOS 14）**：
  - 原 **PixelExperience** 项目已于 **2024 年 4 月** 正式停更归档，不再适合作为新适配的源码基线。
  - 方案 A 选用其最直接的精神续作 **PixelOS**（Android 14，`PixelOS-Fourteen/manifest`，`fourteen` 分支），在 UI、功能与原生 Pixel 体验上几乎 1:1 对齐，同时兼容 LineageOS 设备树体系。
  - 若在初期调试阶段希望排除 PixelOS 自身 GApps/特性变量，也可先用 **LineageOS 21**（`lineage-21.0`，同属 Android 14）验证纯硬件点亮，再无缝切换回 PixelOS 14 编译。
- **底包对齐原则**：
  - 当前工作区已备齐官方 **HyperOS 1.0.12.0（`OS1.0.12.0.ULPCNXM`，Android 14）** 线刷包。
  - 优先锁定 **Android 14** 作为首个稳定版目标，与当前官方底层（Vendor / HAL / VNDK）同代，能够最大限度减少跨大版本带来的 HIDL/AIDL 接口断层与未知兼容性问题。
- **两阶段加速策略**：
  1. **第一阶段（快速点亮开机）**：基于官方维护成熟的 `LineageOS/android_device_xiaomi_sm8350-common`（`lineage-21`）作为公共底座，直接从当前 `OS1.0.12.0.ULPCNXM` 底包提取 **Vendor Blobs + Prebuilt Kernel + DTB/DTBO + `vendor_boot` DLKM 内核模块**，先构建 Permissive 模式的 PixelOS 14 / LineageOS 21 跑通开机。
  2. **第二阶段（开源内核与日用完善）**：在 `LineageOS/android_kernel_xiaomi_sm8350` 基础上合入小米官方 `MiCode/Xiaomi_Kernel_OpenSource`（`zijin-s-oss`）设备差异，逐项攻克屏下光学指纹（UDFPS + LHBM）、音频路由、双摄/32MP 前置 AF 相机与 SELinux Enforcing。

---

## 2. 文档导航索引

| 文档 | 内容摘要 |
| :--- | :--- |
| [01-device-firmware-analysis.md](./01-device-firmware-analysis.md) | 本地 `OS1.0.12.0.ULPCNXM` 线刷包实测拆解：UFS 分区表、`super.img` LP 布局、`boot`/`vendor_boot`/GKI 内核与模块清单、`fstab.default` 加密策略及 DTBO 硬件 BOM |
| [02-upstream-ecosystem-research.md](./02-upstream-ecosystem-research.md) | 上游 ROM 与开源树调研：PixelOS 14 / LineageOS 21 清单、`sm8350-common` 与 `lisa` 对照、社区 `Miku_device_xiaomi_zijin` / TWRP 树参考、SM7325 兄弟机差异对比与仓库拆分规划 |
| [03-bringup-architecture-plan.md](./03-bringup-architecture-plan.md) | 方案 A 分阶段实施路线图：Linux 编译环境要求、底包提取命令、`BoardConfig.mk` 与 `local_manifests` 基准配置、开机排错、子系统修复顺序、SELinux/签名发布及救砖预案 |
| [06-pixelos17-adaptation-plan.md](./06-pixelos17-adaptation-plan.md) | PixelOS 17（Android 17）适配规划：上游 `seventeen` 分支核查、保留 PixelOS 16 的存储方案、关键补丁清单、跨代排雷项与实机验收标准 |

---

## 3. 总体里程碑概览

| 阶段 | 阶段目标 | 核心产出 | 验收标准 |
| :--- | :--- | :--- | :--- |
| **Phase 0**<br>底包解包与基线准备 | 搭建 Linux 编译环境，完整解包 `OS1.0.12.0.ULPCNXM` | 完整的 `vendor`/`odm`/`system_ext` 树、Prebuilt Kernel/DTB/DTBO、`vendor_boot` 模块、Vendor Blobs 清单 | 提取文件完整无报错，`vermagic` 与固件一致 |
| **Phase 1**<br>最小可行开机点亮 | 完成初版 `device_xiaomi_zijin` + `vendor_xiaomi_zijin` 并编出首个可启动包 | 可刷入的 `boot.img`、`vendor_boot.img`、`dtbo.img` 与 Recovery sideload 卡刷包 | Recovery 正常进入与挂载 `/data`；系统成功亮屏进入开机向导（Permissive） |
| **Phase 2**<br>开源内核与硬件修复 | 切入开源编译内核，修完日用核心功能 | 适配 `zijin`（`k9e`）的内核分支与完整 HAL/Overlay 修复提交 | 120Hz 显示、Goodix 屏下指纹、Wi-Fi/5G/蓝牙/NFC、双扬声器/马达、相机、快充全部可用 |
| **Phase 3**<br>SELinux 收敛与稳定发布 | 收敛安全策略并完成规范构建 | Enforcing 策略补丁、签名发布包、OTA 验证与完整测试报告 | SELinux Enforcing 下无关键功能 denial，Play Integrity 基础通过，可长期日常使用 |
