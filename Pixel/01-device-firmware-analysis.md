# 01. 本地底包与硬件 BOM 实测分析（`OS1.0.12.0.ULPCNXM`）

本文档所有字段、大小与硬件信息均直接实测自工作区固件包：
`/Users/ikun/Desktop/zijin_images_OS1.0.12.0.ULPCNXM_14.0`

---

## 1. 底包基本信息

| 项目 | 实测值 | 数据来源 |
| :--- | :--- | :--- |
| **设备代号 (`device`)** | `zijin` | `misc.txt` / `flash_all.sh` |
| **内部工程代号** | `k9e` | `images/dtbo.img`（Entry #8） |
| **MIUI/HyperOS 版本 (`mi_os_build_version`)** | `OS1.0.12.0.ULPCNXM` | `misc.txt` |
| **内部构建号 (`build_number`)** | `V816.0.12.0.ULPCNXM` | `misc.txt` |
| **自定义构建号 (`custom_bulid_number`)** | `zijin.cn.1.1.0080` | `misc.txt` |
| **用户数据版本 (`userdata_version`)** | `20250212.0000.00` | `misc.txt` |
| **防回滚版本 (ARB)** | `1` | `images/anti_version.txt` |
| **固件内标识指纹** | `Xiaomi/zijin/zijin:13/RKQ1.211001.001/V816.0.12.0.ULPCNXM:user/release-keys` | `images/dtbo.img` |
| **Boot Header OS 版本 / 安全补丁** | `os_version=13.0.0` / `security_patch=2025-01` | `images/boot.img` Header |

> [!WARNING]
> **代号与版本注意**：
> 1. **切勿混淆 `zijin` 与 `zizhan`**：`zijin` 是小米 Civi 1S（骁龙 778G+ / SM7325 / `k9e`），而 `zizhan` 才是小米 MIX Fold 2（SM8475）。搜索 LineageOS 或 GitHub 资料时，部分外部文章会将二者混写，必须核对 SoC（SM7325 / `yupik`）与项目代号（`k9e`）。
> 2. **Header 版本字段现象**：虽然该包是 Android 14（HyperOS 1.0），但小米在 `boot.img` Header 与 DTBO 构建指纹字符串中沿用了 `13.0.0` / `13/RKQ1.211001.001` 基线字段，编写 `BoardConfig.mk` 时应以实测的 Boot Header 值为准。

---

## 2. UFS 分区表与 Virtual A/B 架构分析

数据来源：`images/partition.xml`、`flash_all.sh`、`images/super.img`。

### 2.1 UFS 物理 LUN 结构
- **扇区大小**：`4096` bytes（4K UFS）。
- **物理 LUN 分布**：
  - `LUN 0`：主用户与系统存储（`persist`、`misc`、`cust`、`super`、`vbmeta_system_a/b`、`metadata`、`rescue`、`userdata` 等）
  - `LUN 1` / `LUN 2`：Boot LUN A / Boot LUN B（`xbl_a/b`、`xbl_config_a/b`）
  - `LUN 3`：OTP LUN（`cdt`、`ddr`）
  - `LUN 4`：受保护只读与 A/B 固件 LUN（`aop`、`tz`、`hyp`、`modem`、`bluetooth`、`abl`、`dsp`、`keymaster`、`boot`、`devcfg`、`qupfw`、`vbmeta`、`dtbo`、`uefisecapp`、`imagefv`、`shrm`、`multiimgoem`、`cpucp`、`featenabler`、`vendor_boot` 等）
  - `LUN 5`：基带 EFS 读写 LUN（`modemst1`、`modemst2`、`fsg`、`fsc`）

### 2.2 无独立 Recovery 分区（A/B Recovery-in-Boot）
在 `images/partition.xml` 中，`recovery_a` 与 `recovery_b` 已被注释停用：
- 设备采用 **A/B 动态分区 + Boot Header v3** 架构。
- Recovery 位于 **`boot.img` 的 ramdisk** 中（与 `vendor_boot.img` 的 `first_stage_ramdisk` 协同启动）。
- 适配 PixelOS / LineageOS 时，必须启用 `BOARD_USES_RECOVERY_AS_BOOT := true`（或由 `sm8350-common` 统一定义）并确保 `TARGET_NO_RECOVERY := true` 与 `BOARD_MOVE_RECOVERY_RESOURCES_TO_VENDOR_BOOT` / ramdisk 逻辑匹配当前分支规范。

### 2.3 关键物理分区大小实测表

| 分区名 | 位置 / 属性 | `size_in_kb` | 精确字节数 (Bytes) | 说明 |
| :--- | :--- | ---: | ---: | :--- |
| `boot_a` / `boot_b` | LUN 4 (A/B) | `196608` | `201326592` (192 MiB) | 内核 + Recovery ramdisk |
| `vendor_boot_a` / `vendor_boot_b` | LUN 4 (A/B) | `98304` | `100663296` (96 MiB) | `first_stage_ramdisk` + 内核模块 + DTB |
| `dtbo_a` / `dtbo_b` | LUN 4 (A/B) | `24576` | `25165824` (24 MiB) | 当前 `dtbo.img` 大小 `10943780` bytes，含 37 个 entry |
| `vbmeta_a` / `vbmeta_b` | LUN 4 (A/B) | `128` | `131072` (128 KiB) | AVB 主校验元数据 |
| `vbmeta_system_a` / `vbmeta_system_b` | LUN 0 (A/B) | `128` | `131072` (128 KiB) | AVB system/product/system_ext 校验 |
| `metadata` | LUN 0 | `16384` | `16777216` (16 MiB) | 存放元数据加密密钥与动态分区快照状态 |
| `persist` / `persistbak` | LUN 0 | `65536` | `67108864` (64 MiB) | 传感器/指纹/Wi-Fi/相机校准数据，**严禁清空或覆盖** |
| `super` | LUN 0 | `8912896` | `9126805504` (8.50 GiB) | 动态分区容器（稀疏镜像 6.6 GB，135 chunks） |
| `cust` | LUN 0 | `2097152` | `2147483648` (2.00 GiB) | 小米定制分区（ROM 不使用） |

### 2.4 `super.img` 内部逻辑分区布局（LP Metadata v10.2）
直接解析 `images/super.img` 头部的 `LpGeometry` 与 `LpMetadataHeader`（`v10.2`，`header_size=256`，`metadata_max_size=65536`，`slot_count=3`，`logical_block_size=4096`）：

- **动态分区组（Groups）**：
  - `qti_dynamic_partitions_a`：`max_size = 9073118412` bytes（`8652.80 MiB`）
  - `qti_dynamic_partitions_b`：`max_size = 9073118412` bytes（`8652.80 MiB`）
- **逻辑分区实测大小（12 个分区）**：

| 逻辑分区 | 所属 Group | 实测占用 (Bytes) | 实测占用 (MiB) |
| :--- | :--- | ---: | ---: |
| `system_a` | `qti_dynamic_partitions_a` | `701919232` | `669.4 MiB` |
| `system_ext_a` | `qti_dynamic_partitions_a` | `566910976` | `540.6 MiB` |
| `product_a` | `qti_dynamic_partitions_a` | `4148568064` | `3956.4 MiB` |
| `vendor_a` | `qti_dynamic_partitions_a` | `1723322368` | `1643.5 MiB` |
| `odm_a` | `qti_dynamic_partitions_a` | `17698816` | `16.9 MiB` |
| `mi_ext_a` | `qti_dynamic_partitions_a` | `163840` | `0.2 MiB` |
| `*_b`（6 个 B 槽位） | `qti_dynamic_partitions_b` | `0` | `0.0 MiB` |

> [!NOTE]
> `qti_dynamic_partitions` 单槽位可用上限为 `8652.80 MiB`（约 `8.45 GiB`），而 HyperOS 官方 `system+system_ext+product+vendor+odm+mi_ext` 合计约 `6.83 GiB`。编译带完整 GApps 的 **PixelOS 14** 空间非常充裕。

---

## 3. 启动镜像与内核架构实测

### 3.1 `boot.img` 与 `boot-gki.img` 对比

| 属性 | `images/boot.img`（`flash_all.sh` 默认刷入） | `images/boot-gki.img` |
| :--- | :--- | :--- |
| **镜像总大小** | `192 MiB`（`201326592` bytes） | `96 MiB`（`100663296` bytes） |
| **Header 版本 / 大小** | `header_version = 3` / `header_size = 1580` | `header_version = 3` / `header_size = 1580` |
| **Kernel 大小** | `51,450,368` bytes（未压缩 ARM64 PE Image `4d5a...`） | `29,604,352` bytes（未压缩 ARM64 PE Image `4d5a...`） |
| **Ramdisk 大小** | `18,793,987` bytes | `18,794,742` bytes |
| **Kernel Banner** | `Linux version 5.4.274-qgki-g07a0d7446d58` | `Linux version 5.4.274-g07a0d7446d58` |
| **工具链** | `Android (6877366 based on r383902b1) clang version 11.0.2` | 同左 |
| **Header OS / Patch** | `13.0.0` / `2025-01` | `13.0.0` / `2025-01` |
| **Boot Cmdline** | 空（由 `vendor_boot.img` 统一提供） | 空 |

> [!IMPORTANT]
> 官方线刷脚本 `flash_all.sh` 刷入的是 **`boot.img`（`5.4.274-qgki-g07a0d7446d58`）**。第一阶段采用 Prebuilt Kernel 时，必须从 **`boot.img`**（而非 `boot-gki.img`）提取内核，否则与 `vendor_boot.img` / `vendor/lib/modules` 内核模块的符号或 `vermagic` 存在不匹配风险。

### 3.2 `vendor_boot.img` 实测参数
- **Header 版本**：`header_version = 3`（`header_size = 2112`，`page_size = 4096`）
- **基址参数**：
  - `kernel_addr = 0x00008000`
  - `ramdisk_addr = 0x01000000`
  - `tags_addr = 0x00000100`
  - `dtb_addr = 0x0000000001f00000`
- **载荷大小**：
  - `vendor_ramdisk_size = 1,865,625` bytes（`gzip` 压缩 cpio）
  - `dtb_size = 4,223,378` bytes（约 4.03 MiB；镜像目录中另附带一份 `images/dtb.img`，大小 4.0M）
- **完整 `cmdline`**：
  ```text
  console=ttyMSM0,115200n8 androidboot.hardware=qcom androidboot.console=ttyMSM0 androidboot.memcg=1 lpm_levels.sleep_disabled=1 video=vfb:640x400,bpp=32,memsize=3072000 msm_rtb.filter=0x237 service_locator.enable=1 androidboot.usbcontroller=a600000.dwc3 swiotlb=0 loop.max_part=7 cgroup.memory=nokmem,nosocket pcie_ports=compat loop.max_part=7 iptable_raw.raw_before_defrag=1 ip6table_raw.raw_before_defrag=1 buildvariant=user
  ```

### 3.3 `vendor_boot` Ramdisk 内核模块（DLKM）清单
解压 `vendor_boot.img` 的 `vendor_ramdisk` 后，内部包含启动阶段必须的驱动模块：
- **`first_stage_ramdisk/`**：`fstab.default`、`fstab.emmc`
- **`lib/modules/msm_drm.ko`**：高通显示驱动作为动态模块在第一阶段加载（非常关键：缺失或不匹配会导致开机黑屏/无显示）
- **`lib/modules/5.4-gki/`（核心启动模块，共 44 个 `.ko` 及 `modules.*` 索引）**：
  - 平台时钟与引脚：`clk-dummy.ko`、`clk-qcom.ko`、`clk-rpmh.ko`、`gcc-lahaina.ko`、`gcc-shima.ko`、`gcc-yupik.ko`、`pinctrl-msm.ko`、`pinctrl-lahaina.ko`、`pinctrl-shima.ko`、`pinctrl-yupik.ko`
  - 总线、电源与安全：`cmd-db.ko`、`qcom_rpmh.ko`、`rpmh-regulator.ko`、`rpmhpd.ko`、`stub-regulator.ko`、`icc-bcm-voter.ko`、`icc-rpmh.ko`、`qnoc-lahaina.ko`、`qnoc-shima.ko`、`qnoc-yupik.ko`、`qnoc-qos.ko`、`_qcom_scm.ko`、`secure_buffer.ko`、`qcom-pdc.ko`、`qcom-arm-smmu-mod.ko`、`qpnp-power-on.ko`、`msm-poweroff.ko`、`refgen.ko`、`proxy-consumer.ko`、`memory_dump_v2.ko`、`iommu-logger.ko`
  - 存储与内联加密：`phy-qcom-ufs.ko`、`phy-qcom-ufs-qmp-v4-lahaina.ko`、`phy-qcom-ufs-qmp-v4-yupik.ko`、`phy-qcom-ufs-qrbtc-sdm845.ko`、`ufs-qcom.ko`、`ufshcd-crypto-qti.ko`、`cqhci.ko`、`cqhci-crypto.ko`、`cqhci-crypto-qti.ko`、`crypto-qti-common.ko`、`crypto-qti-hwkm.ko`、`hwkm.ko`、`sdhci-msm.ko`
  - 生物识别前端：`qbt_handler.ko`

---

## 4. `fstab.default` 挂载与加密策略分析

实测提取自 `vendor_boot.img` 内 `first_stage_ramdisk/fstab.default`：

1. **逻辑分区与文件系统**：
   - `system`、`system_ext`、`product`、`vendor`、`odm` 均同时列出了 `ext4` 和 `erofs` 两条挂载规则（带有 `slotselect`、`logical`、`first_stage_mount`、`avb`）。
   - PixelOS 14 建议优先沿用或与 `sm8350-common` 对齐的文件系统格式（若使用 `erofs` 可进一步压缩体积，或 `ext4` 方便调试）。
2. **`/data` 加密参数（移植与 Recovery 解密必须完全保留）**：
   - 文件系统：`f2fs`
   - 关键 flags：`inlinecrypt`、`fileencryption=aes-256-xts:aes-256-cts:v2+inlinecrypt_optimized+wrappedkey_v0`
   - 元数据加密：`keydirectory=/metadata/vold/metadata_encryption,metadata_encryption=aes-256-xts:wrappedkey_v0`
   - 硬件路径：`sysfs_path=/sys/devices/platform/soc/1d84000.ufshc`、`reservedsize=128M`、`checkpoint=fs`
3. **HyperOS 专属项（在 PixelOS 中必须清理）**：
   - `mi_ext` 分区绑定挂载（`/mnt/vendor/mi_ext` -> `/mi_ext`）
   - 14 条 `/product/pangu/...` 与 `/mnt/vendor/mi_ext/...` 的 `overlay` 挂载规则（如 `/product/overlay`、`/system/app`、`/system/priv-app`、`/system/framework` 等）——如果不移除，AOSP 系统将无法正常叠加资源甚至卡死在 `first_stage_mount`。

---

## 5. `zijin`（`k9e`）真实硬件 BOM 清单

通过扫描 `images/dtbo.img` 中属于 `zijin` 的 DTBO 节点（**Entry #8**，`size=254073` bytes，标识 `zijin based Qualcomm Technologies, Inc. SM7325` / `qcom,yupik-idp`）并结合官方硬件参数确认：

| 子系统 | 硬件组件 / 驱动标识 | 适配关键特征 |
| :--- | :--- | :--- |
| **SoC / 平台** | 高通 SM7325-AE（骁龙 778G+），DT `qcom,yupik-idp` | 属于 `lahaina`/`yupik` 家族，可复用 `sm8350-common` 框架 |
| **显示面板 (双供)** | `qcom,mdss_dsi_k9e_42_02_0a_dsc_cmd`<br>`qcom,mdss_dsi_k9e_35_02_0b_dsc_cmd` | OLED 曲面屏，Command 模式 + DSC，60/90/120Hz 刷新率；支持小米 `mi_disp`、`mi,mdss-dsi-hbm-fod-on-command` 及 Local HBM（1000nit / 110nit / 500nit 绿光模式） |
| **触控 IC (双供)** | `xiaomi,k9e-spi` / `xiaomi_k9e_touch`<br>Goodix（`goodix_firmware_k9e.bin` / `goodix_cfg_group_k9e.bin`）+ Synaptics TCM | SPI 接口双供，支持 `xiaomi-touch` 通用触控节点 |
| **指纹识别** | `goodix,fingerprint`（`fingerprint_goodix`） | **屏下光学指纹（UDFPS）**，依赖 `mi_disp` LHBM/HBM 联动发光与触摸 FOD 区域上报 |
| **音频系统** | `lahaina-yupikidp-snd-card`（`yupik_snd`）、`wcd937x`/`wcd938x` Codec + Awinic `aw882xx_smartpa` | 需重点核对 SmartPA（`aw882xx`）校准固件与 `mixer_paths` XML |
| **线性马达** | `awinic,awinic_haptic`（`aw8622x` / `aw8624` 参数节点） | **艾为（Awinic）振动芯片**，非高通 SWR 线性马达，需独立 Vibrator AIDL HAL 与固件 |
| **红外 / NFC** | 红外：`ir-spi`；NFC：`nfc_irq`（NXP 方案） | 常规小米 SM8350/SM7325 方案 |
| **相机模组** | 后置三摄：64MP 主摄 + 8MP 超广角 + 2MP 微距<br>前置单摄：32MP **带 AF 自动对焦** | 前置 AF 与高通 CameraX/AUX 摄像头 ID 需重点测试，初期先用 GCam 验证 |
| **存储与充电** | UFS (`1d84000.ufshc`)、SMB5 / 小米快充架构（55W） | 快充协议与温度控制依赖 `vendor` 充电服务与 thermal config |
