#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

DEVICE_PATH := device/xiaomi/zijin

# Optical UDFPS
TARGET_HAS_UDFPS := true

# Inherit from sm8350-common
include device/xiaomi/sm8350-common/BoardConfigCommon.mk

# Board
TARGET_BOOTLOADER_BOARD_NAME := zijin
TARGET_OTA_ASSERT_DEVICE := zijin

# Kernel
TARGET_KERNEL_CONFIG += vendor/zijin_QGKI.config

# Kernel modules (verified against kernel/xiaomi/sm8350 zijin_QGKI.config)
BOOT_KERNEL_MODULES := \
    adsp_loader_dlkm.ko \
    apr_dlkm.ko \
    goodix_core.ko \
    hwid.ko \
    mmhardware_sysfs_dlkm.ko \
    msm_drm.ko \
    q6_notifier_dlkm.ko \
    q6_pdr_dlkm.ko \
    qti_battery_charger_main.ko \
    snd_event_dlkm.ko \
    synaptics_tcm_core_module.ko \
    synaptics_tcm_device.ko \
    synaptics_tcm_diagnostics.ko \
    synaptics_tcm_reflash.ko \
    synaptics_tcm_spi.ko \
    synaptics_tcm_testing.ko \
    xiaomi_touch.ko
BOARD_VENDOR_RAMDISK_RECOVERY_KERNEL_MODULES_LOAD := $(BOOT_KERNEL_MODULES)

# Partitions
BOARD_DTBOIMG_PARTITION_SIZE := 25165824

# Properties
TARGET_ODM_PROP += $(DEVICE_PATH)/odm.prop
TARGET_PRODUCT_PROP += $(DEVICE_PATH)/product.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/vendor.prop

# Security patch (aligned with OS1.0.12.0.ULPCNXM vendor build.prop)
VENDOR_SECURITY_PATCH := 2025-01-01

# SELinux (zijin-specific Enforcing rules from PixelOS 14)
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor

# Include proprietary files
include vendor/xiaomi/zijin/BoardConfigVendor.mk
