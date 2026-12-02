# Build BT kernel drivers
#PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/btpower.ko
#PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/radio-i2c-rtc6226-qca.ko
ifeq ($(TARGET_BOARD_PLATFORM), vienna)
#PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/btfmcodec.ko
#PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/btfm_slim_codec.ko
#PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/bt_fm_swr.ko
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/spi_cnss_proto.ko
else
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/bt_fm_slim.ko
endif
