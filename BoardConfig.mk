DEVICE_PATH := device/xiaomi/zijin

# Inherit from sm8350-common
include device/xiaomi/sm8350-common/BoardConfigCommon.mk

# Board & OTA assert
TARGET_BOOTLOADER_BOARD_NAME := zijin
TARGET_OTA_ASSERT_DEVICE := zijin

# Partitions (measured from OS1.0.12.0.ULPCNXM)
BOARD_DTBOIMG_PARTITION_SIZE := 25165824

# Kernel: Phase 1 uses prebuilt kernel + modules from OS1.0.12.0.ULPCNXM
# Set USE_PREBUILT_KERNEL := false in Phase 2 to build from kernel/xiaomi/sm8350
USE_PREBUILT_KERNEL ?= true
ifeq ($(USE_PREBUILT_KERNEL),true)
include device/xiaomi/zijin-kernel/prebuilt-kernel.mk
else
TARGET_KERNEL_CONFIG += vendor/zijin_QGKI.config
BOOT_KERNEL_MODULES := \
    goodix_core.ko \
    hwid.ko \
    msm_drm.ko \
    xiaomi_touch.ko
BOARD_VENDOR_RAMDISK_RECOVERY_KERNEL_MODULES_LOAD := $(BOOT_KERNEL_MODULES)
endif

# Phase 1 Bring-up: Permissive SELinux (REMOVE in Phase 3)
BOARD_KERNEL_CMDLINE += androidboot.selinux=permissive

# Properties
TARGET_ODM_PROP += $(DEVICE_PATH)/odm.prop
TARGET_PRODUCT_PROP += $(DEVICE_PATH)/product.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/vendor.prop

# Security patch (aligned with OS1.0.12.0.ULPCNXM vendor build.prop)
VENDOR_SECURITY_PATCH := 2025-01-01

# Include proprietary vendor definitions
include vendor/xiaomi/zijin/BoardConfigVendor.mk
