# Build Wtech kernel drivers
ifeq ($(TARGET_BOARD_PLATFORM), vienna)
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/smc_client_driver.ko
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/smc_interface_client.ko
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/am_shared_mem.ko
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/wm_shared_mem.ko
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/rsb_rpmsg.ko
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/rsb_offload.ko
PRODUCT_PACKAGES += $(KERNEL_MODULES_OUT)/pat9401_linux_driver.ko
endif
