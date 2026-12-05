# 04. Phase 0 服务器解包与上游参考树盘点报告

本文档记录在远程 Linux 工作机（`root@35.215.158.132`，Debian 13 / `6.12.118+deb13-cloud-amd64`）上完成 **Phase 0** 全量解包后的真实系统盘点结果。

---

## 1. 远程工作环境与目录结构

- **底层网络优化**：已开启并持久化 **TCP BBR**（`/etc/sysctl.d/99-bbr.conf`：`net.core.default_qdisc=fq`、`net.ipv4.tcp_congestion_control=bbr`，`tcp_bbr` 模块已加载）。
- **已安装解包工具**：`git`、`python3`、`simg2img`、`fsck.erofs`（`erofs-utils 1.8.6`）、`unpack_bootimg`（`mkbootimg 34.0.5`）、`dtc`、`patchelf`、`rsync`、`jq` 及 `/usr/local/bin/lpunpack.py`。
- **目录分布（`/root/zijin_work/`，当前磁盘剩余 `68 GiB` / `99 GiB`）**：

| 路径 | 用途 | 占用大小 |
| :--- | :--- | ---: |
| `/root/zijin_work/zijin_images_OS1.0.12.0.ULPCNXM_20250212.0000.00_14.0_cn_9001687e75.tgz` | 官方原始线刷包（MD5 `9001687e75fb9db45159b7ec569fab74` 校验通过） | `6.7 GiB` |
| `/root/zijin_work/firmware/` | 解压后的官方固件目录（含 `images/` 与脚本） | ~`10.3 GiB` |
| `/root/zijin_work/dump/{vendor,odm,system_ext,product,system}` | EROFS 解包后的 5 大核心只读文件系统树 | `~9.6 GiB`（其中 `vendor` `2.7G`、`product` `5.1G`、`system` `1010M`、`system_ext` `898M`、`odm` `1.2M`） |
| `/root/zijin_work/prebuilt/{boot,vendor_boot,vendor_ramdisk,dtbo.img}` | 拆解出的内核、`dtb`、`dtbo.img` 及 `vendor_ramdisk` 模块 | ~`110 MiB` |
| `/root/zijin_work/ref/` | 4 个浅克隆参考上游仓库 | `~7.7 MiB` |
| `/root/zijin_work/Pixel/` | 同步的调研与规划文档 | `48 KiB` |

*(注：中间产物 `super_raw.img` 与 `partitions/*_a.img` 在提取完成后均已删除回收空间。)*

---

## 2. 官方固件实测关键发现

### 2.1 核心系统属性（`build.prop` / `default.prop`）

| 属性名 | 实测值 | 来源文件 | 对适配的意义 |
| :--- | :--- | :--- | :--- |
| `ro.build.version.release` / `sdk` | `14` / `34` | `system/system/build.prop` | 系统层确定为 Android 14（QSSI） |
| `ro.treble.enabled` / `ro.vendor.qti.va_aosp.support` | `true` / `1` | `system/system/build.prop` | 完整 Treble + 高通 AOSP VA 支持 |
| `ro.vndk.version` | `30` | `vendor/default.prop` | **重要**：Vendor 采用 GRF / **VNDK 30** 基线 |
| `ro.board.first_api_level` / `ro.board.api_level` | `30` / `30` | `vendor/build.prop` | 设备板级 API 等级为 30（对应 Android 11 芯片基线） |
| `ro.product.first_api_level` | `31` | `vendor/build.prop` | 出厂系统 API 等级 31（Android 12） |
| `ro.vendor.build.version.release` / `sdk` | `13` / `30` | `vendor/build.prop` | Vendor 指纹沿用 13 基线标记 |
| `ro.vendor.build.fingerprint` | `Xiaomi/zijin/zijin:13/RKQ1.211001.001/V816.0.12.0.ULPCNXM:user/release-keys` | `vendor/build.prop` | 官方底包指纹 |
| `ro.vendor.build.security_patch` | `2025-01-01` | `vendor/build.prop` | 必须与构建的 `VENDOR_SECURITY_PATCH` 对齐 |
| `ro.product.vendor.model` / `marketname` | `2109119BC` / `Xiaomi Civi 1S` | `vendor/build.prop` | 设备型号与市场名 |
| `ro.hardware.wlan.chip` / `mimo` / `dbs` | `6750` / `1` / `0` | `vendor/build.prop` | WCN6750 Wi-Fi/BT 芯片配置 |
| `ro.hardware.fp.fod` / `location` | `true` / `low` | `vendor/build.prop` | 屏下光学指纹启用，位置靠下 (`low`) |

### 2.2 内核与 DLKM 模块双目录现象（极其关键的实测发现！）
在拆解 `boot.img`、`vendor_boot.img` 与 `vendor/lib/modules/` 后，发现官方固件同时存在两套内核版本标记（`vermagic`）的 `.ko` 模块：

| 目录 | 模块数量 | 实测 `vermagic` | 对应镜像 |
| :--- | ---: | :--- | :--- |
| `prebuilt/vendor_ramdisk/lib/modules/` | `1`（`msm_drm.ko`） | `5.4.274-qgki-g07a0d7446d58 SMP preempt mod_unload modversions aarch64` | `boot.img`（`5.4.274-qgki-g07a0d7446d58`） |
| `dump/vendor/lib/modules/`（根目录） | `111` | `5.4.274-qgki-g07a0d7446d58 SMP preempt mod_unload modversions aarch64` | `boot.img`（`5.4.274-qgki-g07a0d7446d58`） |
| `prebuilt/vendor_ramdisk/lib/modules/5.4-gki/` | `45` | `5.4.274-g07a0d7446d58 SMP preempt mod_unload modversions aarch64` | `boot-gki.img`（`5.4.274-g07a0d7446d58`） |
| `dump/vendor/lib/modules/5.4-gki/` | `230` | `5.4.274-g07a0d7446d58 SMP preempt mod_unload modversions aarch64` | `boot-gki.img`（`5.4.274-g07a0d7446d58`） |

> [!IMPORTANT]
> **Phase 1 Prebuilt 打包结论**：
> - `boot.img` 使用 `5.4.274-qgki-g07a0d7446d58`（启用 `modversions` CRC 校验，与 `vendor_ramdisk/lib/modules/msm_drm.ko` 及 `vendor/lib/modules/*.ko` 共 111 个非 GKI 模块匹配，例如 `aw882xx_dlkm.ko`、`adsp_loader_dlkm.ko`）。
> - `5.4-gki/` 子目录的 `.ko` 是供标准 GKI 内核参考用的。因此在 Phase 1 直接沿用 `boot.img` 提取的 `kernel` 时，**应保留 `vendor_boot` 中的 `msm_drm.ko` 以及 `vendor/lib/modules/` 根目录下的 111 个 `qgki` 模块**（并同时保留 `5.4-gki/` 下 `vendor_ramdisk` 原样启动脚本依赖，或原样复用 `vendor_ramdisk` 的 `/lib/modules` 布局），确保启动阶段不因 `vermagic` 不匹配而拒载。

### 2.3 VINTF HAL 清单实测（`vendor/etc/vintf/` + `odm/etc/vintf/manifest_zijin.xml`）
实测确认 `zijin` 在运行期通过 **Vendor `manifest_yupik.xml` + `vendor/etc/vintf/manifest/*.xml` + ODM `manifest_zijin.xml`** 组合声明 HAL（`odm` 中按机型存放多个 `manifest_<device>.xml`，构建时只保留 `zijin` 所需项）：

| 子系统 | 接口与版本 | 协议 | 来源文件 |
| :--- | :--- | :---: | :--- |
| **显示 / 合成** | `android.hardware.graphics.composer@2.4`<br>`allocator@3.0` / `mapper@3.0` / `vendor.qti.hardware.display.*@3.0` | HIDL | `vendor/etc/vintf/manifest/` |
| **亮度 / 电源** | `android.hardware.light` (`ILights/default`)<br>`android.hardware.power` (`IPower/default`) | AIDL | `android.hardware.lights-qti.xml` / `power.xml` |
| **健康 / USB / 温控** | `android.hardware.health@2.1` / `usb@1.2` / `thermal@1.0` | HIDL | `vendor/etc/vintf/manifest/` |
| **指纹 / FOD** | `android.hardware.biometrics.fingerprint@2.1`<br>`vendor.xiaomi.hardware.fingerprintextension@1.0`<br>`com.fingerprints.extension@3.0` | HIDL | `AHBF@2.1-service.xml` / `fod.xml` |
| **振动马达** | `android.hardware.vibrator` (`IVibrator/vibratorfeature`) | AIDL | `vendor.xiaomi.hardware.vibratorfeature.service.xml` |
| **触控特性** | `vendor.xiaomi.hw.touchfeature@1.0` | HIDL | `vendor.xiaomi.hw.touchfeature@1.0-service.xml` |
| **音频 / 音效 / ST** | `android.hardware.audio@6.0` / `audio.effect@6.0`<br>`android.hardware.soundtrigger@2.3` | HIDL | `manifest_yupik.xml` |
| **蓝牙 / 蓝牙音频** | `android.hardware.bluetooth@1.0` / `bluetooth.audio@2.0`<br>`vendor.qti.hardware.bluetooth_audio@2.0` | HIDL | `manifest_yupik.xml` |
| **相机** | `android.hardware.camera.provider@2.4` (`external/0`, `legacy/0`)<br>`vendor.qti.hardware.camera.postproc@1.0` | HIDL | `manifest_yupik.xml` |
| **安全密钥 / 加密** | `android.hardware.keymaster@4.1` / `gatekeeper@1.0` | HIDL | `manifest_yupik.xml` |
| **NFC** | `android.hardware.nfc@1.2` / `vendor.nxp.hardware.nfc@2.0` | HIDL | `odm/etc/vintf/manifest_zijin.xml` |
| **基带 / IMS / RIL** | `android.hardware.radio@1.5` (`ISap@1.2`, `slot1/2`)<br>`android.hardware.radio.config@1.1` / `vendor.qti.hardware.radio.ims@1.7` / `qtiradio@2.6` | HIDL | `manifest_zijin.xml` / `manifest_yupik.xml` |
| **红外 / 传感器 / Wi-Fi** | `android.hardware.ir@1.0` / `sensors@2.0` / `wifi@1.4` / `hostapd@1.2` / `supplicant@1.3` | HIDL | `vendor/etc/vintf/manifest/` |
| **小米充电 / 服务** | `vendor.xiaomi.hardware.micharge@1.0` / `misys@1.0~4.0` / `citsensorservice@1.1` | HIDL | `vendor/etc/vintf/manifest/` |

### 2.4 音频配置实测（`vendor/etc/audio/sku_yupik/`）
确认 `zijin` 的专属高通 YUPIK 音频配置文件存放在 `vendor/etc/audio/sku_yupik/`（与公共树对齐）：
- `mixer_paths_yupikidp.xml`、`mixer_paths_yupikqrd.xml`、`mixer_paths_overlay_static.xml`、`mixer_paths_overlay_dynamic.xml`
- `audio_platform_info_yupikidp.xml`、`audio_platform_info_intcodec.xml`
- `audio_policy_configuration.xml`、`audio_effects.xml`、`sound_trigger_mixer_paths_yupikidp.xml`

---

## 3. 上游参考仓库调研实测（`/root/zijin_work/ref/`）

已拉取的 4 个仓库经检查情况如下：
1. **`LineageOS/android_device_xiaomi_sm8350-common`（`lineage-21`）**：核心公共底座完好。
2. **`LineageOS/android_device_xiaomi_lisa`（`lineage-21`）**：官方 SM7325 对照机型树完好。
3. **`LineageOS/android_hardware_xiaomi`（`lineage-21`）**：小米 `touch` / `display` / `vibrator` / `fingerprint` 接口底座完好。
4. **`Diva-Room/Miku_device_xiaomi_zijin`（默认分支 `Blooming`，另有 `TDA`/`Udon`/`Vampire` 系列分支）**：
   - **重要发现**：Miku 的 `zijin` 设备树**不是基于 `sm8350-common`**，而是继承自私有仓库 `Diva-Room/Miku_device_xiaomi_mojin`（`miku.dependencies` 中还依赖 `divalab/proprietary_vendor_firmware` 和 `diva-ssh/Miku_vendor_xiaomi_zijin`）。
   - 其 `android/rro_overlays/MikuDeviceFrameworksOverlay` 与 `platform/props/product.prop` 等文件结构清晰，可以直接提取 **`zijin` 专属框架 RRO overlay（挖孔、圆角、状态栏、亮度、刷新率等）** 和 **`proprietary-files.txt` 增补清单**，并移植嫁接到标准的 LineageOS **`sm8350-common`** 底座上，从而避免依赖 Miku 私有 `mojin` 树。

---

## 4. 下一步执行建议

现在所有底层资产（`dump/`、`prebuilt/`、`ref/`）已经在服务器上准备完毕，接下来（依然无需立即升配服务器）即可在当前机器上推进 **Phase 1 准备工作**：
1. 在服务器生成 `device/xiaomi/zijin` 初始骨架（继承 `sm8350-common` + 移植 `Miku_device_xiaomi_zijin` 的有效 RRO Overlay + 写入实测 `BoardConfig.mk` / `fstab.qcom` / `vintf` 规则）。
2. 利用 `sm8350-common/extract-files.sh` 与 `zijin/extract-files.sh` 直接从 `/root/zijin_work/dump/` 生成完整的 `vendor/xiaomi/zijin` 与 `vendor/xiaomi/sm8350-common` 闭源仓库，推上你的 GitHub 私有/公开仓库。
3. 当源码和设备树全部写好、准备 `repo sync` + `mka bacon` 编译时，再临时对服务器扩容（或另起一台高配临时编译机拉取你推好的仓库）即可。
