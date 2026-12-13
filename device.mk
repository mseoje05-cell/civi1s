#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# Optical UDFPS (must be set before inheriting sm8350-common/common.mk)
TARGET_HAS_UDFPS := true

# Inherit from sm8350-common
$(call inherit-product, device/xiaomi/sm8350-common/common.mk)

# Overlays
PRODUCT_PACKAGES += \
    ApertureOverlayZijin \
    FrameworkOverlayZijin \
    SettingsOverlayZijin \
    SettingsProviderOverlayZijin \
    SystemUIOverlayZijin \
    WifiOverlayZijin

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Audio (yupikidp configs from OS1.0.12.0.ULPCNXM sku_yupik)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/audio/audio_platform_info_yupikidp.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_yupik/audio_platform_info_yupikidp.xml \
    $(LOCAL_PATH)/audio/mixer_paths_yupikidp.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_yupik/mixer_paths_yupikidp.xml \
    $(LOCAL_PATH)/audio/mixer_paths_overlay_dynamic.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_yupik/mixer_paths_overlay_dynamic.xml \
    $(LOCAL_PATH)/audio/mixer_paths_overlay_static.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_yupik/mixer_paths_overlay_static.xml \
    $(LOCAL_PATH)/audio/sound_trigger_mixer_paths_yupikidp.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_yupik/sound_trigger_mixer_paths_yupikidp.xml \
    $(LOCAL_PATH)/audio/sound_trigger_platform_info.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_yupik/sound_trigger_platform_info.xml

# Camera (SenseTime license renamed by camera.qcom.so fixup; removed from sm8350-common in PixelOS 17)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/camera_cnf.txt:$(TARGET_COPY_OUT_VENDOR)/etc/camera/camera_cnf.txt

# Sensors (UDFPS / Double-tap virtual sensors via hardware/xiaomi)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/sensors/hals.conf:$(TARGET_COPY_OUT_VENDOR)/etc/sensors/hals.conf

# WiFi Display
PRODUCT_SYSTEM_PROPERTIES += \
    vendor.sys.video.disable.ubwc=1

# WiFi firmware symlink for WCN6750 (SM7325)
PRODUCT_PACKAGES += \
    firmware_qca6750_WCNSS_qcom_cfg.ini_symlink

# Fingerprint HAL symlink for hardware/xiaomi AIDL Fingerprint service
PRODUCT_PACKAGES += \
    fingerprint.goodix_fod.default_symlink \
    vendor.xiaomi.hardware.fx.tunnel@1.0.vendor

# Call the proprietary setup
$(call inherit-product, vendor/xiaomi/zijin/zijin-vendor.mk)
