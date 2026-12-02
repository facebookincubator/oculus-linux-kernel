# Build wear tech coproc kernel drivers
ifeq ($(TARGET_BOARD_PLATFORM), vienna)
    WTECH_KERNEL_DRIVER := $(KERNEL_MODULES_OUT)/smc_client_driver.ko
    WTECH_KERNEL_DRIVER += $(KERNEL_MODULES_OUT)/smc_interface_client.ko
    WTECH_KERNEL_DRIVER += $(KERNEL_MODULES_OUT)/am_shared_mem.ko
    WTECH_KERNEL_DRIVER += $(KERNEL_MODULES_OUT)/wm_shared_mem.ko
    WTECH_KERNEL_DRIVER += $(KERNEL_MODULES_OUT)/rsb_rpmsg.ko
    WTECH_KERNEL_DRIVER += $(KERNEL_MODULES_OUT)/rsb_offload.ko
    WTECH_KERNEL_DRIVER += $(KERNEL_MODULES_OUT)/pat9401_linux_driver.ko
    BOARD_VENDOR_KERNEL_MODULES += $(WTECH_KERNEL_DRIVER)
ifeq ($(TARGET_SUPPORT_WIFI_RECOVERY),true)
    BOARD_VENDOR_RAMDISK_KERNEL_MODULES += \
    $(KERNEL_MODULES_OUT)/smc_client_driver.ko \
    $(KERNEL_MODULES_OUT)/smc_interface_client.ko

    BOARD_VENDOR_RAMDISK_RECOVERY_KERNEL_MODULES_LOAD += \
    $(KERNEL_MODULES_OUT)/smc_client_driver.ko \
    $(KERNEL_MODULES_OUT)/smc_interface_client.ko
endif
endif
