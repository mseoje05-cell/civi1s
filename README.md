# Xiaomi Civi 1S (`zijin`) · PixelOS 14

## 完整线刷包

2026 年 12 月 6 日 `zijin` Fastboot 包。

[下载分卷与校验文件](artifacts/) · [刷入流程](Pixel/FLASH-FASTBOOT.md)

面向小米 Civi 1S（`zijin` / `k9e`）的 PixelOS 14 QPR3 适配。当前实机基线使用 `OS1.0.12.0.ULPCNXM` 的 `5.4.274-qgki-g07a0d7446d58` 预编译内核、DTB、DTBO 和设备专属驱动。构建目标为 `aosp_zijin-ap2a-userdebug`。

## 源码分支

| 分支 | 路径 | 12 月 6 日实机基线 |
| --- | --- | --- |
| `device-zijin` | `device/xiaomi/zijin` | `530d8e4` · Wi-Fi、Goodix、挖孔、Enforcing |
| `device-sm8350-common` | `device/xiaomi/sm8350-common` | `35be75c` · 启动、屏下指纹、SELinux 策略 |
| `kernel-zijin` | `device/xiaomi/zijin-kernel` | `dec45d9` · 原厂内核、DTB、DTBO、启动模块 |
| `vendor-sm8350-common` | `vendor/xiaomi/sm8350-common` | `6e37810` · 8 个与 CAF 显示栈匹配的库 |
| `vendor-zijin` | `vendor/xiaomi/zijin` | `14af1f8` · 专属驱动和构建兼容修复 |

`main` 保存构建清单、四个上游补丁和工程说明。清单固定上述分支的实机提交，以及需要兼容补丁的上游基准。早期方案、底包拆解及设备树报告见 [调研文档索引](Pixel/README.md)。

## 构建

在 Linux 构建机使用 `repo`、Git LFS 和 Android 14 编译环境。实机构建使用 `PixelOS-AOSP/manifest` 的 `fourteen` 分支，基准提交为 `b70d7fa25ea05d37bb2b2d8c6011da6451e72a6a`。

```bash
git clone https://github.com/mseoje05-cell/civi1s.git
zijin_repo=$(realpath civi1s)
mkdir pixelos
cd pixelos
repo init -u https://github.com/PixelOS-AOSP/manifest.git -b fourteen --git-lfs
mkdir -p .repo/local_manifests
cp "$zijin_repo/local_manifests/zijin.xml" .repo/local_manifests/
repo sync -c -j8
```

已有构建树如果手动克隆过设备树、内核或另有 `hardware_xiaomi.xml`，先盘点路径和本地改动。上面的同步步骤适用于新目录，既有树可继续使用原检出和构建缓存。

首次构建前，把四个补丁应用到下面各自的 Git 项目。已应用的补丁可以用同一命令加 `--reverse --check` 确认。

```bash
git -C hardware/xiaomi apply "$zijin_repo/patches/hardware-xiaomi-megvii.patch"
git -C vendor/qcom/opensource/libfmjni apply "$zijin_repo/patches/libfmjni-qpr3.patch"
git -C packages/modules/IntentResolver apply "$zijin_repo/patches/intentresolver-qpr3.patch"
git -C packages/services/Telephony apply "$zijin_repo/patches/telephony-qpr3.patch"
```

| 补丁 | 上游基准 | 用途 |
| --- | --- | --- |
| `hardware-xiaomi-megvii.patch` | `dc4e80cf899eea53fde64fac3cfb91300c58b164` | 隔离 Megvii 的 Soong 模块命名空间 |
| `libfmjni-qpr3.patch` | `055b0bed7a5f8822fc7c4658fff44c886177cb9b` | 去掉当前清单里缺失的 FMRadio defaults |
| `intentresolver-qpr3.patch` | `dddee4f69af488d667fc138553e74cb5088a0c3c` | 适配 QPR3 Framework 的三参数接口 |
| `telephony-qpr3.patch` | `b17668b134791341fd8d564f9f2943b6a5c585c7` | 用当前 Framework 的 UID 接口保留对 shell 的限制 |

```bash
export OUT_DIR=/mnt/ssd/out
export CCACHE_DIR=/mnt/ssd/ccache
source build/envsetup.sh
breakfast zijin userdebug
export INLINE_KERNEL_BUILDING=true
mka bacon -j16
```

`INLINE_KERNEL_BUILDING=true` 放在 `breakfast` 之后。高通原生模块需要从 `kernel/xiaomi/sm8350` 导出头文件，ROM 的启动内核仍取自 `device/xiaomi/zijin-kernel`。如已配置 `ccache`，保留缓存和 `OUT_DIR` 供后续增量构建。

## 实机和产物状态

| 项目 | 2026 年 12 月 6 日的验证结果 |
| --- | --- |
| 启动 | B 槽进系统。早期 `vendor_boot` 混入另一套 GKI 模块，后收敛为 6 个 QGKI 显示和触控模块。补齐 `vendor` 缺失库后首次开机成功。 |
| Wi-Fi | 修复 WCN6750 配置路径后实机可用。国内联网状态图标通过本机 Captive Portal 地址调整恢复。 |
| 指纹和显示 | 实机通过指纹录入。修复 Goodix 加载名、触控联动和 Local HBM，并更新 CAF 显示库。一次 Enforcing 采样中 `sde_err` 和 `sdm_err22` 均为 0。挖孔周围的方形遮挡已修。 |
| SELinux 和加密 | 实机报告 `getenforce = Enforcing`、`ro.crypto.state = encrypted`。相机全模式、通话和多轮重启解锁仍需专门跑一遍。 |
| Magisk | 原机单独修补并刷入 Magisk 31.1 `boot_b`。之后只更新 `vendor_b`、`odm_b` 和 `vendor_boot_b`，日志确认 Root 保留。 |

- 早期整包 `PixelOS_zijin-14.0-20261205-1851.zip` 的 Mac 下载件为 2.1 GiB，SHA-256 为 `f0aeb262dda9207bb26425942a789641cab228ea4a428047779e20f61844d8d9`。后续实机是按分区增量更新的，覆盖了上表中的 Wi-Fi、显示、指纹和 Enforcing 改动。
- Mac 的 `Pixel/out/` 留存这轮的 `vendor.img`、`odm.img` 和 `vendor_boot.img`。`Pixel/out/backup_permissive/` 中保存切换前的 `vendor_boot.img` 和 `vendor.img`，原始及 Magisk 修补的 `boot.img` 分开保存。
- 改 vendor 配置或驱动时可以编 `mka vendorimage`。改 ODM 或启动 ramdisk 时，按实际改动一起生成 `odmimage` 和 `vendorbootimage`。发布整包时保留对应的 `target-files.zip`，供后续生成基于该版本的增量 OTA。
- 刷机前确认目标是 `zijin`，核对当前槽位、镜像来源和 SHA-256。此开发版需要保持 Bootloader 解锁。首次侧载后，旧 OTA 仍可能覆盖修好的启动镜像，使用同一版本的 OTA 和配套启动镜像。
