# Xiaomi Civi 1S (`zijin`) · PixelOS 17 (Android 17) 刷机说明

本构建基于 **PixelOS 17 (`seventeen` / `android-17.0.0_r1` / `CP2A.260605.016`)** 源码全量编译，内核为开源 `Linux 5.4.302-qgki`（Clang 22.0.2），完整吸收了 PixelOS 14 与 PixelOS 16 的全部实机修复补丁，原生 SELinux Enforcing。

## 1. 对应源码分支
- `device-zijin-17` (`a596dae`)
- `device-sm8350-common-17` (`e2e2402`)
- `kernel-zijin-17` (`0fb7655`)
- `vendor-zijin-17` (`1adf30b`)
- `vendor-sm8350-common-17` (`7e9747d`)
- 可选框架补丁：`patches/17/05-frameworks-base-17-hide-cellular-exclamation.patch`（本包已内置）

## 2. 从 `pixelos17-20261213` 分支下载并合成完整包

```bash
git clone --depth 1 --single-branch --branch pixelos17-20261213 https://github.com/mseoje05-cell/civi1s.git civi1s-pixelos17
cd civi1s-pixelos17/artifacts
sha256sum -c SHA256SUMS.parts &&
  cat PixelOS_zijin-17.0-20261213-0727.zip.part-* > PixelOS_zijin-17.0-20261213-0727.zip &&
  sha256sum -c SHA256SUMS
```
*(macOS 请将 `sha256sum` 替换为 `shasum -a 256`。)*

## 3. 清洁刷入步骤（跨版本推荐）

```bash
adb reboot bootloader
fastboot getvar product   # 确认输出 zijin
fastboot flash dtbo dtbo.img
fastboot flash vendor_boot vendor_boot.img
fastboot flash boot boot.img
fastboot reboot recovery
```

进入 PixelOS 17 Recovery 后：
1. 选择 **Factory reset** → **Format data/factory reset** → **Format data**
2. 返回主菜单，选择 **Apply update** → **Apply from ADB**
3. 电脑执行：
```bash
adb sideload PixelOS_zijin-17.0-20261213-0727.zip
```
4. 刷完后选择 **Reboot system now**。
