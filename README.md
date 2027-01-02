# 小米 Civi 1S 上的 iOS 17.7 (`21H16`)

**zijin · SM7325 · Adreno 642L · UniXNU 16 KiB · iPhone 12 mini (`iPhone13,1` / `D52gAP`) · 默认 `1170×2532`**

本分支是小米 Civi 1S（`zijin`）运行 **iOS 17.7 (`21H16`)** 的独立源码快照与刷入说明。默认逻辑画布为 `1170×2532`（`canvas-aspect=0`），已集成 `Adreno6xx` 内核 VM 红黑树/alias 与锁外 BO 导入/释放优化。

> [!IMPORTANT]
> 这是实验性移植的源码快照和安装工具。**仅有本仓库和 IPSW 无法直接启动**，还需要本地 `WORK` 构建目录中的内核、UEFI、信任缓存及 GPU 附加包等产物。请先完成下文第 1、2 步并校验通过，再考虑修改分区或刷入。
>
> 下述分区与双启动示例限 **256 GB Civi 1S、安卓在 b 槽**。其他机型、容量和分区布局请勿套用。首次分区会缩小安卓文件系统，操作失误可能导致全部数据丢失。请勿把系统盘写入安卓 `userdata`，也不要使用他人设备的 GPT、校准数据或带私有种子的启动镜像。

---

## 功能适配状态

### 已适配 / 正常工作

| 模块 | 当前状态与说明 |
| --- | --- |
| 系统启动与存储 | `UniXNU` 16 KiB 内核 + `arm64e` 无 PAC 逐页重写；`UFS` 持久读写，`OS`/`SystemOS` 走独立 `darwin` 分区与 `VerifiedRoot` 校验，可进入桌面并保留数据。 |
| 双系统切换 | 支持 Magisk「启动 iOS 17」模块从 `boot_a` 一次性引导，下次重启自动回 Android（b 槽）；`install-boot.sh` 与 `action.sh` 均校验双槽底层固件一致。 |
| 显示与分辨率 | 华星 OLED 面板 `1080×2400`，物理刷新率 **60 Hz / 120 Hz**（`DCS 0x2f` 两档，无 90 Hz 物理中间档）。默认逻辑画布 **`1170×2532`**（UBWC 直出，`stride=4864 meta=81920`），白名单同时支持 `1125×2436`、`1170×2532`、`1179×2556`、`1242×2688`、`1284×2778`、`1290×2796`。 |
| GPU 渲染 (`Adreno 642L`) | `Adreno6xx` + `Turnip` + `NativeAdrenoMetal` 正常渲染，DVFS 温控调频就绪（`315 / 450 / 550 / 608 MHz`），SMMU 无故障。本分支含 VM/BO 热路径优化（见下节实测数据）。 |
| 触控与按键 | Synaptics S3908P 多点触控（空闲 4 ms / 交互 1 ms 轮询）及物理电源/音量键正常，电源 + 音量上支持截屏。 |
| Wi-Fi | `WCN6750` (`ath11k`) 连接、联网及熄屏保活正常（当前未在熄屏时断网，以保持后台音频播放）。 |
| 音频（扬声器 / 麦克风） | ADSP 扬声器输出（96 kHz、`k9e`）正常；已移植 `WCD938x` 麦克风驱动与 `ZijinAudio` IOKit 桥接，支持录音（`/dev/hakios-mic`）。 |
| 线性马达与震动 | `AW86224 / AW86225` PCM 波形震动正常（需自备本机波形固件生成头文件）。 |
| 传感器与电池管理 | ADSP 传感器中心（229 项配置 RPC）与 `battmgr` 电量、电流、温度、充电状态正常上报。 |
| 视频硬解与录屏 | `Iris` 硬件解码支持零拷贝直出（`the guest's own`），录屏支持 H.264 / HEVC 硬件编码。 |
| 应用安装 | 集成 `AppSync` 与 `TrollStore` 引导。 |

### 实验性 / 部分可用

| 模块 | 当前限制与说明 |
| --- | --- |
| 蜂窝基带 (`ZijinModem`) | 已打通 `MPSS` + `IPA v4.11` + `RMTFS/TFTP` + 双卡 NAS 分流 + 4G/5G SA/NSA 数据及 AP 侧 `AVCRTP` VoLTE 框架（默认随 `--baseband` 启用，可用 `--no-baseband` 关闭）。无 eSIM、无 Apple `CPMS` 代理；完整 `Mav20` 固件（`bbcfg.mbn`、`qdsp6sw.mbn`）因 payload 体积限制需通过 `ios17/tools/stage-mav20.sh` 单独写入 Data。弱网切换、VoLTE 长期稳定性与双卡异常退避仍在持续完善。 |
| 功耗与待机 | 已支持屏幕熄灭休眠、CPU `PSCI` 深睡、空闲 SPI 停放与 GPU 自动 slumber（`zijin-gpu-idle=1`），但**不等于完整的整机深度挂起（suspend-to-RAM）**；Wi-Fi 熄屏保持在线，部分轮询线程待机功耗仍有优化空间。 |
| 偶发视频帧抖动 | 本分支已大幅降低 `vm_map/vm_unmap` 与锁竞争开销，但实机日志显示 `NativeAdrenoDvfs` 在约 45% 忙碌率时仍倾向停留在 `315 MHz + ddr_index=3`（50% 目标忙碌率策略偏保守），偶发会导致 `producer_wait` 升至 8–19 ms；后续可单独调优 DVFS 升频阈值。 |
| 麦克风与视频边缘场景 | 快速重开录音时的会话游标隔离、视频纹理回收引用计数、以及 `896×480` 解码缓冲池尾部 256 B 余量（目前自动回退逐帧复制）尚未在本快照合并，详见稳定性待办。 |

### 未适配 / 不可用

| 模块 | 说明 |
| --- | --- |
| 前后摄像头 | 无 iOS 相机栈与 ISP 驱动适配。 |
| 蓝牙 | 未适配。 |
| NFC / 红外 | 未适配。 |
| 屏下指纹 / Face ID / Data Protection | 无生物识别硬件适配，Data 卷没有原生硬件级数据保护加密，且默认开启 USB 调试，**请勿存放敏感个人资料**。 |
| GPS 卫星定位 | 未单独适配验证。 |
| 连续互通生态 | AirDrop、Handoff、Apple Watch 配对、iMessage 硬件认证等不可用。 |
| 其他物理刷新率 | 面板硬件仅支持 60 Hz 与 120 Hz，无法设置 90 Hz 等物理中间档。 |

---

## 本分支主要改动（相对 `ipados-17.7.11-k154`）

- **iOS 17.7 (`21H16`) 用户态运行支持**：通过 [arm64e-without-pac.patch](UniXNU-zijin/patches/xnu/arm64e-without-pac.patch) 与 [ios17/tools/fixups.py](ios17/tools/fixups.py) 在不支持 PAC 的 ARMv8.2 核心上逐页重写 `arm64e` 指令，并更新 QuartzCore 表面分配余量补丁（`+1/32` → `+1/16`）。
- **大画布与 UBWC 扫描输出**：[NativeDpuSurface.cpp](UniXNU-zijin/package/ZijinDisplay/NativeDpuSurface.cpp) 将画布上限放宽至 `1440×3200`；[AdrenoMetal.patch](upstream/AdrenoMetal.patch) 扩展 UBWC `scanoutDims` 白名单；[payload.py](ios17/tools/payload.py) 按生效 `canvas=WxH` 自动设置 `artwork-device-subtype` 与 `display-corner-radius`（`1170×2532` → `2532` / `(106, 3)`）。
- **`Adreno6xx` 内核 VM / BO 热路径优化**：
  - `PhysicalTree::augment()` 未变化时提前 `break`，消除冗余红黑树攀爬；
  - `buildMappingAliases()` 使用已排序区间线性检测自重叠（无自重叠跳过局部树），并增加 64 条栈缓冲消除常见场景的二次遍历；
  - `NativeAdrenoMethodBoImport` / `NativeAdrenoMethodBoFree` 将 `prepareImport()` 与 `discardImport()` 移出 `g.lock`，锁内仅做 O(1) 接管/摘除。
- **蜂窝与麦克风驱动**：新增 `UniXNU-zijin/package/ZijinModem/`、`UniXNU-zijin/package/ZijinWifi/mic.c` 与 `hal/ZijinAudio.c` 缓冲帧属性支持。

### `1170×2532` 实机优化前后对比

| 指标 | 优化前基线 | 本分支 `vmopt` 实测 | 变化 |
| --- | --- | --- | --- |
| `vm_unmap` 索引（`index_us`/次） | 287.5 us | **139.8 us** | **-51.4%** |
| `vm_map` 索引（`index_us`/次） | 118.8 us | **85.4 us** | **-28.1%** |
| `vm_map` 元数据（`metadata_us`/次） | 205.5 us | **149.3 us** | **-27.3%** |
| `T733 DPU pace` 停顿率（`pauses`） | 3.57% (783/21926) | **0.88% (131/14866)** | **-75%** |
| 6-vsync 长掉帧占比 | 0.57% (126/21926) | **0.17% (26/14866)** | **-70%** |
| DPU 平均绘制（`drawing`） | 3890 us | **3317 us** | **-14.7%** |
| 平均刷新率 | 95 Hz | **97 Hz** | +2 Hz |
| `host import` 慢调用（>8 ms） | 40 次（max 64.9 ms） | **26 次（max 49.0 ms，锁外）** | 次数 -35% |

> `NativeAdrenoProfile` 256 次采样中 `submit_cpu` P50 **12 us** / P90 **20 us** / P99 **48 us**，`alias_us=0`；无 SMMU/DPU fault、`detached import complete failed` 或 `scanout-skip`。

---

## 新手机刷入流程

### 1. 在 Mac 上生成系统盘 `darwin.img`

需要 macOS、Python 3.11+（下例用 `python3`）、Git 与 Android platform-tools。预留至少 25 GB 临时空间（备份与本地编译目录另计）。自行准备原版 `iPhone13,1_17.7_21H16_Restore.ipsw`，脚本会校验整包哈希，其他版本不可混用。

```bash
git clone --single-branch --branch ios-17.7-21H16 https://github.com/mseoje05-cell/civi1s.git civi1s-ios-17.7
cd civi1s-ios-17.7
umask 077
mkdir -p private/phone
IPSW="$HOME/Downloads/iPhone13,1_17.7_21H16_Restore.ipsw"
python3 tools/darwin.py build "$IPSW" private/darwin.img
```

[系统盘生成器](tools/darwin.py) 从 IPSW 提取 `OS` 与 `SystemOS` 并写入两张 `VerifiedRoot` 哈希表，生成结束后自动校验。已有镜像可执行 `python3 tools/darwin.py check private/darwin.img` 复检。

| 文件 | SHA-256 |
| --- | --- |
| `iPhone13,1_17.7_21H16_Restore.ipsw`（7,832,746,137 字节） | `692f8914f840b436918464c0623da06e88f18ab438ca38905c2c37189ffa5eae` |
| `darwin.img`（10,266,607,616 字节） | `a02cd5d0a390e4d12735989a14120225634b74040bac011a6e56d5ac24fba314` |

### 2. 为本机生成 `boot-install.img` 与 `boot-ios17.img`

需要已解锁 Bootloader、可用的 Android b 槽与 root ADB 权限。把下方 `ADB_ID`、`FB_ID`、`REC_ID` 替换为本机实际序列号。

```bash
adb devices -l
ADB_ID='替换为安卓序列号'
adb -s "$ADB_ID" shell getprop ro.product.device
adb -s "$ADB_ID" shell getprop ro.boot.slot_suffix
adb -s "$ADB_ID" shell "su -c 'id -u'"
```

预期依次输出 `zijin`、`_b`、`0`。保持 Android 解锁状态，导出本机传感器配置并打包（`WORK` 指向已构建好的本地工程目录，见[构建输入](#构建输入)）：

```bash
adb -s "$ADB_ID" exec-out "su -c 'cd /vendor/etc && tar cf - sensors'" > private/phone/vendor-etc-sensors.tar
adb -s "$ADB_ID" exec-out "su -c 'cd /mnt/vendor/persist && tar cf - sensors'" > private/phone/persist-sensors.tar
WORK=../unixnu-civi
python3 tools/pack-phone.py "$WORK" private/phone
(cd private/phone && shasum -a 256 -c boot-ios17.sha256)
```

[打包工具](tools/pack-phone.py) 会为本机生成并保存独立的 `.chip-seed` 与本地单播 Wi-Fi MAC，重新封装 `sensors.pack` 到临时 `gpu.addon`，不会修改 `WORK` 目录。可选参数：
- `--canvas 1125x2436`：切换其他白名单逻辑分辨率（默认 `1170x2532`）；
- `--no-baseband`：不启用实验性蜂窝基带（`disable-commcenter=1`）。

请离线妥善保存 `private/phone`，后续更新沿用，**切勿提交到 Git**。

| 文件 | 用途 |
| --- | --- |
| `private/darwin.img` | 首次安装时写入独立的 `darwin` 分区 |
| `private/phone/boot-install.img` | **仅首次临时启动一次**，含 `data-reset=1`，会重建 Data 卷并清空已有 App 和设置 |
| `private/phone/boot-ios17.img` | 日常启动、更新验证与写入 `boot_a` 均使用此镜像 |

### 3. 备份并准备独立 `darwin` 分区

**如果手机上已有正确的 `darwin` 分区（大小 `85,899,325,440` 字节），请跳过缩容步骤。** 参考机为 UFS LUN 0，4096 字节逻辑扇区，`sda34` 标签 `darwin`（安卓 `userdata` 独立保留）。

1. 提前备份照片与个人资料。在支持解密 `/data` 的 TWRP 中关闭 MTP，按 [UniXNU 双系统分区说明](https://unixnu.com/porting/dual-system-partition) 成对离线备份 `userdata`、`metadata`、原始 `boot_a/b` 与 GPT。
2. 仅适用于 `sda` 共 `61,857,792` 个逻辑扇区、`userdata` 占用至最后可用 LBA `61857786`、第 34 项空闲、且可回收空间超过 80 GiB 的布局。任何不符请立即停止。

```bash
REC_ID='替换为Recovery序列号'
mkdir -p private/backup
adb -s "$REC_ID" exec-out 'dd if=/dev/block/by-name/boot_a bs=1048576 2>/dev/null' > private/backup/boot_a.img
adb -s "$REC_ID" exec-out 'dd if=/dev/block/by-name/boot_b bs=1048576 2>/dev/null' > private/backup/boot_b.img
PART=tools/partition/partition.py
python3 "$PART" inspect --serial "$REC_ID"
NDK="$HOME/Library/Android/sdk/ndk/27.2.12479018"
"$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android30-clang" -static -O2 tools/partition/f2fs-shrink.c -o private/f2fs-shrink
python3 "$PART" plan --serial "$REC_ID" --helper private/f2fs-shrink --output private/preview
```

仔细核对预演中的机型、剩余安卓容量与起止 LBA，另存 `private/preview` 里的 GPT 备份。确认无误后再执行写入与验证：

```bash
python3 "$PART" apply --serial "$REC_ID" --helper private/f2fs-shrink --output private/applied
# 等待 GPT 读回成功后重启回 Recovery 并解密挂载 Data，再执行：
python3 "$PART" verify --serial "$REC_ID" --plan private/applied/plan.json
```

验证通过后先重启回 Android，确认文件、解锁及 b 槽启动正常。

### 4. 刷写 `darwin.img` 并临时启动验证

进入 Bootloader Fastboot，先只读检查机型、解锁状态、当前槽位与 `darwin` 分区容量：

```bash
adb -s "$ADB_ID" reboot bootloader
fastboot devices
FB_ID='替换为Fastboot序列号'
python3 tools/darwin.py probe "$FB_ID"
```

确认通过后写入系统盘（会覆盖 `darwin` 上旧系统），并临时 RAM 启动首次初始化镜像：

```bash
python3 tools/darwin.py flash "$FB_ID" private/darwin.img --overwrite-darwin
fastboot -s "$FB_ID" boot private/phone/boot-install.img
```

> [!TIP]
> 若 `fastboot boot` 偶发高通 ABL 报错 `usb_read failed with status e00002ed` 并复位回 Android，重新 `adb reboot bootloader` 再执行一次 `fastboot boot` 即可。

首次进入桌面后连接 Wi-Fi、开启自动校时、修改一项设置并重启回 Android，再进入 Fastboot 临时加载日常镜像验证数据持久化、触控、声音与流畅度：

```bash
fastboot -s "$FB_ID" boot private/phone/boot-ios17.img
```

`fastboot boot` 不会修改 `boot_a/boot_b` 槽位。以后仅升级内核或驱动时，跳过分区、刷 `darwin.img` 和 `boot-install.img` 步骤。如需使用完整蜂窝基带 `Mav20` 固件分段，可在完成常规打包后参考 [ios17/tools/stage-mav20.sh](ios17/tools/stage-mav20.sh) 生成临时 RAM 镜像分步写入 `bbcfg.mbn` 与 `qdsp6sw.mbn`。

### 5. 可选：Magisk 双启动写入 `boot_a` 与回退

要求 Android（b 槽）已解锁屏幕、Magisk root、`/data/adb/magisk/bootctl` 与 `sgdisk` 可用，且 a/b 两槽底层固件一致。先打包并安装本分支的 [Magisk 模块](dualboot/module/)：

```bash
(cd dualboot/module && zip -X ../unixnu-dualboot.zip action.sh customize.sh module.prop)
```

将 `dualboot/unixnu-dualboot.zip` 复制到手机并在 Magisk 中本地安装，重启回 Android 并解锁屏幕一次，再在 Mac 执行：

```bash
bash host-tools/install-boot.sh "$ADB_ID" private/phone --write-boot-a
```

该脚本会核对日常镜像 SHA-256 与模块版本，将镜像写入 `boot_a` 并丢弃页缓存回读校验，同时同步 `/data/adb/modules/unixnu_dualboot/image` 与 `内部存储/UniXNU/boot.img`，最后自动运行 `action.sh check`（**不会立即切槽或重启**）。预期看到：
- `两个槽的底层固件一致`
- `boot_a 里是 iOS 17` / `检查通过，未写入`

此后在 Magisk 的「启动 iOS 17」模块点击「操作」，即可重启进入 iOS 17 一次，下次重启自动返回 Android。

> [!WARNING]
> **Android OTA 更新后如校验提示两槽固件不一致或 `boot_a` 与记录不符，请立即停止切换。**

**无法启动时回退 Android：** 进入 Fastboot，在确认 Android 位于 b 槽的前提下执行：

```bash
fastboot -s "$FB_ID" set_active b
fastboot -s "$FB_ID" reboot
```

若要恢复原始 `boot_a`，仅在确认备份属于本机且与当前固件版本一致时执行 `fastboot -s "$FB_ID" flash boot_a private/backup/boot_a.img`。

---

## 构建输入

1. **振动波形头文件**：从本机提取 `/vendor/firmware/aw8622x_haptic.bin` 到 `private/phone/`，编译前在仓库根目录执行：

   ```bash
   xxd -i -n waveforms private/phone/aw8622x_haptic.bin | sed -e 's/^unsigned char/static const uint8_t/' -e '/^unsigned int waveforms_len/d' > UniXNU-zijin/package/ZijinHaptic/aw8622x_waveforms.h
   ```

2. **上游基准与补丁**：[upstream/sources.txt](upstream/sources.txt) 列出了各子仓相对路径、基准提交与补丁文件。按基准检出后，分别执行 `git apply --check` 与 `git apply`：
   - `UniXNU.patch`、`ArmCpu.patch`、`DarwinBoot.patch`、`sm7325.patch`
   - `Mu-Silicium.patch`（含 `Platforms/Xiaomi/zijinPkg/` 与 `Resources/Configs/zijin.toml`）、`Mu_Basecore.patch`
   - `t733-core.patch`、`AdrenoMetal.patch`（含 UBWC `1170×2532` 扫描输出及 `0040`–`0055` 等补丁）

3. **参考机 `WORK` 本地产物哈希**（`tools/pack-phone.py` 会逐项校验）：

| `WORK` 下路径 | SHA-256 | 内容 |
| --- | --- | --- |
| `UniXNU/out/zijin/ipados-17.7.11-21H461/zijin16k/kernel/kernel.macho` | `403d88c4215b25102da9844a82080fc7d92fc6e886f56cf1a6ae007cf918b9ed` | 含 `Adreno6xx` VM 优化的 `zijin16k` 内核 |
| `uefi-zijin/Build/zijinPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd` | `cce3e902b09769dc9a4395fcddc93fc3fe6f55fe7d019559c614bf73020d0955` | UEFI 固件卷 |
| `uefi-zijin/Resources/DTBs/zijin.dtb` | `ec38d2734383d775bd44f0665a0695cbc3363c3788f92b1ba1f714e1e5fc00f8` | 设备树 |
| `ios17/system/data.dbr` | `a3e31b1f4a6a637cb96d863e68d2472d79bd4a27f6a693700875bd715cda8700` | iOS 17.7 初始 Data 种子 |
| `ios17/system/trust/gpu.bundle` | `0f40d438be0e6dc60ff323b3c11147b34cd64c5e3acadd3684890525d1488b80` | 对应 GPU/音频/TrollStore 信任缓存 |
| `ios17/arm64e-code.bin` | `f94094f77ae1bb165db0e7a5f14417fddebac54dc586854d354520e020d7827c` | `21H16` dyld shared cache 代码段表（由 `ios17/tools/ranges.py` 生成） |

> 参考机当前刷入 `boot_a` 并完成三端回读校验的实机镜像 `ios17-120-hg-fixed27-1170x2532-vmopt.img`（44,986,368 字节）SHA-256 为 `40f2ab84c1b87e5ed811ff7928b28156f49c7f581319471b2f4d192a85952f25`。

4. **公开范围说明**：本仓库不包含授权的 [NativeUsbDebug 实现](UniXNU-zijin/drivers/NativeUsbDebug/NOTICE)、`aw8622x_waveforms.h`、私有设备种子/密钥、GPU/Modem/Wi-Fi 固件、IPSW、`*.img`/`*.dbr`/`*.bundle`/`*.addon` 二进制产物及壁纸素材。
