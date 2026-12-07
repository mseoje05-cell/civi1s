# 06. 小米 Civi 1S（`zijin`）PixelOS 17（Android 17）适配规划

本文档记录将小米 Civi 1S（`zijin` / `k9e`）从已验证的 PixelOS 16 QPR2（BP4A）迁移至 **PixelOS 17（Android 17，`seventeen`）** 的完整技术调研与实施规划。

> 核心原则：**完全保留现有 PixelOS 16 源码、构建产物与本地 `Pixel/out_16/` 目录，不做删除或原地覆盖**；待磁盘空间就绪后再开编 PixelOS 17。

---

## 1. 上游生态与可行性核查

截至 **2026 年 12 月 7 日**，PixelOS 17 与 LineageOS 24.0 针对 SM8350 / SM7325 平台的所有关键上游分支均已就绪，且同平台兄弟机型小米 11 青春活力版（`lisa`）的 `seventeen` 设备树结构与 `sixteen-qpr2` 几乎一致，整体适配风险可控：

| 仓库 | 上游分支 | 已核查提交 | 关键状态与适配变化 |
| :--- | :--- | :--- | :--- |
| `PixelOS-AOSP/android_manifest` | `seventeen` | `HEAD` | 基于 `android-17.0.0_r1`，默认 `breakfast <device>` + `m pixelos` |
| `PixelOS-Devices/android_device_xiaomi_sm8350-common` | `seventeen` | `f691494` | 已完成 Android 17 / LineageOS 24.0 迁移：FCM 升至 `target-level="7"`、开启内核 BPF 版本覆写、启用 legacy `libion`、`libtinyxml2-v34.so` 依赖替换、`vendor_sysfs_usb_c` → `sysfs_typec`、Android 17 WFD、切回源码编译 Audio HAL / SoundTrigger HAL |
| `PixelOS-Devices/android_kernel_xiaomi_sm8350` | `seventeen` | `1d62649` | 已内置 `zijin-sm7325.dtsi`、`zijin-audio-overlay.dtsi`、`zijin-pinctrl.dtsi`、`zijin-sm7325-overlay.dts` 及 `arch/arm64/configs/vendor/zijin_QGKI.config` |
| `PixelOS-AOSP/android_hardware_xiaomi` | `seventeen` | `HEAD` | 已同步 LineageOS 24.0 |
| `NoPrincessHere/proprietary_vendor_xiaomi_sm8350-common` | `seventeen` | `83b35ce` | 已对齐 TheMuppets `lineage-24.0` 并更新 Android 17 WFD 系统 Blobs |
| `PixelOS-Devices/android_device_xiaomi_lisa`（参考） | `seventeen` | `01a4303` | 同代 SM7325 兄弟机，`BoardConfig.mk` / `device.mk` / `custom_lisa.mk` 与 16 QPR2 基本一致 |

---

## 2. 存储空间规划（完全保留 PixelOS 16）

### 2.1 编译机现状与空间需求

当前 16C / 62G RAM 构建机磁盘使用情况如下：

- **系统 SSD（`/`，242G）**：已用 `190G`（`/ssd/out` `137G` + `/ssd/prebuilts` `50G`），**仅剩 `52G`**
- **数据 HDD（`/mnt/hdd`，246G）**：已用 `114G`（`pixelos16` 源码约 `85G` + `swapfile` `16G` + `work` `13G`），**仅剩 `129G`**
- **双盘剩余合计**：约 **`181G`**

而一套完整的 PixelOS 17 构建（`--depth=1` 源码约 **`135–155G`** + `out/` 编译输出约 **`140–160G`**）需要 **`280–310G`** 可用空间，**在不扩容且保留全部 PixelOS 16 文件的前提下无法直接容纳第二套完整构建**。

### 2.2 可选存储方案

1. **方案 A（推荐，完全独立隔离）**：
   - 在云主机挂载一块 **`350–400GB` 新磁盘**（建议 SSD）到 `/mnt/pixelos17`。
   - PixelOS 17 的源码与 `out/` 全部独立放在 `/mnt/pixelos17`，与 `/mnt/hdd/pixelos16` 及 `/ssd` 零交叉、零风险。
2. **方案 B（扩容现有磁盘）**：
   - 将 `/mnt/hdd` 扩容至少 **`+250GB`**（用于存放 `pixelos17` 源码），并将根盘 `/` 扩容至少 **`+150GB`**（用于存放 `out_17` 与 `prebuilts_17`）。
3. **方案 C（保留 16 源码和成品，仅清理中间缓存）**：
   - 在本地已保存好 PixelOS 16 最终刷机包（`Pixel/out_16/`）后，**仅清理 `/ssd/out` 下的 Soong/编译中间产物**（保留 `pixelos16` 全部源码、`device/vendor/kernel` 树以及 `out/target/product/zijin` 成品），可腾出约 `125G`（总可用空间约 `305G`）。
   - 该空间处于可编译边缘，若选此方案建议仍额外加挂 **`100–150GB`** 缓冲盘以防链接或打包阶段写满磁盘。

---

## 3. 清单配置与仓库适配明细

### 3.1 Repo 初始化与 `local_manifests/zijin.xml`

```bash
repo init -u https://github.com/PixelOS-AOSP/android_manifest.git -b seventeen --git-lfs --depth=1
```

`.repo/local_manifests/zijin.xml`（全部指向 `seventeen` 分支）：

```xml
<?xml version="1.0" encoding="UTF-8"?>
<manifest>
  <project path="device/xiaomi/sm8350-common" name="PixelOS-Devices/android_device_xiaomi_sm8350-common" remote="github" revision="seventeen" clone-depth="1" />
  <project path="kernel/xiaomi/sm8350" name="PixelOS-Devices/android_kernel_xiaomi_sm8350" remote="github" revision="seventeen" clone-depth="1" />
  <project path="hardware/xiaomi" name="PixelOS-AOSP/android_hardware_xiaomi" remote="github" revision="seventeen" clone-depth="1" />
  <project path="vendor/xiaomi/sm8350-common" name="NoPrincessHere/proprietary_vendor_xiaomi_sm8350-common" remote="gitlab" revision="seventeen" clone-depth="1" />
</manifest>
```

> 若从 `civi1s` 现有已验证树迁移 `zijin` 专属仓，可直接使用 `device-zijin-16` 与 `vendor-zijin-16` 分支（或从本地 `pixelos16` 只读复制），待 PixelOS 17 验证通过后再推送为 `device-zijin-17`、`vendor-zijin-17` 等分支。

### 3.2 需重打的 3 个 `zijin` 关键补丁

经核查，以下 3 个在 PixelOS 16 上已验证必需的补丁，**上游 `seventeen` 分支仍未合入**，迁移时必须重新应用：

1. **`device/xiaomi/sm8350-common`（原 `0b97899`）** — 限定 `cnss2` 仅在 `lahaina` 加载，避免 SM7325（`yupik`）异常：
   - 文件：`rootdir/etc/init.target.rc`
   ```diff
    on early-fs
        start vold
   +
   +on early-fs && property:ro.boot.product.vendor.sku=lahaina
        exec_background u:r:vendor_modprobe:s0 -- /vendor/bin/modprobe -a -d /vendor/lib/modules/ cnss2
   ```

2. **`kernel/xiaomi/sm8350`（原 `7cce5eee7`）** — 修复 `zijin` Synaptics S3908P 触控驱动匹配及新版 Clang 编译：
   - 文件 1：`arch/arm64/boot/dts/vendor/qcom/zijin-sm7325.dtsi`
   ```diff
   -	xiaomi_ts_touch@0 {
   -		compatible = "xiaomi,ts-spi";
   +	synaptics_tcm@0 {
   +		compatible = "synaptics,tcm-spi";
   ```
   - 文件 2：`drivers/input/touchscreen/synaptics_s3908p/synaptics_tcm_core.c`
   ```diff
   -static int syna_tcm_get_charging_status()
   +static int syna_tcm_get_charging_status(void)
   ```

3. **`vendor/xiaomi/sm8350-common`（原 `a3d1be8`）** — 补齐 `citsensorservice` 所需的真实 `libssccalapi.so`：
   - 文件：`Android.bp` + `proprietary/vendor/lib64/libssccalapi.so`
   - 将原空 `cc_library_shared { name: "libssccalapi" }` 替换为 `cc_prebuilt_library_shared`（`check_elf_files: false`、`prefer: true`、`soc_specific: true`），并拷入真机提取的 `libssccalapi.so`。

### 3.3 `device/xiaomi/zijin` 与 `vendor/xiaomi/zijin` 复用

- `custom_zijin.mk` 引用的 `vendor/custom/config/common_full_phone.mk` 在 `PixelOS-AOSP/android_vendor_custom` (`seventeen`) 中路径与用法保持一致。
- `BoardConfig.mk`、`device.mk`、`AndroidProducts.mk`、`rro_overlays/`、`sensors/hals.conf`、`sepolicy/vendor/` 整体结构可直接从 PixelOS 16 副本迁入作为 `seventeen` 初始基线。

---

## 4. Android 17 重点排雷项

进入 `seventeen` 源码编译与真机调试时，重点盯防以下 4 项跨代差异：

1. **音频 HAL 源码化与命名/依赖核对**
   - `sm8350-common` `seventeen` 重新启用了 `audio.primary.lahaina`、`sound_trigger.primary.lahaina` 及 `liba2dpoffload` / `libbatterylistener` / `libexthwplugin` / `libhdmiedid` / `libhfp` / `libsndmonitor` / `libspkrprot` / `libssrec` 的源码构建。
   - `vendor/xiaomi/zijin` 中包含 `audio.primary.zijin.so`（依赖重定向至 `/odm/lib/liba2dpoffload.so` 与 `/odm/lib/libssrec.so`），需在编译期与实机音频测试中核对是否存在 Soong 模块/产物冲突及路由兼容问题。
2. **`libtinyxml2` → `libtinyxml2-v34.so` ABI 兼容**
   - `sm8350-common` `seventeen` 已将 `libdpps.so`、`libsnapdragoncolor-manager.so` 的 `libtinyxml2.so` 依赖替换为 `libtinyxml2-v34.so`。
   - `vendor/xiaomi/zijin/Android.bp` 中 `libaudiocloudctrl`、`camera.qcom.so` 仍声明依赖 `libtinyxml2`（以及 `libhdrdynamic`、`libhdrdynamicootf` 依赖 `libtinyxml2_1`）。若 Android 17 编译或运行时报错，需在 `extract-files.py` / `Android.bp` 对相应 `.so` 执行 `replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so')`。
3. **VINTF（FCM level 7）与 SELinux Enforcing**
   - `sm8350-common` `seventeen` 已将 `hidl/manifest_lahaina.xml` 升至 `target-level="7"`，并将 `vendor_sysfs_usb_c` 迁移为 `sysfs_typec`（已核对 `device/xiaomi/zijin/sepolicy/vendor/` 不涉及 `vendor_sysfs_usb_c`）。
   - 全量编译时需重点验证 `checkvintf` 与 `sepolicy` 检查，开机后核对 `getenforce == Enforcing` 与 `avc: denied`。
4. **5.4 内核 BPF 兼容与 `libion`**
   - `sm8350-common` `seventeen` 已加入内核 BPF 版本覆写与 legacy `libion` 开关，需在真机启动后确认 `bpfloader`、网络流量统计与内存分配正常。

---

## 5. 实施与验收步骤

1. **准备独立磁盘并同步源码**：按第 2 节选定磁盘方案挂载目录 → `repo init`（`seventeen`）→ 配置 `local_manifests/zijin.xml` → `repo sync -c -j16 --force-sync --no-clone-bundle --no-tags`。
2. **迁入设备树与补丁**：只读复制 `device/xiaomi/zijin` 与 `vendor/xiaomi/zijin` 到 PixelOS 17 工作区；对 `sm8350-common`、`kernel/xiaomi/sm8350`、`vendor/xiaomi/sm8350-common` 应用 3.2 节的 3 个补丁。
3. **全量编译**：
   ```bash
   source build/envsetup.sh
   breakfast zijin
   m pixelos
   ```
   针对 Android 17 编译期报错（如 `libtinyxml2-v34`、Audio HAL、VINTF/SELinux）逐项修正。
4. **产出拉取与隔离保存**：将产物拉回本地新建目录 `Pixel/out_17/`（`PixelOS_zijin-17*.zip`、`boot.img`、`vendor_boot.img`、`dtbo.img`、`vbmeta.img`、`vbmeta_system.img`），保持 `Pixel/out_16/` 与 `Pixel/out/` 不变。
5. **实机验收清单**：
   - Recovery / Sideload 正常进系统、`/data` 加密正常
   - 触控（Synaptics S3908P）、120Hz 显示与自动亮度、前摄挖孔适配
   - Goodix 屏下光学指纹录入与解锁
   - Wi-Fi（WCN6750）、5G 移动网络与通话、蓝牙、NFC
   - 双扬声器音频路由与马达震动
   - 相机拍照/录像
   - `adb shell getenforce` 输出 `Enforcing`
6. **分支归档**：实机验证通过后，将 `zijin` 的 Android 17 各仓库分支（如 `device-zijin-17` 等）及 `zijin-17.xml` 推送至 `mseoje05-cell/civi1s`。
