# PixelOS 17 (`20261213`) 刷机产物与修复模块

## 1. 合并并校验完整刷机包

```bash
sha256sum -c SHA256SUMS.parts &&
  cat PixelOS_zijin-17.0-20261213-0727.zip.part-* > PixelOS_zijin-17.0-20261213-0727.zip &&
  sha256sum -c SHA256SUMS
```

## 2. 推荐配套 Magisk 修复模块

- **文件**：[`zijin-pixelos17-fix-v1.0.zip`](https://github.com/mseoje05-cell/civi1s/raw/pixelos17-20261213/artifacts/zijin-pixelos17-fix-v1.0.zip)（107 KB）
- **SHA-256**：`467738651c817a54648bb48fbd6fb0ede093621c146077f112c2013da7a30bda`
- **作用**：
  1. **修复 QTI PowerHAL / `ANDR-PERF-MPCTL` 交互提频拒绝（彻底根治）**：补丁挂载 `/vendor/lib64/libqti-perfd.so`（`0x2f734` `cbz` → `nop`），消除 `return repeat opt` 与 `Failed to acquire lock`。
  2. **修复 1S 电池鉴权失败与内核栈溢出（开机系统内生效）**：在 `batterysecret` 启动前将 `/sys/class/qcom-battery/authentic` 置为 `1`，跳过 `verify_digest` 20 字节栈溢出报错并解除未鉴权快充限制，同时保留小米 PD/PPS 充电头 `pd_verifed` 鉴权（注：关机充电不加载 Magisk，后续重编内核补 `CONFIG_BQ_FG_1S=y` 彻底根治）。
- **安装**：Magisk App → 模块 → 从本地安装 → 刷入后重启。

完整刷机教程见上级 [`README.md`](../README.md) 与 [`Pixel/FLASH-PIXELOS17.md`](../Pixel/FLASH-PIXELOS17.md)。
