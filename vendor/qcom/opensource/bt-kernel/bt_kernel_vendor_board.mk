# Build audio kernel driver
ifneq ($(TARGET_BOARD_AUTO),true)
  ifeq ($(TARGET_BOARD_PLATFORM), vienna)
     BT_KERNEL_DRIVER += $(KERNEL_MODULES_OUT)/spi_cnss_proto.ko
     BOARD_VENDOR_KERNEL_MODULES += $(BT_KERNEL_DRIVER)
  endif
endif
