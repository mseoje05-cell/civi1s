# 小米 Civi 1S 上的 iPadOS 17.7.11 · K140

**zijin · SM7325 · Adreno 642L · UniXNU 16 KiB · 21H461**

可以进桌面、触控滑动、连 Wi‑Fi、看视频、熄屏听歌。设置列表比短视频信息流流畅，抖音冷启动仍有明显等待。蜂窝、蓝牙和 NFC 不可用，建议把安卓留作主系统。

> [!IMPORTANT]
> 这是实验性移植的源码和安装工具。**只有本仓库和 IPSW 还不能启动。** 用原版 IPSW 可在 Mac 上生成与实机一致的系统盘。生成启动镜像还需要本地 K140 构建目录。先完成下文第 1、2 步，拿到三份镜像再考虑改分区。
>
> 示例限 **256 GB Civi 1S、安卓在 b 槽**。其他机型、容量和分区布局请勿套用。首次分区会缩小安卓文件系统，失败可能丢失全部数据。不要把系统盘写到安卓的 `userdata`，也不要用其他手机的 GPT、校准数据或启动镜像。

## 哪些功能工作

下表汇总同一台 Civi 1S 的实机记录。K140 主要改了 App 启动，早期版本通过的项目没有在 K140 上全部重测。

| 功能 | 已观察到的表现 | 限制 |
| --- | --- | --- |
| 启动、存储 | 8 核上线，UFS 上的系统可启动，App 和设置跨重启保留 | K140 临时启动成功，写入 `boot_a` 后读回一致。从该槽冷启动仍待验证 |
| 显示、触摸 | 1080 × 2400、120 Hz 模式、触摸手势、GPU 合成、横竖屏、手机尺寸键盘 | 日历横屏个别文字重叠，部分 iPad 应用布局偏宽。自动旋转、震动已有驱动，实体体验待复测 |
| 网络、声音 | Wi‑Fi 可连接、重连和上网，扬声器能播放。K138 熄屏在线听歌及自动切下一首通过 | 熄屏保持 Wi‑Fi，漫游、麦克风、耳机未完整验证 |
| 视频 | H.264、HEVC 1080p、HEVC 10 位及 4K HEVC 样片硬解通过。B 站、抖音可播放 | 未验证所有码率和应用，不能保证 AV1、VP9 或受 DRM 保护的视频 |
| 电源 | 电量上报、充电、内核温控、GPU 休眠唤醒。K138 连续 211 次 GPU 休眠唤醒无失败 | 整机深睡未证实。K138 短时安静待机约 76 mA，不能推算整夜续航。系统温度服务不完整 |
| 系统与应用 | Safari、第三方应用、文件和部分小组件可用 | 照片后台分析已关闭，人脸分组和图中文字识别受限。系统 OTA 已停用 |
| 不可用或未验证 | 蜂窝通话、短信、移动数据、蓝牙、NFC 不可用 | 相机、GPS、指纹、Apple ID、App Store、支付和第三方登录不作可用承诺 |

**安全限制**　这套移植的 Data 卷没有原生设备的数据保护，启用了 USB 调试。K140 会跨重启复用 dyld 启动缓存，降低了缓存隔离强度。请勿存放敏感资料或用作支付设备。

## 实际流畅度

120 Hz 是面板刷新率。以下是特定场景的画面更新速度，和视频片源的帧率分开看。

| 场景 | 实机记录 | 体感 |
| --- | ---: | --- |
| 设置列表快速滚动（K83 阶段） | 约 105–110 帧/秒 | 接近高刷，首次进入新界面可能短暂停顿 |
| 开关应用动画（K83 阶段） | 约 81 帧/秒 | 比设置列表慢，复杂背景更明显 |
| 抖音上下刷视频（K138） | 平均约 55 帧/秒 | 能刷，和同机安卓高刷有差距 |
| Swiftgram 播放时点屏显示控件（K124–125） | 约 50–52 帧/秒 | 10 秒内仍有 2–4 帧超过 40 ms |

K140 复用已生成的启动索引，首次安装、更新 App 或换内核后可能还要重建一次。下表计时到首帧，网络内容加载完成可能更晚。

| 应用 | 改动前重启后首次打开 | K140 重启后首次打开 | K140 同次开机再打开 |
| --- | ---: | ---: | ---: |
| 抖音 41.6.0 | 15.6–18.5 秒 | 带插件 6.4、9.2 秒，移除第三方功能插件后 5.7 秒（仅一次） | 多数 3.0–3.9 秒，偶有 0.8 秒 |
| 哔哩哔哩 | 4.8–5.2 秒 | 约 2.0 秒 | 未重测 |

以上启动结果来自 2026-12-27 同机测试。抖音同时更换过应用包，不能把全部提升归因于内核。K140 没有重新测滑动帧率，测试用 App 不随仓库提供。

## 新手机刷入

### 1. 先在 Mac 上生成系统盘

需要 macOS、Python 3.11 以上（下例用 3.12）、Git、Android platform-tools。先留出至少 25 GB 临时空间，设备备份和编译目录另计。准备自己取得的 `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`。脚本校验整包，其他版本不可混用。

```bash
git clone --single-branch --branch ipados-17.7.11-k140 https://github.com/mseoje05-cell/civi1s.git civi1s-ipados-k140
cd civi1s-ipados-k140
umask 077
mkdir -p private/phone
IPSW="$HOME/Downloads/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw"
python3.12 tools/darwin.py build "$IPSW" private/darwin.img
```

[系统盘生成器](tools/darwin.py) 从 IPSW 提取 OS 和 SystemOS，生成两张 VerifiedRoot 哈希表。完成时自动校验。已有文件可用 `python3.12 tools/darwin.py check private/darwin.img`。

| 文件 | SHA-256 |
| --- | --- |
| 原版 IPSW | `c84ad24b6981a859eec499b1802be9ac593acfd3dc0a185a76d06e4d767a1451` |
| darwin.img（9,457,106,944 字节） | `f7c29dc9ce667c4f9d4199fbf322028e41686edaf0075869d3fdc2b22689775d` |

### 2. 为这台手机生成两份 boot 镜像

需要已解锁 Bootloader、可用的安卓 b 槽和 root ADB 权限。记录下 `adb devices` 显示的序列号。下面的 `ADB_ID`、`FB_ID` 都要换成自己设备的实际值。若还没解锁，先在解锁前备份个人数据，解锁可能清空手机。

```bash
adb devices -l
ADB_ID='替换为安卓序列号'
adb -s "$ADB_ID" shell getprop ro.product.device
adb -s "$ADB_ID" shell getprop ro.boot.slot_suffix
adb -s "$ADB_ID" shell "su -c 'id -u'"
```

预期依次为 `zijin`、`_b`、`0`。保持安卓解锁，导出本机传感器配置。每台手机使用独立的私有目录。

```bash
adb -s "$ADB_ID" exec-out "su -c 'cd /vendor/etc && tar cf - sensors'" > private/phone/vendor-etc-sensors.tar
adb -s "$ADB_ID" exec-out "su -c 'cd /mnt/vendor/persist && tar cf - sensors'" > private/phone/persist-sensors.tar
WORK=../unixnu-civi
python3.12 tools/pack-phone.py "$WORK" private/phone
(cd private/phone && shasum -a 256 -c boot-k140.sha256)
```

[打包工具](tools/pack-phone.py) 需要同级的 K140 本地工程，详见[构建输入](#构建输入)。它为新机生成并保存独立的平台种子和本地管理的 Wi‑Fi MAC，替换校准包。请离线保留整个 `private/phone`，后续更新沿用。不要提交该目录。

| 文件 | 用途 |
| --- | --- |
| `private/darwin.img` | 首装时写入独立的 `darwin` 分区 |
| `private/phone/boot-install.img` | **仅首次临时启动一次**。带 `data-reset=1`，会重建 iPadOS Data、清除已有 App 和设置 |
| `private/phone/boot-k140.img` | 日常启动、后续验证、写入 `boot_a` 均用它 |

### 3. 备份和准备独立分区

**已有正确的 darwin 分区就跳过缩容。** 参考机使用 UFS LUN 0，逻辑扇区 4096 字节，`sda34` 标签为 `darwin`，LBA 40886272–61857786，共 85,899,325,440 字节。安卓 `userdata` 独立保留。不要仅凭编号判断用途。

新机需能解密并挂载 `/data` 的兼容 TWRP，root ADB，内核支持 F2FS 在线缩容。使用前请阅读 [UniXNU 双系统分区说明](https://unixnu.com/porting/dual-system-partition)。本分支[分区工具](tools/partition/)从该项目适配，生成的标签为 `darwin`。上游默认的 `unixnu` 标签不能直接使用。**参考机原本已有分区，新机缩容仅做过模拟布局验证，未实机执行。**

1. 先备份照片、应用等个人数据。在 Recovery 关闭 MTP，卸载 Data、Metadata 及相关映射挂载点。按上游离线备份步骤把 `userdata` 和 `metadata` 成对保存到电脑或外置盘，并核对字节数。另存原始 boot 和 GPT。已有 iPadOS 数据也要单独备份。
2. 重进 TWRP，解密并读写挂载 Data，保持 MTP 关闭。用 `adb devices` 核对 Recovery 序列号。用下面的命令保存 boot、检查 GPT 并预演。编译帮助程序需要 Android NDK，以下示例使用 Mac 版 NDK r27，按实际安装位置设置 `NDK`。
3. 只适用于 `sda` 共 61,857,792 个逻辑扇区、`userdata` 占用至最后可用 LBA 61857786、第 34 项空闲的布局。要有超过 80 GiB 的可回收空间。任何不符合、备份不全或文件系统报错都应停止。

```bash
REC_ID='替换为Recovery序列号'
mkdir -p private/backup
adb -s "$REC_ID" exec-out 'dd if=/dev/block/by-name/boot_a bs=1048576 2>/dev/null' > private/backup/boot_a.img
adb -s "$REC_ID" exec-out 'dd if=/dev/block/by-name/boot_b bs=1048576 2>/dev/null' > private/backup/boot_b.img
adb -s "$REC_ID" shell 'blockdev --getsize64 /dev/block/by-name/boot_a; blockdev --getsize64 /dev/block/by-name/boot_b'
wc -c private/backup/boot_*.img
PART=tools/partition/partition.py
python3.12 "$PART" inspect --serial "$REC_ID"
NDK="$HOME/Library/Android/sdk/ndk/27.2.12479018"
"$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android30-clang" -static -O2 tools/partition/f2fs-shrink.c -o private/f2fs-shrink
python3.12 "$PART" plan --serial "$REC_ID" --helper private/f2fs-shrink --output private/preview
```

核对 boot 文件大小、预演中的机型、剩余安卓容量和起止 LBA。把 `private/preview` 里的 GPT 备份另存到安全位置。**只有确认备份可用且预演正确才执行下一条**。它会再次检查并要求手输设备与容量确认，随后缩容并修改 GPT。

```bash
python3.12 "$PART" apply --serial "$REC_ID" --helper private/f2fs-shrink --output private/applied
```

等到 GPT 读回成功，再重启到 Recovery，解密挂载 Data 后执行下列验证。若写入中断或读回失败，保留当前 Recovery 会话及 `private/applied` 日志，勿强制重启、格式化或盲目重试。

```bash
python3.12 "$PART" verify --serial "$REC_ID" --plan private/applied/plan.json
```

通过后先回安卓，确认文件、解锁和 b 槽启动正常。保留 `private/applied` 中的前后两套 GPT。

### 4. 刷系统盘并临时启动

进入 Bootloader Fastboot。先只读检查机型、解锁状态、当前槽位、分区容量和下载上限。

```bash
adb -s "$ADB_ID" reboot bootloader
fastboot devices
FB_ID='替换为Fastboot序列号'
python3.12 tools/darwin.py probe "$FB_ID"
```

确认检查通过。下一条会覆盖 `darwin` 上的旧系统。脚本校验整包后分片写入，Fastboot 报成功只表示写入命令完成。中断后保持在 Fastboot，排除连接问题再从第一片开始。

```bash
python3.12 tools/darwin.py flash "$FB_ID" private/darwin.img --overwrite-darwin
fastboot -s "$FB_ID" boot private/phone/boot-install.img
```

首次看到桌面后连 Wi‑Fi，打开自动校时，按需手选时区。更改一项设置后重启，回安卓再进入 Fastboot。以下命令只临时加载日常镜像，确认设置仍在、触摸和声音正常，再考虑常驻。

```bash
fastboot -s "$FB_ID" boot private/phone/boot-k140.img
```

`fastboot boot` 不会刷写 boot 槽，启动后的系统仍可写入自己的 Data。以后只更新同一套系统的内核时，跳过分区、刷系统盘和初始化步骤。

### 5. 可选双启动和回退

安卓 b 槽需已成功启动，Magisk 有 root、`/data/adb/magisk/bootctl` 和 `sgdisk` 可用。两槽底层固件须一致。参考机使用过 Magisk 31.1。先在 Magisk 从本地安装[本分支模块](dualboot/unixnu-dualboot.zip)，重启回安卓并解锁一次。

```bash
bash host-tools/install-boot.sh "$ADB_ID" private/phone --write-boot-a
```

脚本核对日常镜像、模块版本和设备，写入并读回 `boot_a`，同步模块记录及内部存储 `UniXNU/boot.img`。**这一步不会立即切槽。** 在 Magisk 的「启动 iPadOS」模块点「操作」，给 a 槽一次启动机会，下一次重启应回安卓。此分支的模块改为显式安装，按钮不会自动刷入共享目录中的新文件。安卓 OTA 后如校验不符，请停止切换。

无法启动时进 Fastboot，在已确认安卓还在 b 槽的前提下执行：

```bash
fastboot -s "$FB_ID" set_active b
fastboot -s "$FB_ID" reboot
```

要停用双启动，在安卓移除模块。仅在确认备份属于本机且与当前固件匹配时，才在 Fastboot 用 `fastboot -s "$FB_ID" flash boot_a private/backup/boot_a.img` 恢复备用槽。保留 darwin 分区不会自动归还安卓容量。不要单独回写旧 GPT。

## 构建输入

- [板级源码](UniXNU-zijin/)取自本地 `7f24565aa07bdc3718fd58c12c37ed7ca52f0f78`。K140 使用 [zijin16k_defconfig](UniXNU-zijin/configs/zijin16k_defconfig)，启动优化由 [XNU 补丁](UniXNU-zijin/patches/xnu/launch-closures-kept.patch) 和 [board.toml](UniXNU-zijin/board.toml) 中对应的 dyld 改动共同实现。旧模板中的 4K 默认值和部分规划项不能当作这次的测试结果。
- [上游清单](upstream/sources.txt) 每行列出工程相对路径、基线提交、仓库和补丁名。按这些版本准备主仓及子模块，分别在对应仓库执行 `git apply --check` 和 `git apply`。保留本地 `UniXNU-sm7325-common` 路径，按本机布局在 `UniXNU-zijin/local.toml` 设置 `[[source]]` 的 `name="sm7325"`、`kind="soc"`、`local="../UniXNU-sm7325-common"`。
- 重打包所需的 `WORK` 中要有已配置好的 UniXNU、板级目录、UEFI 工程、`host-tools/unixnu.sh`、相应 LLVM 工具、dtc、mtools 和 TianoCompress。还需要下表中的本地产物。脚本会核对 K140 版本，并在临时目录生成镜像。
- 从零编译还需要授权的 [NativeUsbDebug 实现](UniXNU-zijin/drivers/NativeUsbDebug/NOTICE)、GPU 固件、ath11k.o、SDK、21H461 绑定、根卷策略、设备固件和用户态组件。公开目录未包含完整私有构建环境、设备种子、密钥、IPSW 或 IPA。请勿使用原机的个人镜像代替这些输入。

| WORK 下的路径 | 内容 |
| --- | --- |
| `UniXNU/out/zijin/ipados-17.7.11-21H461/zijin16k/kernel/kernel.macho` | K140 预链接内核 |
| `uefi-zijin/Build/zijinPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd`、`uefi-zijin/Resources/DTBs/zijin.dtb` | UEFI 与对应设备树 |
| `system/data/data-awake.dbr` | 与内核卷 UUID 配对的初始 Data |
| `system/gpu/gpu.addon`、`system/gpu/trust.bundle` | GPU、音频、无线等运行组件和对应信任缓存 |

**本次验证范围**　原版 IPSW 重建后整包哈希与实机使用的系统盘一致，18 片离线还原一致。两份新打包的镜像已解包核对内核、设备输入和重置参数。新分区工具、分片刷写脚本和调整后的 Magisk 模块尚未在另一台手机上走完整流程。
