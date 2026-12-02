# Android makefile for weartech coproc-kernel modules
LOCAL_PATH := $(call my-dir)
# Build/Package only in case of supported target
ifeq ($(TARGET_BOARD_PLATFORM), vienna)
LOCAL_PATH := $(call my-dir)
LOCAL_MODULE_DDK_BUILD := true
LOCAL_MODULE_KO_DIRS := src/smc_client_driver.ko
LOCAL_MODULE_KO_DIRS += src/smc_interface_client.ko
LOCAL_MODULE_KO_DIRS += src/am_shared_mem.ko
LOCAL_MODULE_KO_DIRS += lpi/wm_shared_mem.ko
LOCAL_MODULE_KO_DIRS += rsb/rsb_rpmsg.ko
LOCAL_MODULE_KO_DIRS += rsb/rsb_offload.ko
LOCAL_MODULE_KO_DIRS += rsb/pat9401_linux_driver.ko

WTECH_SELECT += CONFIG_MSM_SMC_CLIENT_DRIVER=m
WTECH_SELECT += CONFIG_MSM_SMC_INTERFACE_CLIENT=m
WTECH_SELECT += CONFIG_MSM_AM_SHARED_MEM=m
WTECH_SELECT += CONFIG_MSM_WM_SHARED_MEM=m
WTECH_SELECT += CONFIG_RSB_RPMSG=m
WTECH_SELECT += CONFIG_RSB_OFFLOAD=m
WTECH_SELECT += CONFIG_INPUT_PIXART_OTS_PAT9401_SWITCH=m

# This makefile is only for DLKM
ifneq ($(findstring vendor,$(LOCAL_PATH)),)

ifneq ($(findstring opensource,$(LOCAL_PATH)),)
    WTECH_BLD_DIR :=  $(abspath .)/$(BOARD_OPENSOURCE_DIR)/coproc-kernel
endif # opensource

DLKM_DIR := $(TOP)/device/qcom/common/dlkm

###########################################################
# This is set once per LOCAL_PATH, not per (kernel) module
KBUILD_OPTIONS := WTECH_KERNEL_ROOT=$(WTECH_BLD_DIR)
KBUILD_OPTIONS += $(foreach wtech_select, \
       $(WTECH_SELECT), \
       $(wtech_select))

WTECH_SRC_FILES := \
    $(wildcard $(LOCAL_PATH)/*) \
    $(wildcard $(LOCAL_PATH)/*/*) \

# Module.symvers needs to be generated as a intermediate module so that
# other modules which depend on BT platform modules can set local
# dependencies to it.

########################### Module.symvers ############################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := wtech-kernel-module-symvers
LOCAL_MODULE_STEM         := Module.symvers
LOCAL_MODULE_KBUILD_NAME  := Module.symvers
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk

# Below are for Android build system to recognize each module name, so
# they can be installed properly. Since Kbuild is used to compile these
# modules, invoking any of them will cause other modules to be compiled
# as well if corresponding flags are added in KBUILD_OPTIONS from upper
# level Makefiles.

################################ smc_client_driver ################################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := smc_client_driver.ko
LOCAL_MODULE_KBUILD_NAME  := src/smc_client_driver.ko
LOCAL_MODULE_TAGS         := optional
LOCAL_MODULE_DEBUG_ENABLE := true
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk
################################ smc_interface_client ################################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := smc_interface_client.ko
LOCAL_MODULE_KBUILD_NAME  := src/smc_interface_client.ko
LOCAL_MODULE_TAGS         := optional
LOCAL_MODULE_DEBUG_ENABLE := true
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk
################################ am_shared_mem ################################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := am_shared_mem.ko
LOCAL_MODULE_KBUILD_NAME  := src/am_shared_mem.ko
LOCAL_MODULE_TAGS         := optional
LOCAL_MODULE_DEBUG_ENABLE := true
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk
################################ wm_shared_mem ################################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := wm_shared_mem.ko
LOCAL_MODULE_KBUILD_NAME  := lpi/wm_shared_mem.ko
LOCAL_MODULE_TAGS         := optional
LOCAL_MODULE_DEBUG_ENABLE := true
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk
################################ rsb_rpmsg ################################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := rsb_rpmsg.ko
LOCAL_MODULE_KBUILD_NAME  := rsb/rsb_rpmsg.ko
LOCAL_MODULE_TAGS         := optional
LOCAL_MODULE_DEBUG_ENABLE := true
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk
################################ rsb_offload ################################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := rsb_offload.ko
LOCAL_MODULE_KBUILD_NAME  := rsb/rsb_offload.ko
LOCAL_MODULE_TAGS         := optional
LOCAL_MODULE_DEBUG_ENABLE := true
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk

################################ pat9401_linux_driver ################################
include $(CLEAR_VARS)
LOCAL_SRC_FILES           := $(WTECH_SRC_FILES)
LOCAL_MODULE              := pat9401_linux_driver.ko
LOCAL_MODULE_KBUILD_NAME  := rsb/pat9401_linux_driver.ko
LOCAL_MODULE_TAGS         := optional
LOCAL_MODULE_DEBUG_ENABLE := true
LOCAL_MODULE_PATH         := $(KERNEL_MODULES_OUT)
include $(DLKM_DIR)/Build_external_kernelmodule.mk

endif # DLKM check
endif # supported target check
