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

## 4. 推荐配套 Magisk 修复模块（`zijin-pixelos17-fix-v1.0.zip`）

如果你已刷入 Magisk（实测 Magisk v31.1 + SELinux Enforcing 兼容），强烈推荐刷入本分支 `artifacts/` 中附带的二合一修复模块，无需重编内核或重新刷机即可修复实机日志审计发现的两项问题：

- **模块文件**：[`artifacts/zijin-pixelos17-fix-v1.0.zip`](https://github.com/mseoje05-cell/civi1s/raw/pixelos17-20261213/artifacts/zijin-pixelos17-fix-v1.0.zip)（约 107 KB）
- **SHA-256**：`467738651c817a54648bb48fbd6fb0ede093621c146077f112c2013da7a30bda`

### 修复内容与原理
1. **修复 QTI PowerHAL / `ANDR-PERF-MPCTL` 交互提频锁获取失败（彻底根治）**
   - **根因**：闭源 `/vendor/lib64/libqti-perfd.so` 的 `internal_perf_lock_acq_verification`（偏移 `0x2f724–0x2f734`）中存在一段小米自加的 `strcmp`“防重复锁”检查，其全局缓存从不清空，导致 PowerHAL 连续下发 120Hz 触摸交互提频（`duration=1000ms`）时被误拦并报 `return repeat opt` / `Failed to acquire lock`（高通原生的 `ActiveRequestList::IsActive` 本身已正确处理活跃重复锁）。
   - **修法**：通过 Magisk 挂载补丁版 `/vendor/lib64/libqti-perfd.so`，将偏移 `0x2f734` 的 4 字节指令 `cbz w0, 0x2f7f4` 替换为 `nop`，开机 `post-fs-data` 阶段即生效（早于 `perf-hal-2-2` 启动）。
2. **修复 1S 电池鉴权失败与内核 `verify_digest` 20 字节栈溢出（开机系统内生效）**
   - **根因**：`zijin_QGKI.config` 遗漏 `CONFIG_BQ_FG_1S=y`，导致 `BATTERY_DIGEST_LEN` 为 20 而非 32，每次插拔线 `batterysecret` 写入 32 字节 challenge 触发 `verify_digest_store` 栈溢出并报错 `failed cale the fg digest`，最终置 `authentic=0` 影响小米 1S 私有快充 / FFC 鉴权。
   - **修法**：模块 `service.sh` 在 `late_start`（早于 `sys.boot_completed=1` 启动 `batterysecret`）向 `/sys/class/qcom-battery/authentic` 写入 `1`（并带启动后竞态检查与兜底重启逻辑）。`batterysecret` 启动读取到 `authentic=1` 后会自动跳过电芯 `verify_digest` 校验（彻底避免栈溢出和报错），同时**继续正常运行以保留小米原装 PD/PPS 充电头的 `pd_verifed` 加密握手**。
   - **说明**：关机充电模式不加载 Magisk，后续内核更新补上 `CONFIG_BQ_FG_1S=y` 后即可在关机充电场景一并根治。

### 安装方式
- **Magisk App 安装**：打开 Magisk → **模块** → **从本地安装** → 选择 `zijin-pixelos17-fix-v1.0.zip` → 重启手机。
- **ADB Root 命令行安装**：
  ```bash
  adb push zijin-pixelos17-fix-v1.0.zip /data/local/tmp/
  adb shell su -c "magisk --install-module /data/local/tmp/zijin-pixelos17-fix-v1.0.zip && rm -f /data/local/tmp/zijin-pixelos17-fix-v1.0.zip"
  adb reboot
  ```

### 重启后快速自检（可选）
```bash
adb shell su -c "cat /sys/class/qcom-battery/authentic"                         # 应输出 1
adb shell su -c "dmesg | grep -iE 'failed cale the fg digest|verify_digest'"    # 应无输出
adb shell su -c "logcat -d | grep -E 'return repeat opt|Failed to acquire lock'" # 应无输出
```
