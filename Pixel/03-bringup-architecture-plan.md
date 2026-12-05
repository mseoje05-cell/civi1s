# 03. 方案 A 分阶段实施路线图与工程指南

本文档面向从零构建 **小米 Civi 1S（`zijin`）PixelOS 14** 第三方包，基于 [01-device-firmware-analysis.md](./01-device-firmware-analysis.md) 的实测参数与 [02-upstream-ecosystem-research.md](./02-upstream-ecosystem-research.md) 的上游代码结构设计，按 **Phase 0 -> Phase 3** 顺序执行。

---

## 1. 开发与编译环境规划

> [!IMPORTANT]
> **macOS 无法直接编译 AOSP / PixelOS 源码**（文件系统、glibc 工具链及 Linux 内核头文件依赖）。建议采用 **Mac 控台 + Linux 编译机** 协同模式：
> - **当前 Mac**：长期保存官方救砖底包，执行 `adb`、`fastboot`、`fastbootd` 刷机与 logcat 抓包。
> - **Linux 编译机**（本地工作站或按小时租用的云服务器）：
>   - 系统：**Ubuntu 22.04 LTS** 或 **Ubuntu 24.04 LTS**（64 位）
>   - CPU：**≥ 16 核**（推荐 32 核以上，缩短首次全量编译时间）
>   - 内存：**≥ 32 GB RAM + 32 GB Swap**（强烈建议 64 GB RAM，防止 `soong`/`metalava`/`lld` OOM）
>   - 磁盘：**≥ 500 GB NVMe SSD**（PixelOS 14 源码约 150~200 GB，构建输出 `out/` 约 120~180 GB，ccache 预留 50~100 GB）

---

## 2. Phase 0：底包解包与 Blobs / Prebuilt 提取

将工作区的 `images/`（重点是 `super.img`、`boot.img`、`vendor_boot.img`、`dtbo.img`、`vbmeta*.img`）传输到 Linux 编译机工作目录（例如 `~/zijin_dump/`）后执行拆解。

### 2.1 拆解 `super.img` 获取逻辑分区文件
```bash
# 1. 将 sparse 格式 super.img 转为 raw 镜像（约 8.50 GiB）
simg2img images/super.img super_raw.img

# 2. 使用 AOSP lpunpack 解出全部逻辑分区（_a 槽位非空）
mkdir -p partitions
lpunpack super_raw.img partitions/
# 得到：vendor_a.img, odm_a.img, product_a.img, system_a.img, system_ext_a.img, mi_ext_a.img

# 3. 检查文件系统类型（ext4 或 erofs）并解包（以 erofs 为例，ext4 可直接 mount -o loop,ro）
mkdir -p dump/{system,system_ext,product,vendor,odm}
# 若为 erofs，使用 extract.erofs 或 fsck.erofs --extract：
extract.erofs -i partitions/vendor_a.img -o dump/vendor -x
extract.erofs -i partitions/odm_a.img -o dump/odm -x
extract.erofs -i partitions/system_ext_a.img -o dump/system_ext -x
extract.erofs -i partitions/product_a.img -o dump/product -x
extract.erofs -i partitions/system_a.img -o dump/system -x
```

### 2.2 拆解 `boot.img` 与 `vendor_boot.img` 获取 Phase 1 预编译件
```bash
mkdir -p prebuilt/{boot,vendor_boot}
unpack_bootimg --boot_img images/boot.img --out prebuilt/boot
unpack_bootimg --boot_img images/vendor_boot.img --out prebuilt/vendor_boot

# 解压 vendor_ramdisk 以便提取 5.4-gki 启动模块（.ko）
mkdir -p prebuilt/vendor_ramdisk
cd prebuilt/vendor_ramdisk
gzip -dc ../vendor_boot/vendor_ramdisk | cpio -idm
```

### 2.3 Phase 1 必提预编译清单（保持 `5.4.274-qgki-g07a0d7446d58` 严格一致）
- `prebuilt/boot/kernel` -> 放到设备树 `prebuilt/kernel`（确保来自 `boot.img`，不是 `boot-gki.img`）
- `prebuilt/vendor_boot/dtb` -> 放到设备树 `prebuilt/dtb.img`
- `images/dtbo.img` -> 放到设备树 `prebuilt/dtbo.img`（或直接从 `dtbo.img` 拆出第 8 个 `zijin` overlay 备用）
- `prebuilt/vendor_ramdisk/lib/modules/5.4-gki/*.ko` 与 `lib/modules/msm_drm.ko` -> 打包进 `BOARD_VENDOR_RAMDISK_KERNEL_MODULES`
- `dump/vendor/lib/modules/*.ko` -> 打包进 `BOARD_VENDOR_KERNEL_MODULES`（保持内核与所有 `.ko` 来自同一次构建，消除 `vermagic` 校验失败）

---

## 3. Phase 1：最小可行开机点亮（First Boot Bring-up）

### 3.1 同步 PixelOS 14 源码与 `local_manifests`
```bash
mkdir -p ~/pixelos && cd ~/pixelos
repo init -u https://github.com/PixelOS-Fourteen/manifest.git -b fourteen --git-lfs
```
在 `.repo/local_manifests/zijin.xml` 中挂载基础依赖（仓库路径随实际 fork 调整）：
```xml
<?xml version="1.0" encoding="UTF-8"?>
<manifest>
    <!-- 公共设备树与 Xiaomi 硬件接口 -->
    <project path="device/xiaomi/sm8350-common" name="LineageOS/android_device_xiaomi_sm8350-common" remote="github" revision="lineage-21" />
    <project path="hardware/xiaomi" name="LineageOS/android_hardware_xiaomi" remote="github" revision="lineage-21" />

    <!-- 自建 zijin 设备树与本地提取的闭源仓库 -->
    <project path="device/xiaomi/zijin" name="YOUR_GH/android_device_xiaomi_zijin" remote="github" revision="fourteen" />
    <project path="vendor/xiaomi/zijin" name="YOUR_GH/proprietary_vendor_xiaomi_zijin" remote="github" revision="fourteen" />
    <project path="vendor/xiaomi/sm8350-common" name="YOUR_GH/proprietary_vendor_xiaomi_sm8350-common" remote="github" revision="fourteen" />
</manifest>
```
> 同步代码：`repo sync -c -j$(nproc) --force-sync --no-clone-bundle --no-tags`

### 3.2 `BoardConfig.mk` 核心实测基准参数
以下参数严格对应第 1 份文档中从 `OS1.0.12.0.ULPCNXM` 实测获取的数据（最终注意与 `sm8350-common/BoardConfigCommon.mk` 去重，只覆盖 `zijin` 差异项）：

```makefile
DEVICE_PATH := device/xiaomi/zijin

# 继承 SM8350/SM7325 公共配置
include device/xiaomi/sm8350-common/BoardConfigCommon.mk

# 平台与 OTA 校验代号
TARGET_OTA_ASSERT_DEVICE := zijin
TARGET_BOARD_PLATFORM := lahaina

# Boot / Vendor Boot 参数（实测自 OS1.0.12.0.ULPCNXM）
BOARD_BOOT_HEADER_VERSION := 3
BOARD_KERNEL_PAGESIZE := 4096
BOARD_MKBOOTIMG_ARGS += --header_version $(BOARD_BOOT_HEADER_VERSION)
BOARD_KERNEL_BASE := 0x00000000
BOARD_KERNEL_OFFSET := 0x00008000
BOARD_RAMDISK_OFFSET := 0x01000000
BOARD_KERNEL_TAGS_OFFSET := 0x00000100
BOARD_DTB_OFFSET := 0x01f00000

BOARD_KERNEL_CMDLINE := console=ttyMSM0,115200n8 androidboot.hardware=qcom androidboot.console=ttyMSM0 androidboot.memcg=1 lpm_levels.sleep_disabled=1 video=vfb:640x400,bpp=32,memsize=3072000 msm_rtb.filter=0x237 service_locator.enable=1 androidboot.usbcontroller=a600000.dwc3 swiotlb=0 loop.max_part=7 cgroup.memory=nokmem,nosocket pcie_ports=compat iptable_raw.raw_before_defrag=1 ip6table_raw.raw_before_defrag=1
# Phase 1 先置 Permissive 跑通开机，Phase 3 移除
BOARD_KERNEL_CMDLINE += androidboot.selinux=permissive

# 分区大小（严格匹配 partition.xml & super.img LP 元数据）
BOARD_BOOTIMAGE_PARTITION_SIZE := 201326592
BOARD_VENDOR_BOOTIMAGE_PARTITION_SIZE := 100663296
BOARD_DTBOIMG_PARTITION_SIZE := 25165824

BOARD_SUPER_PARTITION_SIZE := 9126805504
BOARD_QTI_DYNAMIC_PARTITIONS_PARTITION_LIST := system system_ext product vendor odm
BOARD_QTI_DYNAMIC_PARTITIONS_SIZE := 9073118412

# Phase 1 Prebuilt 内核路径（Phase 2 切入源码编译后移除）
TARGET_PREBUILT_KERNEL := $(DEVICE_PATH)/prebuilt/kernel
TARGET_PREBUILT_DTB := $(DEVICE_PATH)/prebuilt/dtb.img
BOARD_PREBUILT_DTBOIMAGE := $(DEVICE_PATH)/prebuilt/dtbo.img

# Recovery-in-Boot & fstab
TARGET_NO_RECOVERY := true
BOARD_USES_RECOVERY_AS_BOOT := true
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/rootdir/etc/fstab.qcom
```

### 3.3 `fstab.qcom` 与 `proprietary-files.txt` 关键改造
1. **清理 `fstab.qcom`**：
   - 以解包出来的 `fstab.default` 为基础，**彻底删除** `mi_ext` 分区挂载以及所有 `/product/pangu/...`、`overlay` 挂载条目。
   - **完整保留** `/data` 的 `f2fs` + `inlinecrypt_optimized+wrappedkey_v0` + `metadata_encryption=aes-256-xts:wrappedkey_v0` 参数（确保首次刷机与 Recovery 解密正常）。
   - 如果 PixelOS 构建关闭 AVB 校验或暂不签名，确认测试阶段 `vbmeta` 配置匹配。
2. **梳理 `proprietary-files.txt`**：
   - 使用 `sm8350-common/extract-files.sh` 从 `dump/` 提取公共 blobs，再用 `device/xiaomi/zijin/extract-files.sh` 提取 `zijin` 专属 blobs（参考 `Miku_device_xiaomi_zijin` 与 `lisa` 列表增补，特别是 Goodix 指纹库、Awinic 音频/马达固件、`k9e` 触控固件、Camera 传感器库 `libcamx*` / `com.xiaomi.sensor*`）。

### 3.4 首次编译与刷机验证流程
```bash
# 编译 PixelOS 14（在 Linux 构建目录）
source build/envsetup.sh
lunch pixelos_zijin-userdebug
mka bacon -j$(nproc)
```
首次刷入测试包（在已解锁 BL 的手机上通过 Mac 执行）：
```bash
# 1. 进入 fastboot
adb reboot bootloader

# 2. 禁用 AVB 校验（使用官方提取的 vbmeta.img）并刷入启动镜像
fastboot --disable-verity --disable-verification flash vbmeta vbmeta.img
fastboot --disable-verity --disable-verification flash vbmeta_system vbmeta_system.img
fastboot flash dtbo dtbo.img
fastboot flash vendor_boot vendor_boot.img
fastboot flash boot boot.img

# 3. 重启进入 Recovery（PixelOS/Lineage Recovery）
fastboot reboot recovery

# 4. 在 Recovery 中选择 Factory Reset -> Format data / factory reset
# 5. 选择 Apply update -> Apply from ADB，然后电脑执行：
adb sideload PixelOS_zijin-*.zip
```

### 3.5 卡 Logo / 无限重启排错指南
- **进不了 Recovery**：优先检查 `vendor_boot` 中的 `msm_drm.ko` 与 `5.4-gki/*.ko` 是否已正确打包并加载（`modules.load`），其次检查 `fstab.qcom` 是否误留了 `mi_ext` 或挂载失败导致 `init` 退出。
- **能进 Recovery 但系统卡开机动画**：
  - 连接电脑查看是否已有 `adb logcat` 输出；若 `adbd` 已起，重点过滤 `E AndroidRuntime`、`E Zygote`、`ServiceManager`、`hwservicemanager` 缺失的 HAL 或 `.so`。
  - 若还没起 `adbd` 就重启回 Recovery/Fastboot：在 Recovery 的 ADB Shell 中抓取内核崩溃日志：
    ```bash
    adb shell cat /sys/fs/pstore/console-ramoops-0 > ramoops.log
    adb shell cat /sys/fs/pstore/dmesg-ramoops-0 > dmesg_ramoops.log
    ```

---

## 4. Phase 2：开源内核编译与核心硬件逐项修复

系统以 Prebuilt Kernel 稳定点亮并确认用户空间基本可用后，即可切入 **开源内核编译 + 外设修复**。

### 4.1 开源内核融合路线
1. 以 `LineageOS/android_kernel_xiaomi_sm8350`（`lineage-21`）为基础仓库。
2. 对比并合入 `MiCode/Xiaomi_Kernel_OpenSource`（`zijin-s-oss`）与 `MiCode/kernel_devicetree`（`zijin-s-oss`）中针对 **`zijin` / `k9e`** 的专属修改：
   - 面板 DTSI（`k9e_42_02_0a` / `k9e_35_02_0b`）及小米 `mi_disp`（LHBM/HBM/DC 调光/FOD 事件节点）
   - `xiaomi_k9e_touch` 触控驱动（Goodix + Synaptics）与 `xiaomi-touch`
   - `aw882xx` SmartPA 与 `aw8622x` / `aw8624` 线性马达驱动
   - `goodix` 屏下指纹相关驱动/pinctrl
3. 编写 `zijin_defconfig`（基于 `vendor/lahaina-qgki_defconfig` + `vendor/xiaomi/zijin.config`）在 `BoardConfig.mk` 中启用源码构建，同时删除 Phase 1 的 `TARGET_PREBUILT_*` 声明。

### 4.2 核心子系统修复优先级与排查点

| 优先级 | 子系统 | 修复重点与常见坑位 |
| :---: | :--- | :--- |
| **P0** | **显示与刷新率** | 确认 60/90/120Hz 切换顺滑、曲面屏边缘误触抑制（`xiaomi-touch`）、自动亮度曲线、`overlay` 中的挖孔位置与状态栏高度对齐、AOD 息屏显示不偏色/不闪烁 |
| **P0** | **屏下光学指纹 (UDFPS)** | 最关键差异点！需在 `sm8350-common` 框架下正确配置 `zijin` 的传感器坐标（X/Y/Radius）、`UdfpsHandler` 调用 `mi_disp` 触发 LHBM 白/绿光斑，验证亮屏解锁与息屏（AOD）指纹触发 |
| **P1** | **基带、Wi-Fi、蓝牙、GPS、NFC** | 验证双卡 5G/4G、VoLTE/VoNR、热点、蓝牙 A2DP/AAC/LHDC 与通话 SCO、NXP NFC 读卡与公交卡模拟 |
| **P1** | **音频与线性马达** | 核对 `mixer_paths_yupikidp.xml`（不同平台可能对应 `mixer_paths_idp.xml`）与 `aw882xx` SmartPA 校准文件；确保双扬声器、听筒、通话录音及多麦克风降噪正常；适配 Awinic `aw8622x` 振动器 AIDL HAL 效果波形 |
| **P2** | **相机与红外** | 先以第三方 **GCam（LMC/AGC 等 SM7325 适用版）** 测通后置 64MP/8MP/2MP 及前置 32MP AF 自动对焦；若追求原厂画质与前置美颜/双摄切换，再移植 `MiuiCamera` 并匹配对应的权限/SELinux 规则；验证 `ir-spi` 红外遥控 |
| **P2** | **充电与温控** | 验证 55W 快充握手（锁屏充电功率/电流显示）、电池健康与温度策略（`thermal-engine` / `mi_thermald`） |

---

## 5. Phase 3：SELinux Enforcing、安全校验与稳定发布

### 5.1 收敛 SELinux 策略
1. 先在 Permissive 模式下完整遍历一次所有硬件场景（开关机、解锁、指纹录入/识别、拍照录像、蓝牙通话、NFC、充电）。
2. 收集全部 `avc: denied` 日志并过滤：
   ```bash
   adb shell dmesg | grep "avc: denied" > avc.txt
   # 使用 AOSP 工具生成规则参考，再人工精简合并到 device/xiaomi/zijin/sepolicy/vendor/
   audit2allow -i avc.txt
   ```
3. 从 `BoardConfig.mk` 中**移除** `androidboot.selinux=permissive`，全量编译测试 Enforcing 状态下所有功能无异常。

### 5.2 PixelOS 签名发布与 Play Integrity
- 使用自定义私钥通过 `sign_target_files_apks` 对 `target-files` 签名并生成可发布卡刷包（`ota_from_target_files`），避免使用开源 test-keys 触发安全检测。
- 核对 PixelOS 内置 PIF（Play Integrity Fix）或 Spoof 机制所需参数配置，确保基础认证（`MEETS_BASIC_INTEGRITY` / `MEETS_DEVICE_INTEGRITY`）正常。

### 5.3 救砖与回退预案（红线提示）
- **保留当前完整官方底包**：`/Users/ikun/Desktop/zijin_images_OS1.0.12.0.ULPCNXM_14.0` 是最可靠的救砖底牌。
- 遇到无法启动时，在 Fastboot 下运行 `flash_all_except_storage.sh`（保数据）或 `flash_all.sh`（全清）即可回退官方 HyperOS 1.0。
- **绝对禁止运行 `flash_all_lock.sh`**：在刷入任何非官方签名镜像或修改过分区的状态下回锁 Bootloader 会直接变砖（触发 `The system has been destroyed` 且无法进 Fastboot）。
- 建议在首次折腾前通过 root 或 TWRP **完整备份 `persist`、`modemst1`、`modemst2`、`fsg`** 到电脑。

---

## 6. 最终稳定版验收 Checklist

- [ ] **基础启动**：Enforcing 模式正常开机、双槽位 A/B 切换与 Recovery OTA 升级正常
- [ ] **存储与加密**：`f2fs` + wrappedkey 正常挂载，Recovery 能解密 `/data`
- [ ] **屏幕与触控**：60/90/120Hz、自动亮度、防误触、DC/类 DC（若支持）、AOD 息屏显示正常
- [ ] **生物识别**：亮屏与息屏状态下 Goodix 屏下光学指纹录入与识别率正常
- [ ] **移动通信**：双卡 5G/4G、VoLTE 通话、短信、移动数据、热点正常
- [ ] **无线连接**：Wi-Fi 6、蓝牙音频与通话、GPS 定位、NFC 刷卡正常
- [ ] **音频与马达**：双扬声器外放、听筒、麦克风降噪、Awinic 振动反馈清脆正常
- [ ] **相机与红外**：后置三摄切换与录像（含 EIS）、前置 32MP AF、红外遥控正常
- [ ] **电池与续航**：快充正常、待机功耗无异常唤醒（Deep Sleep 正常）
- [ ] **安全与签名**：`user` / `userdebug` 签名构建，SELinux `Enforcing` 无关键功能 denial
