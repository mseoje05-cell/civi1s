# 02. 上游 ROM 生态与可复用代码库调研

## 1. 目标 ROM 选型：为什么是 PixelOS 14（而非 PixelExperience）

| 评估维度 | PixelExperience (PE) | PixelOS 14 (`fourteen`) | LineageOS 21 (`lineage-21.0`) |
| :--- | :--- | :--- | :--- |
| **维护状态** | **已于 2024 年 4 月停止维护并归档** | 活跃维护，PE 最直接的社区继任者 | 活跃维护，开源生态最稳固 |
| **外观与体验** | 原生 Pixel UI + GApps | 原生 Pixel UI + GApps（几乎 1:1 延续 PE） | 纯净 AOSP 风格，默认不含 GApps |
| **设备树兼容性** | 已停留在旧版 AOSP/Android 14 早期补丁 | 高度兼容 LineageOS 21 设备树体系 | 设备树原始上游标准 |
| **在 `zijin` 项目中的定位** | **淘汰**（不再使用） | **最终目标 ROM** | **Phase 1 可选对照基线**（先排硬件，再切 PixelOS） |

### 为什么锁定 Android 14（`fourteen`）而非直接上 Android 15/16？
当前手头底包 `OS1.0.12.0.ULPCNXM` 为 **Android 14（HyperOS 1.0）**：
- 同代 Android 14 的 VNDK 版本、Keymint/Gatekeeper、Camera Provider、Audio HIDL/AIDL、DRM 与 SurfaceFlinger 接口天然对齐。
- 跨代（如用 Android 14 Vendor 编译 Android 15/16）会额外引入 BPF 限制（Kernel 5.4 需打大量 eBPF/Netd 后向移植补丁）、旧版 HIDL 废弃适配及蓝牙/RIL 兼容问题。
- **最佳实践**：先用 `OS1.0.12.0.ULPCNXM` 把 **PixelOS 14** 做到稳定日用，后续若有需要再基于成熟设备树向更高 Android 版本演进。

---

## 2. 上游可复用仓库清单与定位

以下仓库经检索核实，构成 `zijin` 适配方案 A 的核心代码来源：

| 仓库 | 分支 | 类型 | 在方案 A 中的用途与注意事项 |
| :--- | :--- | :--- | :--- |
| [PixelOS-Fourteen/manifest](https://github.com/PixelOS-Fourteen/manifest) | `fourteen` | ROM 源码清单 | PixelOS 14 主代码库（`repo init -u ... -b fourteen`） |
| [LineageOS/android_device_xiaomi_sm8350-common](https://github.com/LineageOS/android_device_xiaomi_sm8350-common) | `lineage-21` | **官方公共设备树** | **核心底座**。包含高通 SM8350/SM7325 通用配置、`mi_disp` FOD/HBM 支持、UDFPS、音频、充电、SEPolicy 等，直接复用（后续按 PixelOS 命名微调） |
| [LineageOS/android_device_xiaomi_lisa](https://github.com/LineageOS/android_device_xiaomi_lisa) | `lineage-21` | **官方兄弟机型树** | 小米 11 Lite 5G NE（`lisa` / `k9d`，同为 SM7325），用于对照 `BoardConfig.mk`、`vendor.prop`、SM7325 平台标志位与硬件服务开关 |
| [Diva-Room/Miku_device_xiaomi_zijin](https://github.com/Diva-Room/Miku_device_xiaomi_zijin) | 视仓库最新分支 | 社区 `zijin` 设备树 | **重点参考样本**。可用于对照 `zijin` 专属 `overlay`（挖孔位置、圆角、状态栏高度、亮度曲线）、屏幕指纹坐标、`proprietary-files.txt` 与音频 XML。*注：需核对其面向的 Android/底包版本，不可不加检查直接套用* |
| [chilan666/android_device_xiaomi_zijin-twrp](https://github.com/chilan666/android_device_xiaomi_zijin-twrp) | main/对应分支 | 社区 TWRP 树 | 参考 `zijin` 分区布局、触控模块加载与 `/data` 解密相关配置 |
| [LineageOS/android_kernel_xiaomi_sm8350](https://github.com/LineageOS/android_kernel_xiaomi_sm8350) | `lineage-21` | **官方通用内核** | **Phase 2 开源内核基线**（Linux 5.4），合入 `zijin-s-oss` 专属驱动/DTS 后替代 Phase 1 预编译内核 |
| [MiCode/Xiaomi_Kernel_OpenSource](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/tree/zijin-s-oss) | `zijin-s-oss` | 小米官方开源内核 | 提取 `zijin`（`k9e`）专属触控、显示面板参数、Awinic 马达/SmartPA 等驱动源码与差异 |
| [MiCode/kernel_devicetree](https://github.com/MiCode/kernel_devicetree) | `zijin-s-oss` | 小米官方内核 DTS | 提取 `k9e` 设备树（`dts/dtsi`）差异 |
| [XiaomiFirmwareUpdaterReleases/firmware_xiaomi_zijin](https://github.com/XiaomiFirmwareUpdaterReleases/firmware_xiaomi_zijin) | - | 固件存档参考 | 可用于核对不同版本底包的 `firmware` / `modem` 更新记录 |

---

## 3. 同平台 Xiaomi SM7325 兄弟机型硬件差异对照

虽然 `lisa`（小米 11 Lite 5G NE）拥有完整的 LineageOS 官方支持，但它与 `zijin` 在关键外设上存在明显差异，**不能直接把 `lisa` 当作同构机型复制**：

| 对比项 | `zijin`（小米 Civi 1S / `k9e`） | `mona`（小米 Civi 1 / `k9b`） | `lisa`（小米 11 Lite 5G NE / `k9d`） | `taoyao`（小米 12 Lite / `l9`） |
| :--- | :--- | :--- | :--- | :--- |
| **SoC** | SM7325-AE（骁龙 778G+） | SM7325（骁龙 778G） | SM7325（骁龙 778G） | SM7325（骁龙 778G） |
| **屏幕形态** | 双曲面 OLED，120Hz | 双曲面 OLED，120Hz | 直屏 OLED，90Hz | 直屏 OLED，120Hz |
| **面板驱动标识** | `k9e_42_02_0a` / `k9e_35_02_0b` | `k9b_42_02_0a` | `k9d_36_02_0a` / `k9d_42_0d_0b` | `l9_42_02_0a` / `l9_36_02_0b` |
| **指纹方案** | **屏下光学指纹（Goodix + LHBM）** | 屏下光学指纹（超薄光学） | **侧边电容指纹（FPC/Goodix）** | 屏下光学指纹 |
| **振动马达** | **Awinic `aw8622x` / `aw8624`** | Awinic 线性马达 | Z-axis/Awinic 方案 | 线性马达 |
| **音频 Codec / PA** | `wcd937x`/`wcd938x` + `aw882xx` | `wcd937x`/`wcd938x` + `aw882xx` | `wcd937x` + `tfa98xx` / `aw882xx` | `wcd937x` + SmartPA |
| **前置相机** | **32MP + AF 自动对焦** | 32MP + AF | 20MP 定焦 | 32MP + AF |

### 关键适配结论
1. **指纹是 `lisa` 与 `zijin` 的分水岭**：`lisa` 没有 UDFPS（屏下指纹）与 LHBM（局部高亮度模式）联动需求；而 `zijin` 的 `dtbo` 实测明确包含 `mi,mdss-dsi-local-hbm-*` 和 `goodix,fingerprint`。因此 UDFPS 配置应当主要参考 `sm8350-common` 中同为屏下光学指纹的小米旗舰机（或 `Miku_device_xiaomi_zijin` / `mona`），而不是 `lisa`。
2. **硬件最接近 `zijin` 的是 `mona`（Civi 1）**：`zijin` 是 `mona` 的半代升级版（CPU 778G -> 778G+、充电微调，机身与屏幕/外设高度相似），遇到 `zijin` 社区资料缺漏时，`mona` 的设备树与 `zijin-s-oss` 内核源码最具参考价值。

---

## 4. 自建源码树架构规划

在 `PixelOS-Fourteen` 源码根目录中，建议保持清晰的四层结构（与 LineageOS/PixelOS 规范一致）：

```text
├── device/xiaomi/
│   ├── zijin/                  # [自建] 设备专属配置（BoardConfig、overlay、audio XML、UDFPS、fstab）
│   └── sm8350-common/          # [复用/微调] 基于 LineageOS/android_device_xiaomi_sm8350-common (lineage-21)
├── vendor/xiaomi/
│   ├── zijin/                  # [提取] 从 OS1.0.12.0.ULPCNXM 提取的 zijin 专属 blobs
│   └── sm8350-common/          # [提取/复用] SM8350/SM7325 公共闭源固件与库
├── kernel/xiaomi/
│   └── sm8350/                 # [Phase 1 跳过，Phase 2 接入] 基于 lineage-21 合入 zijin-s-oss
└── hardware/xiaomi/            # [复用] LineageOS/android_hardware_xiaomi (lineage-21)，提供小米 touch/disp/vibrator HIDL/AIDL
```

### 命名转换要点（LineageOS -> PixelOS）
- 设备树主入口 makefile：由 `lineage_zijin.mk` 改为 **`pixelos_zijin.mk`**（并在 `AndroidProducts.mk` 中注册 `pixelos_zijin-userdebug` / `pixelos_zijin-user`）。
- 产品继承入口：将 `$(call inherit-product, vendor/lineage/config/common_full_phone.mk)` 替换为 PixelOS 对应路径（通常为 `vendor/aosp/config/common_full_phone.mk`，同步源码后以 `vendor/` 目录实际路径为准）。
- `TARGET_BOOT_ANIMATION_RES := 1080`、PixelOS 专属开关（如 `TARGET_SUPPORTS_QUICK_TAP`、UDFPS 图标/光晕资源等）在完成 Phase 1 点亮后按 PixelOS 仓库规范补齐。
