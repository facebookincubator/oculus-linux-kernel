ifeq ($(TARGET_DATARMNET_EXT_ENABLE), true)
ifneq ($(TARGET_BOARD_AUTO),true)
ifneq ($(TARGET_BOARD_PLATFORM),qssi)

RMNET_MEM_DLKM_PLATFORMS_LIST := pineapple
RMNET_MEM_DLKM_PLATFORMS_LIST += sun
RMNET_MEM_DLKM_PLATFORMS_LIST += parrot
RMNET_MEM_DLKM_PLATFORMS_LIST += monaco
RMNET_MEM_DLKM_PLATFORMS_LIST += canoe
RMNET_MEM_DLKM_PLATFORMS_LIST += redacted_a
RMNET_MEM_DLKM_PLATFORMS_LIST += solvang
RMNET_MEM_DLKM_PLATFORMS_LIST += vienna
RMNET_MEM_DLKM_PLATFORMS_LIST += lahaina
RMNET_MEM_DLKM_PLATFORMS_LIST += bengal
RMNET_MEM_DLKM_PLATFORMS_LIST += chora
RMNET_MEM_DLKM_PLATFORMS_LIST += malabar
RMNET_MEM_DLKM_PLATFORMS_LIST += shikra

ifeq ($(call is-board-platform-in-list, $(RMNET_MEM_DLKM_PLATFORMS_LIST)),true)
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)

LOCAL_CFLAGS := -Wno-macro-redefined -Wno-unused-function -Wall -Werror
#Enabling BAZEL
LOCAL_MODULE_DDK_BUILD := true

LOCAL_MODULE_PATH := $(KERNEL_MODULES_OUT)
LOCAL_CLANG :=true
LOCAL_MODULE := rmnet_mem.ko
LOCAL_SRC_FILES := $(wildcard $(LOCAL_PATH)/**/*) $(wildcard $(LOCAL_PATH)/*)

DLKM_DIR := $(TOP)/device/qcom/common/dlkm

include $(DLKM_DIR)/Build_external_kernelmodule.mk

endif #End of check for target
endif #End of Check for qssi target
endif #End of check for AUTO Target
endif #End of Check for datarmnet
