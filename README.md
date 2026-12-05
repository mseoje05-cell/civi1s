# Xiaomi Civi 1S (`zijin` / `k9e`) - PixelOS 14 Repository

本仓库采用**单仓库多分支**结构托管小米 Civi 1S（`zijin`）的 PixelOS 14 / LineageOS 21 适配源码与文档：

| 分支 | 对应本地树路径 | 说明 |
| :--- | :--- | :--- |
| `main` | - | 调研文档（`Pixel/`）与 `local_manifests/zijin.xml` |
| `device-zijin` | `device/xiaomi/zijin` | 设备树（含 MikuUI 实测校准 Overlays & `yupikidp` 音频） |
| `device-sm8350-common` | `device/xiaomi/sm8350-common` | 公共平台树（基于 LineageOS `lineage-21`） |
| `kernel-zijin` | `device/xiaomi/zijin-kernel` | Phase 1 预编译内核/DTB/DTBO 与模块 |
| `vendor-sm8350-common` | `vendor/xiaomi/sm8350-common` | 公共闭源 Blobs（724 项） |
| `vendor-zijin` | `vendor/xiaomi/zijin` | `zijin` 专属闭源 Blobs（643 项） |

详见 [Pixel/README.md](./Pixel/README.md) 与 [Pixel/05-phase1-trees-report.md](./Pixel/05-phase1-trees-report.md)。
