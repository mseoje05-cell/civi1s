# Xiaomi Civi 1S (`zijin`) · PixelOS 14 完整线刷流程

适用机型为 **小米 Civi 1S（`zijin` / `k9e`）**。包内包含 Android 启动镜像和完整的动态系统分区镜像，基于 PixelOS 14 QPR3。源码包含 Wi-Fi、Goodix 屏下指纹、显示合成、前摄挖孔和原生 SELinux Enforcing 修复。构建使用 HyperOS `OS1.0.12.0.ULPCNXM` 的 `5.4.274-qgki` 预编译内核和相应驱动。

本包沿用已编译的系统分区，加入实机验证过的新版 `vendor`、`odm` 和 `vendor_boot`，并按该组合重新生成 `vbmeta`。对应源码版本见 [构建说明](../README.md)。

## 1. 刷机前

- 确认 Bootloader 已解锁，并保持解锁。此前置固件按 `OS1.0.12.0.ULPCNXM` 验证。基带、ABL 等底层固件沿用手机现有版本。底包不确定时，先准备同机型的小米官方线刷包。
- 备份资料。下面的 `-w` 会清除手机数据和加密元数据。已安装的 Magisk 也会随本包刷入原始 ROM `boot.img` 而移除。
- 安装 [Google Android SDK Platform-Tools](https://developer.android.com/tools/releases/platform-tools)，使用可靠的数据线直连电脑。保证电脑有足够空间同时存放分卷和合成后的 ZIP。

## 2. 下载与校验

从 GitHub [线刷包目录](https://github.com/mseoje05-cell/civi1s/tree/fastboot-20261206/artifacts) 下载所有 `PixelOS-14-zijin-fastboot-20261206.zip.part-*`，以及 `SHA256SUMS.parts` 和 `SHA256SUMS`。分卷通过 Git LFS 存储。也可以在已经安装 Git LFS 的电脑上用以下命令下载同一个分支。

```bash
git clone --depth 1 --single-branch --branch fastboot-20261206 https://github.com/mseoje05-cell/civi1s.git civi1s-fastboot
cd civi1s-fastboot/artifacts
```

Mac 或 Linux 在下载目录执行以下命令。Linux 可将 `shasum -a 256` 替换为 `sha256sum`。

```bash
shasum -a 256 -c SHA256SUMS.parts &&
  cat PixelOS-14-zijin-fastboot-20261206.zip.part-* > PixelOS-14-zijin-fastboot-20261206.zip &&
  shasum -a 256 -c SHA256SUMS
```

每个校验项都应显示 `OK`。最终 ZIP 直接交给 `fastboot update`，保留原有文件结构。

## 3. 清洁安装

关机后按住 **音量减 + 电源** 进小米 Fastboot 界面，再连接电脑。确认一次只连接一台待刷设备。

```bash
fastboot devices
fastboot getvar product
```

`fastboot devices` 应识别到设备，且 `product` 必须是 `zijin`。确认备份完成后执行。

```bash
fastboot -w update PixelOS-14-zijin-fastboot-20261206.zip
```

Platform-Tools 会按包内清单依次刷启动镜像、切换到 `fastbootd`、更新动态分区并重启。等待终端成功结束，再等手机完成首次启动。进入桌面后检查触控、Wi-Fi、屏下指纹、相机和锁屏解锁，有 ADB 时可检查 SELinux。

```bash
adb shell getenforce
```

预期输出为 `Enforcing`。

## 4. 中国大陆 Wi-Fi 联网状态图标

Wi-Fi 能连网但状态栏仍显示感叹号时，可以按原机已验证的做法，调整当前手机的联网探测地址。开启 USB 调试后执行，随后断开并重连 Wi-Fi。

```bash
adb shell settings put global captive_portal_https_url https://connect.rom.miui.com/generate_204
adb shell settings put global captive_portal_http_url http://connect.rom.miui.com/generate_204
adb shell settings put global captive_portal_fallback_url http://connectivitycheck.platform.hicloud.com/generate_204
adb shell settings put global captive_portal_other_fallback_urls http://connect.rom.miui.com/generate_204
```

## 5. 刷机中断或需要恢复

- `fastbootd` 过渡时如果 Mac 不再识别设备，先记录终端最后一条报错。确认刷机命令已经退出、没有传输进度后，保持当前模式拔插数据线，再运行 `fastboot devices`。恢复连接后回到 Bootloader Fastboot，重新执行清洁安装流程。反复掉线时可换线、USB 端口或 Linux 主机。
- 需要恢复原系统时，使用同型号、同地区的 `OS1.0.12.0.ULPCNXM` 官方线刷包，选清除数据并保持 Bootloader 解锁的方式。保留出错日志，尤其是首次失败的分区名和错误码。
- 这份线刷 ZIP 的镜像、AVB 校验链和分区清单已做离线检查。独立刷入这份新 ZIP 的上机结果待验证。此前指纹、显示、Enforcing 的真机记录来自同一套源码生成的分区镜像。
