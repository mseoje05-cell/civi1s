# 05. Phase 1 设备树、Vendor 仓库构建与 MikuUI 实机校准报告

本报告汇总在远程工作机（`root@35.215.158.132`）上生成的 **5 个可编译 Git 仓库**，以及拆解实机已刷入运行的 **`MikuUI-Blooming-zijin-25101315-OFFICIAL.zip`** 后提取出的全部真机校准参数。

---

## 1. 已就绪的 5 个 Git 仓库汇总

位置：`/root/zijin_work/trees/`（当前所有仓库均已提交至干净的 `fourteen` 分支，`git status` 零脏文件；服务器剩余空间 `61 GiB`）：

| 仓库路径 | 体积 | 分支 & 最新 Commit | 核心作用 |
| :--- | ---: | :--- | :--- |
| `device/xiaomi/zijin` | `1.4M` | `fourteen` (`f33b89a`) | 主设备树：`pixelos_zijin.mk` / `lineage_zijin.mk`、`BoardConfig.mk`、`device.mk`、`yupikidp` 音频、ODM VINTF、`sensors/hals.conf`、MikuUI 实测校准 Overlays、清洗后的 `proprietary-files.txt`（643 项） |
| `device/xiaomi/zijin-kernel` | `171M` | `fourteen` (`bbf12c5`) | Phase 1 预编译内核仓库：含 `OS1.0.12.0.ULPCNXM` 的 `Image`（`5.4.274-qgki-g07a0d7446d58`）、`dtb.img`、`dtbo.img`、46 个 `vendor_ramdisk` 模块及 111 个 `vendor` 模块，支持 `USE_PREBUILT_KERNEL ?= true` 一键切换 |
| `device/xiaomi/sm8350-common` | `5.2M` | `fourteen` (`0635cd4`) | 基于 LineageOS `lineage-21` 公共树，注释掉 5 个中国版底包缺失项并在 `setup-makefiles.sh` 的 `write_headers` 守卫加入 `zijin` |
| `vendor/xiaomi/zijin` | `1.9G` | `fourteen` (`76a8ab3`) | 由官方 `extract-files.sh` + `patchelf-0_9` / `SigScan` 0 报错提取的 643 个 `zijin` 专属 Blobs（含已修正 `SONAME` 为 `fingerprint.lahaina.so` 的 Goodix FOD 库与相机补丁） |
| `vendor/xiaomi/sm8350-common` | `422M` | `fourteen` (`e64e39a`) | 由官方 `extract-files.sh` 0 报错提取的 724 个 SM8350/SM7325 公共 Blobs（总计 `1367` 个提取文件） |

---

## 2. MikuUI Blooming（Android 16）实机包拆解与校准结果

通过 `payload-dumper-go` 从 `MikuUI-Blooming-zijin-25101315-OFFICIAL.zip` 解出 `boot`、`vendor_boot`、`dtbo`、`vendor_dlkm`、`vendor`、`odm`、`product`（保存于 `/root/zijin_work/miku_rom/`），补全了原 GitHub 私有仓库 `Miku_device_xiaomi_mojin` 中缺失的关键真机配置。

### 2.1 内核与 Boot 架构对比

| 对比项 | HyperOS `OS1.0.12.0`（Phase 1 基线） | MikuUI Blooming（Android 16 实测） |
| :--- | :--- | :--- |
| **Android / SDK** | Android 14 / `sdk=34`（Vendor VNDK 30） | Android 16 / `sdk=36`（`BP2A.250605.031.A3`） |
| **Boot Header** | `header_version = 3` | `header_version = 4`（双 ramdisk `vendor_ramdisk00` + `recovery`） |
| **Kernel 版本** | `5.4.274-qgki-g07a0d7446d58` (Clang 11) | `5.4.292-qgki-g8096b7f67029` (Clang 20, LTO/PGO/BOLT) |
| **模块部署** | `vendor_ramdisk` (46 `.ko`, 含 `msm_drm.ko`) + `vendor/lib/modules` (111 `.ko`) | `vendor_ramdisk` (9 个触控/hwid `.ko`，`msm_drm` 编入内核) + `vendor_dlkm` (98 `.ko`, 含 `goodix_fod.ko` / `qti_battery_charger_main_odin.ko`) |

> [!TIP]
> MikuUI 的成功验证说明：**骁龙 778G+ / `zijin` 在 5.4 QGKI 开源内核体系下完全能跑通到 Android 16**，且它的 RRO 参数已经过真机长时间验证。

### 2.2 已写入 `device/xiaomi/zijin` 的实测校准参数

以下参数全部从 MikuUI 的 `vendor/overlay/*.apk`（利用自编 Python ARSC 解析器解码 Android 16 Compact 资源表）与 `vendor/` 配置直接读取并写入 `device/xiaomi/zijin/overlay/` 与 `sensors/hals.conf`，且已通过 `xmllint --noout` 校验：

| 参数类别 | 实测精确值（已校准写入设备树） | 说明 |
| :--- | :--- | :--- |
| **前摄挖孔 SVG** | `M 0,0 H -36 V 95 H 36 V 0 H 0 Z` | `config_mainBuiltInDisplayCutout` |
| **屏幕圆角 & 状态栏** | `rounded_corner_radius = 98px`<br>`rounded_corner_radius_adjustment = 5px`<br>`status_bar_height_default = 108px`<br>`quick_qs_offset_height = 100px`<br>SystemUI `rounded_corner_content_padding = 50px` | 实机曲面屏圆角对齐参数 |
| **物理电源键位置** | `physical_power_button_center_screen_location_y = 1100px` | SystemUI 侧边电源提示位置 |
| **Goodix 屏下指纹** | `config_udfps_sensor_props = [540, 2147, 103]`<br>`physical_fingerprint_sensor_center_screen_location_y = 2147px`<br>`config_udfpsEnrollProgressBar = 108` | 与 HyperOS `vendor/build.prop`（`437,2046` + `206x206`）中心点几乎 1 像素不差 |
| **UDFPS 虚拟传感器** | `sensors/hals.conf` 加入 `sensors.xiaomi.v2.so` 并启用 `sensors.xiaomi.v2` | 使 `org.lineageos.sensor.udfps` 与 `double_touch` 正常暴露给框架 |
| **120Hz 与烧屏保护** | `config_defaultPeakRefreshRate = 120`；烧屏偏移 `±20 / ±50 / R=80` | 支持 60/90/120Hz 与 AOD 防烧屏 |
| **自动亮度曲线** | 完整 `108` 阶 Lux -> Nits 曲线（`4.5` ~ `1000.0` nits），`SettingDefault = 102`、`Minimum = 4`、`Dim = 2`、`Doze = 4` | 直接对齐真机屏幕亮度特性 |
| **Doze / AOD 亮度** | `xiaomi.sensor.aod`，亮度映射 `[-1, -1, -1, -1, 24, 4]` | 息屏 AOD 自动亮度切换 |
| **精确功耗模型 (`power_profile.xml`)** | `battery.capacity = 4500`，`screen.on = 74.26`，`screen.full = 411.21`，实测 SM7325+ 三丛集频点功耗、`bluetooth.active = 10.47` | 直接从 MikuUI RRO XML 转写并验证 |
| **Aperture 相机高帧率** | Camera `0`: `uhd/60|120`；Camera `1`: `fhd/60`；Camera `2`: `uhd/60` | 继承到 `overlay-lineage` |

---

## 3. 路线建议：PixelOS 14 vs 直接追新 PixelOS 15/16

基于 MikuUI 的拆解结果，给出清晰判断：
1. **依然强烈建议先以当前 5 个仓库编出 PixelOS 14（或先编一版 `lineage_zijin`）**：
   - 当前所有 HAL（`audio@6.0`、`camera.provider@2.4`、`biometrics.fingerprint@2.3`、`keymaster@4.1`、`radio@1.5`、`VNDK 30`）与 `OS1.0.12.0` 的 `5.4.274-qgki` 内核**无需修改一行内核代码**即可直接在 Android 14 上对齐点亮，成功率最高、排错范围最小。
   - PixelOS 14 中需要真机核实的小细节：检查 `vendor/aosp/config/common_full_phone.mk` 路径是否一致，以及开机后核实振动马达（`aw8622x` 通过 `vendor.qti.hardware.vibrator.service` 是否响应；如不震动可切换 Miku 的 `vibrator.service.xiaomi_mona` 预编译或从 `mojin`/开源分支取 `awinic` vibrator HAL）。
2. **跑通 PixelOS 14 后再升 Android 15 / 16**：
   - 你手上的 MikuUI 5.4.292 内核包已经证明 `5.4` 内核可以带起 Android 16，后续 Phase 2/升级阶段只需在开源内核中合入对应的 BPF/HIDL 适配补丁，即可复用当前整套 `device/xiaomi/zijin` 向上升版本。

---

## 4. 下一步操作：推送 GitHub 与高配机开编指令

### 4.1 将 5 个仓库推送到你的 GitHub（可在当前服务器完成）
在 GitHub 新建 5 个仓库（`vendor/xiaomi/*` 建议设为 Private），然后在服务器上依次推送：
```bash
# 例：在 /root/zijin_work/trees/ 下对 5 个目录分别执行
git -C /root/zijin_work/trees/device/xiaomi/zijin remote add origin git@github.com:<YOUR_USER>/android_device_xiaomi_zijin.git
git -C /root/zijin_work/trees/device/xiaomi/zijin push -u origin fourteen

git -C /root/zijin_work/trees/device/xiaomi/zijin-kernel remote add origin git@github.com:<YOUR_USER>/android_device_xiaomi_zijin-kernel.git
git -C /root/zijin_work/trees/device/xiaomi/zijin-kernel push -u origin fourteen

git -C /root/zijin_work/trees/device/xiaomi/sm8350-common remote add origin git@github.com:<YOUR_USER>/android_device_xiaomi_sm8350-common.git
git -C /root/zijin_work/trees/device/xiaomi/sm8350-common push -u origin fourteen

git -C /root/zijin_work/trees/vendor/xiaomi/zijin remote add origin git@github.com:<YOUR_USER>/proprietary_vendor_xiaomi_zijin.git
git -C /root/zijin_work/trees/vendor/xiaomi/zijin push -u origin fourteen

git -C /root/zijin_work/trees/vendor/xiaomi/sm8350-common remote add origin git@github.com:<YOUR_USER>/proprietary_vendor_xiaomi_sm8350-common.git
git -C /root/zijin_work/trees/vendor/xiaomi/sm8350-common push -u origin fourteen
```

### 4.2 在高配 Linux 编译机（≥32~64GB RAM / ≥500GB SSD / 16+ 核）拉源码开编
```bash
mkdir -p ~/pixelos && cd ~/pixelos
repo init -u https://github.com/PixelOS-Fourteen/manifest.git -b fourteen --git-lfs

mkdir -p .repo/local_manifests
cat <<'EOF' > .repo/local_manifests/zijin.xml
<?xml version="1.0" encoding="UTF-8"?>
<manifest>
    <project path="hardware/xiaomi" name="LineageOS/android_hardware_xiaomi" remote="github" revision="lineage-21" />
    <project path="device/xiaomi/sm8350-common" name="<YOUR_USER>/android_device_xiaomi_sm8350-common" remote="github" revision="fourteen" />
    <project path="device/xiaomi/zijin" name="<YOUR_USER>/android_device_xiaomi_zijin" remote="github" revision="fourteen" />
    <project path="device/xiaomi/zijin-kernel" name="<YOUR_USER>/android_device_xiaomi_zijin-kernel" remote="github" revision="fourteen" />
    <project path="vendor/xiaomi/sm8350-common" name="<YOUR_USER>/proprietary_vendor_xiaomi_sm8350-common" remote="github" revision="fourteen" />
    <project path="vendor/xiaomi/zijin" name="<YOUR_USER>/proprietary_vendor_xiaomi_zijin" remote="github" revision="fourteen" />
</manifest>
EOF

repo sync -c -j$(nproc) --force-sync --no-clone-bundle --no-tags
source build/envsetup.sh
# 首次验证请先确认 vendor/aosp/config/common_full_phone.mk 路径与 PixelOS 源码一致
lunch pixelos_zijin-userdebug
mka bacon -j$(nproc)
```
