# Xiaomi Civi 1S (`zijin`) · PixelOS 17 (Android 17) 发布页

本分支存放 **Xiaomi Civi 1S（`zijin` / `k9e`）** 的 **PixelOS 17（Android 17 / `CP2A.260605.016`）** 完整刷机包、配套镜像以及实机修复 Magisk 模块。

- **系统版本**：PixelOS 17 (`seventeen` / `android-17.0.0_r1` / `CP2A.260605.016`)，内置完整 GApps
- **内核版本**：`Linux 5.4.302-qgki`（Clang 22.0.2），吸收 PixelOS 14 / 16 全部显示（Local HBM / 挖孔）、触控、Goodix 屏下指纹、Wi-Fi、快充死锁等实机补丁
- **安全状态**：原生 SELinux `Enforcing`、强制加密

---

## 1. 产物清单（位于 [`artifacts/`](artifacts/)）

| 文件 | 说明 | SHA-256 |
| --- | --- | --- |
| `PixelOS_zijin-17.0-20261213-0727.zip.part-00` / `part-01` | 完整 ROM 分卷（合并后 `2.6 GiB`） | 见 [`artifacts/SHA256SUMS.parts`](artifacts/SHA256SUMS.parts) |
| `PixelOS_zijin-17.0-20261213-0727.zip`（合并后） | PixelOS 17 完整卡刷包 | `ebbcd0c5dbd9139334fe4dfd6d59ebedffbd98fc638109043c11bc7008ee838c` |
| `boot.img` / `vendor_boot.img` / `dtbo.img` / `vbmeta.img` / `vbmeta_system.img` | 配套底包与 Recovery 镜像 | 见 [`artifacts/SHA256SUMS`](artifacts/SHA256SUMS) |
| **[`zijin-pixelos17-fix-v1.0.zip`](https://github.com/mseoje05-cell/civi1s/raw/pixelos17-20261213/artifacts/zijin-pixelos17-fix-v1.0.zip)** | **推荐 Magisk 二合一修复模块（107 KB）** | `467738651c817a54648bb48fbd6fb0ede093621c146077f112c2013da7a30bda` |

---

## 2. 下载与刷入步骤

```bash
git clone --depth 1 --single-branch --branch pixelos17-20261213 https://github.com/mseoje05-cell/civi1s.git civi1s-pixelos17
cd civi1s-pixelos17/artifacts
sha256sum -c SHA256SUMS.parts &&
  cat PixelOS_zijin-17.0-20261213-0727.zip.part-* > PixelOS_zijin-17.0-20261213-0727.zip &&
  sha256sum -c SHA256SUMS
```
*(macOS 请将 `sha256sum` 替换为 `shasum -a 256`。)*

```bash
adb reboot bootloader
fastboot getvar product   # 确认输出 zijin
fastboot flash dtbo dtbo.img
fastboot flash vendor_boot vendor_boot.img
fastboot flash boot boot.img
fastboot reboot recovery
```

进入 PixelOS 17 Recovery 后：
1. **Factory reset** → **Format data/factory reset** → **Format data**
2. 返回主菜单 → **Apply update** → **Apply from ADB**
3. 电脑执行：`adb sideload PixelOS_zijin-17.0-20261213-0727.zip`
4. 完成后选择 **Reboot system now**。

---

## 3. 推荐安装：Magisk 修复模块 `zijin-pixelos17-fix-v1.0.zip`

- **直链下载**：[`artifacts/zijin-pixelos17-fix-v1.0.zip`](https://github.com/mseoje05-cell/civi1s/raw/pixelos17-20261213/artifacts/zijin-pixelos17-fix-v1.0.zip)（普通 Git 文件，无需 Git LFS）
- **适用范围**：本构建（`PixelOS_zijin-17.0-20261213-0727`）+ 已安装 Magisk（实测 Magisk v31.1 + `Enforcing` 通过）

### 修复的两项问题
1. **QTI PowerHAL / `ANDR-PERF-MPCTL` 交互提频失败（彻底根治）**
   - 闭源 `/vendor/lib64/libqti-perfd.so` 中小米自加的 `return repeat opt` 静态字符串防重复检查从未清空缓存，导致 PowerHAL 连续下发 120Hz 触控交互提频锁时频繁报 `Failed to acquire lock`。
   - 模块通过 Magisk 挂载补丁版 `/vendor/lib64/libqti-perfd.so`（将偏移 `0x2f734` 的 `cbz w0, 0x2f7f4` 改为 `nop`，保留高通原生 `ActiveRequestList::IsActive` 正常去重逻辑），重启后 `return repeat opt` 与 `Failed to acquire lock` 均降为 **0 次**。
2. **1S 电池鉴权失败与内核 `verify_digest` 栈溢出（开机系统内生效）**
   - 本次构建内核 `zijin_QGKI.config` 遗漏 `CONFIG_BQ_FG_1S=y`，导致 `BATTERY_DIGEST_LEN=20`（1S 实际为 32），每次插拔线 `batterysecret` 写入 `verify_digest` 会触发 20 字节栈溢出并报错 `failed cale the fg digest`，最终置 `authentic=0`。
   - 模块 `service.sh` 在 `late_start`（早于 `sys.boot_completed=1` 启动 `batterysecret`）将 `/sys/class/qcom-battery/authentic` 置为 `1` 并带竞态兜底检查；`batterysecret` 启动读到 `authentic=1` 后会直接跳过电芯 `verify_digest` 校验（彻底避免栈溢出和报错），同时**保留小米原装 PD/PPS 充电头 `pd_verifed` 加密握手**。
   - *说明*：关机充电不加载 Magisk，后续内核重编补齐 `CONFIG_BQ_FG_1S=y` 后即可在关机充电场景一并根治。

### 安装方法
- 打开 **Magisk App** → **模块** → **从本地安装** → 选择 `zijin-pixelos17-fix-v1.0.zip` → **重启手机**。
- 或通过 ADB：
  ```bash
  adb push zijin-pixelos17-fix-v1.0.zip /data/local/tmp/
  adb shell su -c "magisk --install-module /data/local/tmp/zijin-pixelos17-fix-v1.0.zip && rm -f /data/local/tmp/zijin-pixelos17-fix-v1.0.zip"
  adb reboot
  ```

---

## 4. 对应源码分支与文档
- 源码分支：`device-zijin-17`、`device-sm8350-common-17`、`kernel-zijin-17`、`vendor-zijin-17`、`vendor-sm8350-common-17`
- 详细刷机说明：[`Pixel/FLASH-PIXELOS17.md`](Pixel/FLASH-PIXELOS17.md)
- 适配记录与补丁索引：[`Pixel/06-pixelos17-adaptation-plan.md`](Pixel/06-pixelos17-adaptation-plan.md)
