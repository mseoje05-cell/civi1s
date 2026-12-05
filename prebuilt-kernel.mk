#
# Phase 1 Prebuilt Kernel & DLKM Modules from OS1.0.12.0.ULPCNXM
# Kernel banner: Linux version 5.4.274-qgki-g07a0d7446d58
#
# Switch to source kernel build in Phase 2 by setting USE_PREBUILT_KERNEL := false
#

ZIJIN_KERNEL_PATH := device/xiaomi/zijin-kernel

# Clear source kernel variables inherited from sm8350-common
TARGET_KERNEL_SOURCE :=
TARGET_KERNEL_CONFIG :=
TARGET_KERNEL_ADDITIONAL_FLAGS :=

# Prebuilt images
TARGET_PREBUILT_KERNEL := $(ZIJIN_KERNEL_PATH)/Image
TARGET_PREBUILT_DTB := $(ZIJIN_KERNEL_PATH)/dtb.img
BOARD_PREBUILT_DTBOIMAGE := $(ZIJIN_KERNEL_PATH)/dtbo.img
BOARD_INCLUDE_DTB_IN_BOOTIMG := true

# Prebuilt kernel modules
BOARD_VENDOR_RAMDISK_KERNEL_MODULES := $(wildcard $(ZIJIN_KERNEL_PATH)/vendor_ramdisk_modules/*.ko)
BOARD_VENDOR_KERNEL_MODULES := $(wildcard $(ZIJIN_KERNEL_PATH)/vendor_modules/*.ko)
