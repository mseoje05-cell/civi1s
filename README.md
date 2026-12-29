# 小米 Civi 1S 上的 iPadOS 17.7.11 · K175

**zijin · SM7325 · Adreno 642L · UniXNU 16 KiB · 21H461**

可以进桌面、触控滑动、连 Wi‑Fi、看视频、熄屏听歌。设置列表比短视频信息流流畅，抖音冷启动仍有明显等待。蜂窝、蓝牙和 NFC 不可用，建议把安卓留作主系统。

> [!IMPORTANT]
> 这是实验性移植的源码和安装工具。**只有本仓库和 IPSW 还不能启动。** 用原版 IPSW 可在 Mac 上生成与实机一致的系统盘。生成启动镜像还需要本地 K175 构建目录。先完成下文第 1、2 步，拿到三份镜像再考虑改分区。
>
> 示例限 **256 GB Civi 1S、安卓在 b 槽**。其他机型、容量和分区布局请勿套用。首次分区会缩小安卓文件系统，失败可能丢失全部数据。不要把系统盘写到安卓的 `userdata`，也不要用其他手机的 GPT、校准数据或启动镜像。

## K175 更新

这一版缩短 App 启动时间，对所有用到 Metal 的 App 生效。已写入参考机的 `boot_a` 并正常启动，还没有长期使用。

- Turnip 驱动库里有 5571 个没有实现的弱符号，每个 App 加载它时 dyld 都要逐个查找，主线程跟着等 0.7 到 1 秒。[gpu-nothrow.py](host-tools/gpu-nothrow.py) 现在打包时去掉这些绑定。
- 参考机上从点开到首帧（换内核后第二次起）：微信约 3.9 秒降到 2.6 秒，酷安约 1.8 秒降到 1.3 秒，B 站和 QQ 音乐基本不变。旧版的微信和酷安各只有一次有效数据，幅度仅供参考。
- 新增 USB 调试命令 `launch MS NAME`，每毫秒记录各核在跑什么、App 主线程在等什么。它依赖未公开的 NativeUsbDebug 实现。
- 换新内核后，每个 App 第一次打开要重建 dyld 索引，会多花几秒，之后重启也不用再重建。

文件名 `boot-k154.img` 沿用，工具按 K175 的内核校验。

## K174 更新

这一版改滑动和切换动画，对所有 App 生效。还没有长期使用。

- 打开 App 的第一帧：图片贴图不再先清零，共享画面放到后台导入，大图分条拷贝不再每次新建线程。参考机上这一帧的录制时间从约 47 ms 降到约 30 ms。
- 屏幕帧用两个线程并行编码，异步画面另用一个线程。App 切换时窗口内容每秒重画 30 次，卡片动画仍是 120 Hz。
- 手指滑动时触控每 1 ms 查一次，画好的帧立即送显。
- 解码后的照片按 64 字节对齐，Adreno 可以直接采样。
- 已知问题：打开和退出 App 仍会掉几帧到十几帧，B 站信息流的掉帧主要来自 App 自己的主线程。

改动在[板级源码](UniXNU-zijin/)、[AdrenoMetal 补丁](upstream/AdrenoMetal.patch)（新增 `0046`–`0048`）和 [t733-core 补丁](upstream/t733-core.patch)。

## K154 源码

- 电源键和音量上键同时按下可截屏。录屏支持 H.264 和 HEVC 硬件编码。
- [板级配置](UniXNU-zijin/board.toml) 修复小核读取 Objective-C 方法缓存时的竞争，并关闭 Spotlight 的图像分析预加载。偶发闪退仍需长期观察。
- [AdrenoMetal 补丁](upstream/AdrenoMetal.patch) 包含 `0045`，补充对旧编译器和带调试信息的 Metal 库的支持。

参考机曾从 `boot_a` 启动 K154。下方新机安装流程尚未在另一台设备上完整验证。Data 卷没有原生设备的数据保护，且启用了 USB 调试，请勿存放敏感资料。

## 滚动帧率排查

K154 的 `sheng-vsync=120` 是目标节拍。浮层的读数无法单独说明面板、合成器或 App 各自的帧率。已有 K154 的 `gpu` 日志就可以在电脑上运行 `python3.12 tools/frame-profile.py private/gpu.log --last 180`。详见[采集步骤与结果解读](UniXNU-zijin/package/ZijinDisplay/README-NativeMobileDisplay.md#k154-滚动测试)。

驱动改动需要重新构建内核才能在手机上生效。请保留原有校验。

## 新手机刷入

### 1. 先在 Mac 上生成系统盘

需要 macOS、Python 3.11 以上（下例用 3.12）、Git、Android platform-tools。先留出至少 25 GB 临时空间，设备备份和编译目录另计。准备自己取得的 `iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw`。脚本校验整包，其他版本不可混用。

```bash
git clone --single-branch --branch ipados-17.7.11-k154 https://github.com/mseoje05-cell/civi1s.git civi1s-ipados-k154
cd civi1s-ipados-k154
umask 077
mkdir -p private/phone
IPSW="$HOME/Downloads/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw"
python3.12 tools/darwin.py build "$IPSW" private/darwin.img
```

[系统盘生成器](tools/darwin.py) 从 IPSW 提取 OS 和 SystemOS。OS 解压时直接写入待校验的镜像，省去约 6.08 GB 的中间文件及其读回。生成两张 VerifiedRoot 哈希表并校验整包后，才会保存到目标路径。已有文件可用 `python3.12 tools/darwin.py check private/darwin.img`。

在仓库根目录执行 `python3.12 -m unittest discover -v` 可用合成数据测试镜像生成和校验流程，无需 IPSW 或手机。测试模拟了 macOS 的 LZFSE 解压接口。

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
(cd private/phone && shasum -a 256 -c boot-k154.sha256)
```

[打包工具](tools/pack-phone.py) 需要同级的 K175 本地工程，详见[构建输入](#构建输入)。它为新机生成并保存独立的平台种子和本地管理的 Wi‑Fi MAC，替换校准包。请离线保留整个 `private/phone`，后续更新沿用。不要提交该目录。

| 文件 | 用途 |
| --- | --- |
| `private/darwin.img` | 首装时写入独立的 `darwin` 分区 |
| `private/phone/boot-install.img` | **仅首次临时启动一次**。带 `data-reset=1`，会重建 iPadOS Data、清除已有 App 和设置 |
| `private/phone/boot-k154.img` | 日常启动、后续验证、写入 `boot_a` 均用它 |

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
fastboot -s "$FB_ID" boot private/phone/boot-k154.img
```

`fastboot boot` 不会刷写 boot 槽，启动后的系统仍可写入自己的 Data。以后只更新同一套系统的内核时，跳过分区、刷系统盘和初始化步骤。

### 5. 可选双启动和回退

安卓 b 槽需已成功启动，Magisk 有 root、`/data/adb/magisk/bootctl` 和 `sgdisk` 可用。两槽底层固件须一致。参考机使用过 Magisk 31.1。本分支只带[模块源码](dualboot/module/)。先在仓库根目录打包，复制 ZIP 到手机，在 Magisk 本地安装后重启回安卓并解锁一次。

```bash
(cd dualboot/module && zip -X ../unixnu-dualboot.zip action.sh customize.sh module.prop)
```

然后在 Mac 执行下面的安装命令。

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

振动波形固件需自行提供。将本机 `/vendor/firmware/aw8622x_haptic.bin` 保存到 `private/phone/`，编译前在仓库根目录生成本地头文件。

```bash
xxd -i -n waveforms private/phone/aw8622x_haptic.bin | sed -e 's/^unsigned char/static const uint8_t/' -e '/^unsigned int waveforms_len/d' > UniXNU-zijin/package/ZijinHaptic/aw8622x_waveforms.h
```

- [板级源码](UniXNU-zijin/)取自本地 `cc48d3200f5262d2128c4ee883df2c86b9f3efdf`。K175 使用 [zijin16k_defconfig](UniXNU-zijin/configs/zijin16k_defconfig)，启动优化由 [XNU 补丁](UniXNU-zijin/patches/xnu/launch-closures-kept.patch) 和 [board.toml](UniXNU-zijin/board.toml) 中对应的 dyld 改动共同实现。旧模板中的 4K 默认值和部分规划项不能当作这次的测试结果。
- [上游清单](upstream/sources.txt) 每行列出工程相对路径、基线提交、仓库和补丁名。按这些版本准备主仓及子模块，分别在对应仓库执行 `git apply --check` 和 `git apply`。保留本地 `UniXNU-sm7325-common` 路径，按本机布局在 `UniXNU-zijin/local.toml` 设置 `[[source]]` 的 `name="sm7325"`、`kind="soc"`、`local="../UniXNU-sm7325-common"`。
- 重打包所需的 `WORK` 中要有已配置好的 UniXNU、板级目录、UEFI 工程、`host-tools/unixnu.sh`、相应 LLVM 工具、dtc、mtools 和 TianoCompress。还需要下表中的本地产物。脚本会核对 K175 版本，并在临时目录生成镜像。
- 从零编译还需要授权的 [NativeUsbDebug 实现](UniXNU-zijin/drivers/NativeUsbDebug/NOTICE)、GPU 固件、ath11k.o、SDK、21H461 绑定、根卷策略、设备固件和用户态组件。公开目录未包含完整私有构建环境、设备种子、密钥、IPSW 或 IPA。请勿使用原机的个人镜像代替这些输入。

| WORK 下的路径 | 内容 |
| --- | --- |
| `UniXNU/out/zijin/ipados-17.7.11-21H461/zijin16k/kernel/kernel.macho` | K175 预链接内核 |
| `uefi-zijin/Build/zijinPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd`、`uefi-zijin/Resources/DTBs/zijin.dtb` | UEFI 与对应设备树 |
| `system/data/data-awake.dbr` | 与内核卷 UUID 配对的初始 Data |
| `system/gpu/gpu.addon`、`system/gpu/trust.bundle` | GPU、音频、无线等运行组件和对应信任缓存 |
