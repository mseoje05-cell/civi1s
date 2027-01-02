#!/system/bin/sh
# iOS 17 (UniXNU) from the slot Android does not run from, once. The slot gets a single try and is never marked good, so the
# bootloader goes back to Android's at the reboot after it. (As UniXNU-Dizi-Ruan's dualboot/ksu-module does it.)
#   action.sh        switch;   action.sh check   only look: nothing is written, no reboot
D=${0%/*}; B=/data/adb/magisk/bootctl; N=/dev/block/by-name; NEW=/data/local/tmp/zijin-ios17.img
die() { echo "! $*"; exit 1; }
sum() { head -c "$2" "$1" | sha256sum | cut -d' ' -f1; }

[ "$(getprop ro.product.device)" = zijin ] || die "只支持 Civi 1S (zijin)"
[ "$(getprop ro.boot.slot_suffix)" = _b ] || die "安卓必须位于 b 槽"
[ "$(blockdev --getsize64 "$N/darwin")" = 85899325440 ] || die "darwin 分区大小不匹配"
[ "$(head -c 8 "$N/darwin")" = SHNGROOT ] || die "请先准备并验证 darwin 系统盘"
[ -x "$B" ] && command -v sgdisk >/dev/null || die "需要 Magisk bootctl 和 sgdisk"
own=b; to=a; n=0; back=1
echo "- 安卓在 $own 槽，iOS 17 用 $to 槽"
"$B" is-slot-marked-successful $back >/dev/null && "$B" is-slot-bootable $back >/dev/null || die "安卓的槽没有标记为正常，切过去会回不来"

# The other slot brings its own firmware, from the first loader on. Only the same as Android's is known to start this phone.
differ=
echo "- 检查两个槽的固件"
for p in xbl xbl_config abl tz hyp aop aop_config cpucp shrm devcfg keymaster uefisecapp qupfw featenabler imagefv multiimgoem; do
	[ -e $N/${p}_$own ] || continue
	cmp -s $N/${p}_a $N/${p}_b || differ="$differ $p"
done
[ -z "$differ" ] || die "两个槽的固件不一样，切过去可能开不了机，已停止：$differ"
echo "- 两个槽的底层固件一致"

boot=$(readlink -f $N/boot_$to); [ -b "$boot" ] || die "找不到 boot_$to"
if [ "$1" = install ]; then
    [ -d /data/media/0/Android ] || die "请先解锁安卓"
    [ -f "$NEW" ] && [ -n "$2" ] || die "请通过 install-boot.sh 安装"
    size=$(stat -c %s "$NEW")
    [ "$size" -le "$(blockdev --getsize64 "$boot")" ] || die "启动镜像过大"
    [ "$(head -c 8 "$NEW")" = 'ANDROID!' ] || die "启动镜像格式不对"
    want=$2
    [ "$(sum "$NEW" "$size")" = "$want" ] || die "传输校验失败"
    echo "- 写入 boot_a"
    dd if="$NEW" of="$boot" bs=1048576 conv=fsync || die "写入失败"
    [ "$(sum "$boot" "$size")" = "$want" ] || die "boot_a 读回校验失败"
    shared=/data/media/0/UniXNU
    mkdir -p "$shared" && cp "$NEW" "$shared/boot.img" || die "同步内部存储失败"
    chown media_rw:media_rw "$shared" "$shared/boot.img"
    [ "$(sum "$shared/boot.img" "$size")" = "$want" ] || die "内部存储校验失败"
    echo "$size $want" > "$D/image" || die "模块记录更新失败"
    rm -f "$NEW"
    sync
    echo "- boot_a、内部存储与模块记录已同步，未切换系统"
    exit 0
fi
[ -f "$D/image" ] || die "请先通过 install-boot.sh 安装日常启动镜像"
read -r size want < "$D/image"
[ "$(sum "$boot" "$size")" = "$want" ] || die "boot_a 与记录不符，停止切换"
[ "$1" = check ] && { echo "- 检查通过，未写入"; exit 0; }

disk=${boot%%[0-9]*}; part=${boot#"$disk"}
undo() { echo "! $*"; "$B" set-active-boot-slot $back && "$B" mark-boot-successful && echo "- 已改回安卓的槽，没有重启"; exit 1; }
"$B" set-active-boot-slot $n || undo "切换槽位失败"
sgdisk --attributes="$part":set:51 --attributes="$part":clear:52 --attributes="$part":clear:53 --attributes="$part":clear:54 "$disk" >/dev/null 2>&1 || undo "设不了启动次数"
flags=$(sgdisk --info="$part" "$disk" | sed -n 's/^Attribute flags: //p')
case $flags in 000F*) ;; *) undo "启动标志不对：$flags";; esac   # first choice, active, one try, not marked good
echo "- 正在重启进 iOS 17；下次重启回到安卓"; sync; sleep 2
reboot
