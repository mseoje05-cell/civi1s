# 06. 小米 Civi 1S（`zijin`）PixelOS 17（Android 17）全量适配方案与全分支复盘

本文档整合了对 `mseoje05-cell/civi1s` **全部 12 个分支**（PixelOS 14 QPR3 与 PixelOS 16 QPR2）的逐文件树级审计结果，完整吸收了 2026-12-05 至 2026-12-12 期间遇到的全部构建与真机排错补丁（包括此前埋在浅克隆根提交中的隐蔽内核面板修改，以及 12 月 12 日新增的电源/性能/SELinux/UI 修复），并与截至 **2026 年 12 月 13 日** 的 PixelOS 17 (`seventeen`) 上游源码逐项对齐验证。

> 核心原则：**完全保留现有 PixelOS 16 源码、构建产物与本地 `Pixel/out_16/` 目录，不做删除或原地覆盖**；所有 PixelOS 17 补丁均已产出至 [`patches/17/`](../patches/17/) 并针对上游 `seventeen` 最新文件完成 `git apply --check` 零冲突校验。

---

## 1. `mseoje05-cell/civi1s` 全 12 个分支深度审计

### 1.1 分支全景矩阵

| 分支 | 归属代际 | 最新提交（日期） | 角色与架构演进 | 对上游真实改动文件数 |
| :--- | :---: | :--- | :--- | :--- |
| `main` | 跨代总控 | `2c60e5b` (2026-12-12) | 调研文档 `Pixel/01~06`、PixelOS 14 `local_manifests/zijin.xml`、4 个 QPR3 补丁 + 1 个 PixelOS 16 SystemUI 补丁 | — |
| `fastboot-20261206` | PixelOS 14 | `b4326f7` (2026-12-06) | 已验证的 PixelOS 14 完整线刷分卷包（Git LFS）+ `Pixel/FLASH-FASTBOOT.md`（含国内 Captive Portal 命令与 `fastbootd` 排错） | — |
| `device-zijin` | PixelOS 14 | `530d8e4` (2026-12-06) | `aosp_zijin` + 静态 `overlay/` + 77 个手动 vendor 共享库 + `WCN6750` / `goodix_fod` 符号链接 + 原生 Enforcing | 自建树 |
| `device-sm8350-common` | PixelOS 14 | `35be75c` (2026-12-06) | 基于 LineageOS 21，含 `cnss2` 门控、预编译内核专用的 `mi_disp` (`disp_param "9 1"/"9 0"`) UDFPS、Enforcing SELinux | 3 个自定义提交 |
| `kernel-zijin` | PixelOS 14 | `dec45d9` (2026-12-06) | **预编译内核**（`OS1.0.12.0.ULPCNXM` `5.4.274-qgki`）+ DTB/DTBO + 严格收敛的 6 个 QGKI `vendor_ramdisk` 模块（不含 `5.4-gki` 混装模块） | 预编译仓（16/17 已淘汰） |
| `vendor-zijin` | PixelOS 14 | `14af1f8` (2026-12-05) | `OS1.0.12.0` 提取；修复旧版 `extract-files.sh` 的空 arch target、去重 `fx.tunnel`/`libmegface`、修复 `zijin_motiontuning.xml` 语法错误 | 自建提取仓 |
| `vendor-sm8350-common` | PixelOS 14 | `6e37810` (2026-12-06) | 替换 8 个 HyperOS 显示/SDM 库为 LineageOS 21 SHA1 锁定 CAF 版本（根治 `drmModeAtomicCommit -22` GPU 回退与日志刷屏） | 3 个提交 |
| `device-zijin-16` | **PixelOS 16** | `7d4bc17` (2026-12-12) | 升级为 `custom_zijin` + Python `extract-files.py` + 6 个现代化 RRO + 开源内核模块列表 + AIDL 指纹属性 + `ro.hardware.audio.primary=zijin` + 专属 SEPolicy | **PixelOS 17 直接基线** |
| `device-sm8350-common-16` | **PixelOS 16** | `bd9374e` (2026-12-12) | 基于上游 `sixteen-qpr2` 浅克隆；树级全量 SHA 对比确认共改 **11 个文件**（`cnss2` 门控、`UdfpsHandler` touch ioctl、`uclamp`/SmartPA 静默、`citsensor`/`mi_thermald` SEPolicy、剔除坏 Hotword） | **11 个文件**（已全部吸收进 `01` 补丁） |
| `kernel-zijin-16` | **PixelOS 16** | `deaf983` (2026-12-12) | **开源 5.4 内核**（基于上游 `sixteen-qpr2` 浅克隆）；全量 75,646 文件树级 SHA 对比确认共改 **5 个文件**（含此前未记录在任何 commit message 中的 `dsi-panel-k9e-42-02-0a-dsc-cmd.dtsi`！） | **5 个文件**（已全部吸收进 `02` 补丁） |
| `vendor-zijin-16` | **PixelOS 16** | `1adf30b` (2026-12-06) | 由 `extract-files.py` 从 `OS1.0.12.0.ULPCNXM` 重新提取，含 `audio.primary.zijin.so` + `/odm/lib/{liba2dpoffload,libssrec}.so` + `libaudioroute-v34` + `camera.qcom.so` Megvii/processgroup 修补 | **PixelOS 17 可直接复用** |
| `vendor-sm8350-common-16` | **PixelOS 16** | `f6dac75` (2026-12-12) | 基于 GitLab `NoPrincessHere` `sixteen-qpr2`；全量 683 文件树级 SHA 对比确认共改 **5 个文件**（真实 `libssccalapi.so` + 剔除 Hotword + 禁用 `yupik` 不支持的 perf 资源） | **5 个文件**（已全部吸收进 `03` 补丁） |

### 1.2 架构代际跃迁要点（14 → 16 → 17）

1. **14 → 16 的根本性切换**：
   - 内核从 HyperOS 预编译 `5.4.274-qgki`（`kernel-zijin`）切换为 **开源 `kernel/xiaomi/sm8350` 编译**（`kernel-zijin-16`），因此 14 时代仅用于适配预编译内核的补丁（`INLINE_KERNEL_BUILDING=true`、6 模块 `vendor_ramdisk`、`mi_disp` `disp_param "9 1"/"9 0"` 分支、77 个手动 VNDK 库、4 个 QPR3 临时补丁、`vendor-sm8350-common` 的 8 个 CAF 显示库回填）在 16/17 中已由开源内核与上游公共库自然替代。
   - 屏下指纹由 HIDL 2.3 升级为 `hardware/xiaomi` **AIDL Fingerprint HAL**（`persist.vendor.fingerprint.type=udfps_optical`、`persist.vendor.fingerprint.sensor_location=540|2147|103`），依赖开源内核暴露的 `/sys/devices/platform/soc/soc:qcom,dsi-display-primary/{fod_hbm,fod_ui}` + `/dev/xiaomi-touch` ioctl。
   - 音频由 14 的通用 HAL 切换为独立命名的 `audio.primary.zijin.so`（`ro.hardware.audio.primary=zijin`），并将冲突的 `liba2dpoffload.so`、`libssrec.so` 重定向到 `/odm/lib/`、将 `libaudioroute.so` 替换为 `libaudioroute-v34.so`。
2. **此前 12 月 7 日版文档遗漏的关键隐患（本次树级审计新发现）**：
   - **隐藏内核面板修复**（`kernel-zijin-16` 根提交 `9b97358`）：`arch/arm64/boot/dts/vendor/qcom/display/dsi-panel-k9e-42-02-0a-dsc-cmd.dtsi` 修改了 LHBM 1000nit 51-index、禁用了导致闪黑/复位的 `qcom,esd-check-enabled` / `qcom,esd-aod-check-enabled`，并移除了 4 处 `mi,mdss-dsi-local-hbm-off-to-*-command` 中的 `51 00 00` 归零亮度指令！
   - **隐藏触控 FOD 驱动修复**（`kernel-zijin-16` 根提交 `9b97358`）：`synaptics_tcm_core.c` 不仅修了 Clang 无参原型，还取消了 `xiaomitouch_register_modedata(0, p_xiaomi_touch_interfaces)` 的注释、在 probe 与 `HELP_TOUCH_REINIT`（去掉 `#ifdef CONFIG_FACTORY_BUILD`）中开启了 `Touch_Fod_Enable` 和 `Touch_FodIcon_Enable`！
   - **12 月 12 日重大实机修复集**：充电 ADSP `XM_PROP` 枚举偏移 + USB 类型越界 + `fb_notifier` 快充息屏死锁（`deaf983`）、`yupik` perf 报错资源禁用 + Hotword 剔除（`f6dac75` / `bd9374e`）、`uclamp` 调优 + `aw882xx` SmartPA 日志刷屏静默 + `citsensorservice`/`mi_thermald`/`hal_perf`/`secure_element` SELinux 收敛（`bd9374e` / `7d4bc17`）、SystemUI 蜂窝感叹号隐藏（`2c60e5b`）。
   - **PixelOS 17 新增跨代破坏性变更（本次实测核出）**：
     1. **`pih_disable_prop` 在 PixelOS 17 已被移除**：`device/custom/sepolicy@seventeen` 已全面转向 `pif_prop`（且其自身 `private/system_server.te` 已授权 `set_prop(system_server, pif_prop)`）。若照搬 16 的 `get_prop(system_server, pih_disable_prop)` 将直接导致 **SEPolicy 编译失败**！
     2. **`configs/camera_cnf.txt` 被上游 `sm8350-common`（`f691494`）移除**：上游假设机型使用 `MIUICamera` 仓提供该 SenseTime 授权文件，但 `zijin` 未引入 `MIUICamera` 且 `camera.qcom.so` 已二进制替换 `st_license.lic` → `camera_cnf.txt`。必须在 `device/xiaomi/zijin` 补回 `configs/camera_cnf.txt`！
     3. **SystemUI `MobileIconInteractor*.kt` 在 Android 17 拆分属性**：原 `showExclamationMark` 已拆分为 `showExclamationMarkForCellular` 与 `showExclamationMarkForSatellite`，PixelOS 16 补丁无法直接应用，已重新适配为 PixelOS 17 专用补丁。

---

## 2. 历史问题与补丁吸收总账（14 & 16 → 17）

| # | 遇到的真实问题 / 故障现象 | 来源分支与提交 | 根因 | PixelOS 17 处置状态 |
| :-: | :--- | :--- | :--- | :--- |
| 1 | 开机卡顿 20 秒（`cnss2` 超时） | `device-sm8350-common` `35be75c`<br>`device-sm8350-common-16` `b0c1c7c` | SM7325 (`yupik`) 用 WCN6750 (`icnss2`) 而非 SM8350 (`lahaina`) 的 PCIe `cnss2`，无条件 `modprobe cnss2` 阻塞启动 | **必带** → `patches/17/01` (`init.target.rc`) |
| 2 | Synaptics S3908P 触控无法探测、Clang 编译报错、重启后 FOD 失效、`/dev/xiaomi-touch` 未注册 | `kernel-zijin-16` `9b97358` | DTS 写死 `xiaomi,ts-spi` 而非 `synaptics,tcm-spi`；`syna_tcm_get_charging_status()` 缺 `void`；`xiaomitouch_register_modedata` 被注释；`HELP_TOUCH_REINIT` 被 `CONFIG_FACTORY_BUILD` 隔离 | **必带** → `patches/17/02` (`zijin-sm7325.dtsi` + `synaptics_tcm_core.c`) |
| 3 | `k9e-42-02-0a` 面板 LHBM 关闭瞬间黑屏/亮度归零闪屏、ESD 误检测导致黑屏复位 | `kernel-zijin-16` `9b97358`（隐藏在根提交中） | 面板 DTSI 缺 `mi,local-hbm-on-1000nit-51-index = <6>`、`local-hbm-off-to-*` 含 `51 00 00` 清零亮度指令、开启 `qcom,esd-check-enabled` 误触发 | **必带** → `patches/17/02` (`dsi-panel-k9e-42-02-0a-dsc-cmd.dtsi`) |
| 4 | 快充时熄屏/息屏死锁黑屏、充电属性错位、`power_supply_read_temp` 数组越界崩溃 | `kernel-zijin-16` `deaf983` | `zijin_QGKI.config` 开启 `CONFIG_BQ_FUEL_GAUGE`，`XM_PROP_VDM_CMD_SINK_SOC` 导致后续枚举 ID 与 `OS1.0.12.0` ADSP 整体错位 1 位；`fb_notifier_callback` 同步写 ADSP 导致显示回调链死锁；`power_supply_usb_type_text[]` 无界下标访问 | **必带** → `patches/17/02` (`qti_battery_charger.{c,h}`) |
| 5 | 屏下光学指纹（UDFPS）在触控层未激活 FOD / FOD 图标区域 | `device-sm8350-common-16` `385333a` | AIDL `UdfpsHandler::init()` 未向 `/dev/xiaomi-touch` 发送 `TOUCH_FOD_ENABLE (10)` 和 `TOUCH_FODICON_ENABLE (16)` ioctl，且缺 `vendor_touchfeature_device` 权限 | **必带** → `patches/17/01` (`UdfpsHandler.cpp` + `hal_fingerprint_default.te`) |
| 6 | 屏下指纹位置偏低导致新版录入界面遮挡、AIDL 指纹类型/坐标未声明 | `device-zijin-16` `e140357`, `91b6ff9` | 需声明 `persist.vendor.fingerprint.type=udfps_optical`、`sensor_location=540\|2147\|103` 及 `Settings` 的 `config_useLegacyUdfpsUi=true`（已核实 PixelOS 17 `Settings/res/values/custom_config.xml` 仍保留该开关） | **已保留在 `device-zijin-16`** |
| 7 | `citsensorservice@1.1` 启动崩溃 / `system_server` 访问被拒 | `vendor-sm8350-common-16` `012ac0d`<br>`device-sm8350-common-16` `bd9374e` | 上游 `vendor/sm8350-common` 的 `libssccalapi` 是空 stub，且 `vendor_hal_citsensorservice_xiaomi` 属性定义在 `vendor` 而非 `public` 导致 `system_server` 无法跨分区调用 | **必带** → `patches/17/03` + 提取真实 `libssccalapi.so` + `patches/17/01` (`sepolicy/public/attributes` + `private/system_server.te`) |
| 8 | `yupik` 平台 perf HAL 持续报错（不支持的 perflock 资源） | `vendor-sm8350-common-16` `f6dac75`<br>`device-zijin-16` `7d4bc17` | `perfboostsconfig.xml` 下发了 `yupik` 无效的 `0x43018000` (`cpu-llcc-ddr-bw max_freq`)；`targetresourceconfigs.xml` 未将 `irq_balancer (0xB/0x1)` 与 `0xC/0x6` 标为不支持；perf HAL 缺 `vendor_msm_irqbalance_prop` 权限 | **必带** → `patches/17/03` + 已在 `device-zijin-16` |
| 9 | 调度响应迟滞、`aw882xx` SmartPA 与内核日志疯狂刷屏 | `device-sm8350-common-16` `bd9374e` | 默认未配置均衡 `uclamp`，`aw882xx_smartpa` I2C `1-0034`/`1-0035` 默认开启 `print_dbg` 刷屏 | **必带** → `patches/17/01` (`init.qti.kernel.rc`) |
| 10 | HotwordEnrollment APK 在国行底包/现行系统不可用或异常 | `device-sm8350-common-16` `bd9374e`<br>`vendor-sm8350-common-16` `f6dac75` | `HotwordEnrollment{OK,X}GoogleHEXAGON_WIDEBAND` 与现行签名/DSP 不兼容且引发日志报错 | **必带** → `patches/17/01` + `patches/17/03` |
| 11 | Enforcing SELinux 各类 AVC 拒绝（相机、指纹、传感器、温控、NFC Secure Element） | `device-sm8350-common-16` `bd9374e`<br>`device-zijin-16` `5ac6957`, `7d4bc17` | `mi_thermald` 写 `vendor.sys.thermal.*`/`persist.vendor.tracking.dfs` 被拒；`hal_secure_element_default` 缺 `vendor_nfc_vendor_data_file:dir search`；`mi_display` / `synaptics_tcm.0/wakeup` / `xdsp` / `proc_stat` 等 | **必带** → `patches/17/01` + 已在 `device-zijin-16`（**已剔除 PixelOS 17 废弃的 `pih_disable_prop`**） |
| 12 | `camera.qcom.so` 缺失 `/vendor/etc/camera/camera_cnf.txt` | `device-sm8350-common` (14 有) → `sm8350-common@seventeen` `f691494` (已删除) | `extract-files.py` 将 `st_license.lic` 二进制替换为 `camera_cnf.txt`，而 PixelOS `sm8350-common` 移除了该文件转交 `MIUICamera` | **必带（新发现）** → `patches/17/04`（在 `device/xiaomi/zijin` 补回） |
| 13 | WCN6750 Wi-Fi 配置路径缺失、Goodix 指纹库加载名不匹配、挖孔黑块遮挡 | `device-zijin` `530d8e4` → `device-zijin-16` `5ac6957` | WCN6750 查找 `qca6750/WCNSS_qcom_cfg.ini`；HAL 查找 `fingerprint.goodix_fod.default.so`；`config_fillMainBuiltInDisplayCutout=true` 产生方形黑遮挡 | **已保留在 `device-zijin-16`**（`Android.bp` symlink + `FrameworkOverlayZijin`） |
| 14 | 音频 HAL 路由与 `sm8350-common` 源码编译冲突 | `device-zijin-16` `3a31c57` + `vendor-zijin-16` `1adf30b` | `sm8350-common` 源码编译 `audio.primary.lahaina` + `/vendor/lib/{liba2dpoffload,libssrec}.so`；`zijin` 设 `ro.hardware.audio.primary=zijin`，预编译 `audio.primary.zijin.so` 重定向到 `/odm/lib/` 与 `libaudioroute-v34.so`（已核实与 `lisa@seventeen` 完全同构，零冲突） | **已保留在 `device-zijin-16` & `vendor-zijin-16`** |
| 15 | 国内网络环境下状态栏蜂窝信号图标常驻感叹号 (`!`) | `main` `2c60e5b` (`systemui-hide-cellular-exclamation-16.patch`) | 默认 Captive Portal 检测失败触发 `SignalDrawable` 错误态；Android 17 拆分为 `showExclamationMarkForCellular` 与 `showExclamationMarkForSatellite` | **可选但推荐** → `patches/17/05`（已适配 Android 17 `MobileIconInteractor.kt` & `MobileIconInteractorKairos.kt`） |
| 16 | PixelOS 14 专属过渡补丁（`hardware-xiaomi-megvii`、`libfmjni-qpr3`、`intentresolver-qpr3`、`telephony-qpr3`、77 手动库、预编译内核、8 个 CAF 显示库、`mi_disp` `disp_param` UDFPS） | `main` `a2512af`、14 各分支 | 仅因 Android 14 QPR3 / 预编译 `5.4.274-qgki` 内核存在 | **已淘汰（17 不再需要）** |

---

## 3. 上游 PixelOS 17 (`seventeen`) 生态与跨代变更核查

截至 **2026 年 12 月 13 日**，全部上游 `seventeen` 仓库状态与关键跨代改动核查如下：

| 仓库 | 分支 | 核查提交（日期） | Android 17 / LineageOS 24.0 关键变更 |
| :--- | :---: | :--- | :--- |
| `PixelOS-AOSP/android_manifest` | `seventeen` | `f656916` (2026-12-08) | 基于 `android-17.0.0_r1`，已同步 12 月 ASB 安全补丁，内置 `github` / `gitlab` / `lineageos` remote |
| `PixelOS-Devices/android_device_xiaomi_sm8350-common` | `seventeen` | `f691494` (2026-11-09) | • FCM 升至 `target-level="7"`（`778db2d`）<br>• eBPF 内核版本覆写 `ro.bpf.kver_override=5.10.239`（`c72b337`）<br>• Legacy `libion` 开关 + `device/lineage/sepolicy/libion/sepolicy.mk`（`ed9cb79`）<br>• `vendor_sysfs_usb_c` → `sysfs_typec`（`c5b03d3`）<br>• Android 17 WFD（`marvel_g A171WEH.20` + `WfdCommon.patch` + `android.media.audio.common.types-V5-cpp.so`，`79d5488`）<br>• 移除了 `TARGET_KERNEL_NO_GCC`、`PRODUCT_ENABLE_UFFD_GC`、显式 `fastbootd`、`libvndfwk_detect_jni`、`configs/camera_cnf.txt` |
| `PixelOS-Devices/android_kernel_xiaomi_sm8350` | `seventeen` | `1d62649` (2026-11-09) | 已内置 `zijin` 全部 DTSI 与 `zijin_QGKI.config`（`CONFIG_BQ_FUEL_GAUGE=y`）并修复 `mmhardware_sysfs` CFI 错误；**但上述 5 个 `zijin` 专属内核文件均未合入上游，需应用 `patches/17/02`** |
| `PixelOS-AOSP/android_hardware_xiaomi` | `seventeen` | `68f7d68` (2026-11-12) | 已合并 `lineage-24.0`；AIDL 指纹沿用 `xiaomi_hardware_biometrics_config_default`（默认 64-bit，兼容 `sm8350-common`） |
| `NoPrincessHere/proprietary_vendor_xiaomi_sm8350-common` | `seventeen` | `83b35ce` (2026-09-19) | 已更新 Android 17 WFD（`marvel_g`）与 `libtinyxml2-v34.so`；**但 `libssccalapi` 仍为空 stub、仍含 Hotword、`yupik` perf 配置仍未修，需应用 `patches/17/03` + `libssccalapi.so`** |
| `PixelOS-AOSP/android_device_custom_sepolicy` | `seventeen` | `HEAD` | 已将 PIH 替换为 `pif_prop`（`persist.sys.pif.*` / `sys.pif.overrides`），不再存在 `pih_disable_prop` |
| `PixelOS-Devices/android_device_xiaomi_lisa`（对照） | `seventeen` | `01a4303` (2026-03-27) | 同代 SM7325；实测其 `vendor/xiaomi/lisa` 在 Android 17 上继续使用 `audio.primary.lisa` + `/odm/lib/{liba2dpoffload,libssrec}` + `libaudioroute-v34` + `camera.qcom`/`libaudiocloudctrl` 链接标准 `libtinyxml2`，且 RRO 新增了 `status_bar_height_portrait` |

### Android 17 重点盯防排雷清单

1. **音频 HAL 共存与实机路由**：`sm8350-common@seventeen` 源码编译 `audio.primary.lahaina` + `/vendor/lib/{liba2dpoffload,libssrec}.so`，而 `zijin` 设置 `ro.hardware.audio.primary=zijin` 并由 `vendor-zijin-16` 提供 `audio.primary.zijin.so` + `/odm/lib/{liba2dpoffload,libssrec}.so`（与 `lisa@seventeen` 架构一致）。编译期核对无同名模块冲突，实机重点测双扬声器、听筒、蓝牙 A2DP/SCO、通话录音。
2. **`libtinyxml2` ABI 观察**：经核查 `NoPrincessHere/proprietary_vendor_xiaomi_lisa@seventeen`，`camera.qcom.so` 和 `libaudiocloudctrl.so` 仍直接依赖 `libtinyxml2`（`libhdrdynamic*` 依赖 `libtinyxml2_1`），仅 `sm8350-common` 的 `libdpps.so` 和 `libsnapdragoncolor-manager.so` 需替换为 `libtinyxml2-v34.so`（上游 `vendor/sm8350-common@seventeen` 已处理）。若 Android 17 运行期相机或音频控制报 `tinyxml2` 符号错误，再对 `vendor/xiaomi/zijin` 对应库补 `replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so')`。
3. **VINTF（FCM level 7）与 `checkvintf`**：`sm8350-common@seventeen` 已将 `hidl/manifest_lahaina.xml` 升至 `target-level="7"`；`device/xiaomi/zijin` 未覆盖该清单，编译期关注 `checkvintf` 是否对旧版 HIDL 报错。
4. **5.4 内核 eBPF 覆写与 legacy `libion`**：`sm8350-common@seventeen` 已设 `ro.bpf.kver_override=5.10.239` 与 `soong_config_set_bool,libion,legacy_impl,true`，首次开机需确认 `bpfloader`、流量统计、热点共享和相机/指纹 ION 内存分配均正常。
5. **双供屏幕提示**：当前 `kernel/xiaomi/sm8350` 上游仅包含主供面板 `dsi-panel-k9e-42-02-0a-dsc-cmd.dtsi`（已打 `patches/17/02` 补丁）；若遇到二供 `k9e-35-02-0b` 机器需另行从官方 DTBO / `zijin-s-oss` 移植对应 DTSI。

---

## 4. 存储空间规划（完全保留 PixelOS 16）

### 4.1 编译机现状与空间需求

当前 16C / 62G RAM 构建机磁盘状态（12 月 7 日统计）：
- **系统 SSD（`/`，242G）**：已用 `190G`（`/ssd/out` `137G` + `/ssd/prebuilts` `50G`），**仅剩 `52G`**
- **数据 HDD（`/mnt/hdd`，246G）**：已用 `114G`（`pixelos16` 源码约 `85G` + `swapfile` `16G` + `work` `13G`），**仅剩 `129G`**
- 一套完整的 PixelOS 17（`--depth=1` 源码约 `135–155G` + `out/` 约 `140–160G`）需要 **`280–310G`** 可用空间。

### 4.2 可选存储方案

1. **方案 A（推荐，完全独立隔离）**：挂载一块 **`350–400GB` 新 SSD** 到 `/mnt/pixelos17`，PixelOS 17 源码与 `out/` 完全隔离，与 `/mnt/hdd/pixelos16` 及 `/ssd` 零交叉。
2. **方案 B（扩容现有磁盘）**：将 `/mnt/hdd` 扩容 `+250GB`（放源码），根盘 `/` 扩容 `+150GB`（放 `out_17` 与 `prebuilts_17`）。
3. **方案 C（仅清 16 中间产物）**：在本地保留好 `Pixel/out_16/` 刷机包后，仅清理 `/ssd/out` 下 Soong 中间产物（保留 `pixelos16` 全部源码和成品），可腾出约 `125G`（合计约 `305G`，建议仍额外加挂 `100–150GB` 缓冲盘）。

---

## 5. 开箱即用的 PixelOS 17 同步、打补丁与构建步骤

所有 PixelOS 17 补丁均位于 [`patches/17/`](../patches/17/)，清单位于 [`local_manifests/zijin-17.xml`](../local_manifests/zijin-17.xml)。

### 5.1 准备 `civi1s` 仓库并同步 PixelOS 17 源码

```bash
# 1. 拉取 civi1s（需要同时拉到 origin/vendor-sm8350-common-16 以便提取 libssccalapi.so）
git clone https://github.com/mseoje05-cell/civi1s.git
zijin_repo=$(realpath civi1s)

# 2. 在独立磁盘目录初始化 PixelOS 17
mkdir -p /mnt/pixelos17/src && cd /mnt/pixelos17/src
repo init -u https://github.com/PixelOS-AOSP/android_manifest.git -b seventeen --git-lfs --depth=1

# 3. 放入 PixelOS 17 本地清单并同步
mkdir -p .repo/local_manifests
cp "$zijin_repo/local_manifests/zijin-17.xml" .repo/local_manifests/
repo sync -c -j16 --force-sync --no-clone-bundle --no-tags
```

### 5.2 应用 5 组已验证补丁 + 补齐 `libssccalapi.so`

```bash
# 1. device/xiaomi/sm8350-common (cnss2 门控 + UDFPS touch ioctl + uclamp/SmartPA 静默 + SEPolicy + 删 Hotword)
git -C device/xiaomi/sm8350-common apply "$zijin_repo/patches/17/01-device-sm8350-common-17-zijin.patch"

# 2. kernel/xiaomi/sm8350 (S3908P DTS/FOD/modedata + k9e 面板 LHBM/ESD + 充电 XM_PROP/OOB/fb_notifier 死锁)
git -C kernel/xiaomi/sm8350 apply "$zijin_repo/patches/17/02-kernel-sm8350-17-zijin.patch"

# 3. vendor/xiaomi/sm8350-common (libssccalapi.so 真实库 + 禁用 yupik 无效 perf 资源 + 删 Hotword)
git -C "$zijin_repo" show origin/vendor-sm8350-common-16:proprietary/vendor/lib64/libssccalapi.so \
  > vendor/xiaomi/sm8350-common/proprietary/vendor/lib64/libssccalapi.so
# 核对 SHA-256 应为 fba1b43227442a52dd22d1306a3be532c3d431e5afd9e8f2c882e95ae3d1e830 (125096 bytes)
sha256sum vendor/xiaomi/sm8350-common/proprietary/vendor/lib64/libssccalapi.so
git -C vendor/xiaomi/sm8350-common apply "$zijin_repo/patches/17/03-vendor-sm8350-common-17-zijin.patch"

# 4. device/xiaomi/zijin (补回被 sm8350-common 删除的 camera_cnf.txt + status_bar_height_portrait)
git -C device/xiaomi/zijin apply "$zijin_repo/patches/17/04-device-zijin-17-delta.patch"

# 5. [可选，国内推荐] frameworks/base (隐藏蜂窝信号图标感叹号，已适配 Android 17 Cellular/Satellite 拆分)
git -C frameworks/base apply "$zijin_repo/patches/17/05-frameworks-base-17-hide-cellular-exclamation.patch"
```

### 5.3 编译与产物隔离保存

```bash
export OUT_DIR=/mnt/pixelos17/out
source build/envsetup.sh
breakfast zijin
m pixelos
```

编译完成后，将产物拉回本地新建目录 `Pixel/out_17/`（`PixelOS_zijin-17*.zip`、`boot.img`、`vendor_boot.img`、`dtbo.img`、`vbmeta.img`、`vbmeta_system.img`），严格保持 `Pixel/out_16/` 与 `Pixel/out/` 不动。

---

## 6. 实机验收与分支归档清单

1. **启动与存储**：Recovery / Sideload 正常进系统、`/data` 加密正常、无 20 秒 `cnss2` 卡顿、`dmesg` 无 `aw882xx` 日志刷屏与 `perflock` 报错。
2. **显示与触控**：Synaptics S3908P 触控正常、120Hz 与自动亮度平滑、前摄挖孔无黑框、LHBM 关闭无闪黑、静置与亮息屏无 ESD 黑屏复位。
3. **屏下光学指纹**：低位 legacy 录入 UI 正常、亮屏与息屏（AOD）指纹解锁识别率正常。
4. **快充与热管理**：55W 快充握手正常、**快充过程中反复亮屏/熄屏无黑屏死锁**、`adb shell dmesg | grep qti_battery` 无越界或属性错位、`mi_thermald` 无 AVC 拒绝。
5. **音频、相机与无线**：双扬声器（`audio.primary.zijin` + `aw882xx`）/ 听筒 / 蓝牙音频正常；后置三摄与前置 32MP AF 正常（核实 `/vendor/etc/camera/camera_cnf.txt` 已就位）；Wi-Fi（WCN6750）、5G 双卡与通话、NFC（Secure Element）正常；蜂窝信号图标无误报感叹号。
6. **SELinux 与网络栈**：`adb shell getenforce` 输出 `Enforcing`，无关键功能 `avc: denied`；`bpfloader` 与流量统计正常。
7. **分支归档**：实机全项验收通过后，在 `mseoje05-cell/civi1s` 创建并推送 `device-zijin-17`、`device-sm8350-common-17`、`kernel-zijin-17`、`vendor-zijin-17`、`vendor-sm8350-common-17` 五个稳定分支，并将 `local_manifests/zijin-17.xml` 与 `patches/17/` 合入 `main`。
