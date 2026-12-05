#
# Phase 1 Prebuilt Kernel & DLKM Modules from OS1.0.12.0.ULPCNXM
# Kernel banner: Linux version 5.4.274-qgki-g07a0d7446d58
#
# Switch to source kernel build in Phase 2 by setting USE_PREBUILT_KERNEL := false
#

ZIJIN_KERNEL_PATH := device/xiaomi/zijin-kernel

# Build note: Run `export INLINE_KERNEL_BUILDING=true` AFTER `breakfast zijin userdebug` so QCOM Make/Soong modules resolve generated_kernel_headers.
# Force prebuilt kernel while keeping TARGET_KERNEL_SOURCE intact for generated_kernel_includes
TARGET_FORCE_PREBUILT_KERNEL := true

# Prebuilt images
TARGET_PREBUILT_KERNEL := $(ZIJIN_KERNEL_PATH)/Image
BOARD_PREBUILT_DTBIMAGE_DIR := $(ZIJIN_KERNEL_PATH)/dtb
BOARD_PREBUILT_DTBOIMAGE := $(ZIJIN_KERNEL_PATH)/dtbo.img
BOARD_INCLUDE_DTB_IN_BOOTIMG := true

# Prebuilt kernel modules
BOARD_VENDOR_RAMDISK_KERNEL_MODULES := $(wildcard $(ZIJIN_KERNEL_PATH)/vendor_ramdisk_modules/*.ko)
BOARD_VENDOR_KERNEL_MODULES := $(wildcard $(ZIJIN_KERNEL_PATH)/vendor_modules/*.ko)

# Module load order from stock modules.load (filtered against available .ko files)
_ZIJIN_RAMDISK_KO_NAMES := $(notdir $(BOARD_VENDOR_RAMDISK_KERNEL_MODULES))
_ZIJIN_VENDOR_KO_NAMES := $(notdir $(BOARD_VENDOR_KERNEL_MODULES))

BOARD_VENDOR_RAMDISK_KERNEL_MODULES_LOAD := $(filter $(_ZIJIN_RAMDISK_KO_NAMES),$(notdir $(shell cat $(ZIJIN_KERNEL_PATH)/vendor_ramdisk_modules/modules.load 2>/dev/null)))
BOARD_VENDOR_KERNEL_MODULES_LOAD := $(filter $(_ZIJIN_VENDOR_KO_NAMES),$(notdir $(shell cat $(ZIJIN_KERNEL_PATH)/vendor_modules/modules.load 2>/dev/null)))
