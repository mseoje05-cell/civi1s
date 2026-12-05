# Fallback pure-LineageOS 21 product makefile for Phase 1 hardware bring-up
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

$(call inherit-product, device/xiaomi/zijin/device.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

PRODUCT_BRAND := Xiaomi
PRODUCT_DEVICE := zijin
PRODUCT_MANUFACTURER := Xiaomi
PRODUCT_MODEL := 2109119BC
PRODUCT_NAME := lineage_zijin

PRODUCT_GMS_CLIENTID_BASE := android-xiaomi

PRODUCT_SYSTEM_NAME := zijin
PRODUCT_SYSTEM_DEVICE := zijin

PRODUCT_BUILD_PROP_OVERRIDES += \
    PRIVATE_BUILD_DESC="zijin-user 13 RKQ1.211001.001 V816.0.12.0.ULPCNXM release-keys" \
    TARGET_DEVICE=$(PRODUCT_SYSTEM_DEVICE) \
    TARGET_PRODUCT=$(PRODUCT_SYSTEM_NAME)

BUILD_FINGERPRINT := Xiaomi/zijin/zijin:13/RKQ1.211001.001/V816.0.12.0.ULPCNXM:user/release-keys
