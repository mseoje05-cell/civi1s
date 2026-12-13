# PixelOS 17 (`zijin`) 修复分区包 (`20261214`)

仅包含修复所需的 5 个分区镜像（无需刷 2.6 GB 完整包，不清除用户数据）：

## 包含修复
1. **彻底修复抖音启动导致整机死锁卡死（致命）**：修复 `kernel/time/posix-cpu-timers.c` 中 `arm_timer()` 遗漏 `rcu_read_unlock()` 引起的 RCU stall + `cgroup_threadgroup_rwsem` 死锁。
2. **彻底修复 1S 电池私有快充鉴权与内核栈溢出（高优）**：内核启用 `CONFIG_BQ_FG_1S=y`（关机充电与系统内全链路生效）。
3. **内置修复 PowerHAL / `ANDR-PERF-MPCTL` 提频锁拒绝（中优）**：`vendor.img` 内 `/vendor/lib64/libqti-perfd.so` 偏移 `0x2f734` (`cbz` → `nop`)，SHA-256 `45c1747a32c5b3553d230a1c5a551ccb442cf717412f3f6749fdc517c886cdee`。
4. **100% ABI 匹配内核模块**：配套 `vendor_boot.img`（17 个启动模块）+ `vendor_dlkm.img`（102 个可加载 `.ko` 模块）+ `dtbo.img`。

## 刷入步骤（不丢数据）
```bash
tar -xzf zijin-pixelos17-fix-images.tar.gz
shasum -a 256 -c SHA256SUMS

# 1. Bootloader 模式刷入 boot / vendor_boot / dtbo
adb reboot bootloader
fastboot flash boot boot.img
fastboot flash vendor_boot vendor_boot.img
fastboot flash dtbo dtbo.img

# 2. 切入 fastbootd 刷入动态分区 vendor_dlkm / vendor
fastboot reboot fastboot
fastboot flash vendor_dlkm vendor_dlkm.img
fastboot flash vendor vendor.img

# 3. 重启开机
fastboot reboot
```
> 注：若需要 Magisk Root，开机后用 Magisk App 修补本包内的 `boot.img` 再刷入即可；本修复包所有 3 项修复均已原生内置，无需再安装旧版 `zijin-pixelos17-fix-v1.0.zip` Magisk 模块。
