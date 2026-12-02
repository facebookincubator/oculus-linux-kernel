# SPDX-License-Identifier: GPL-2.0

# add-overlay defines the target with following naming convention:
# <base>-<board>-dtbs = base.dtb board.dtbo
#
# Combined dtb target is also generated using the fdt_overlay tool.
# dtb-y += <base>-<board>.dtb

DTC_INCLUDE += $(PWD)/meta/devicetree/audio
DTC_INCLUDE += $(PWD)/meta/devicetree/camera

add-overlays = $(foreach o,$1,$(foreach b,$2,$(eval $(basename $b)-$(basename $o)-dtbs = $b $o) $(basename $b)-$(basename $o).dtb))





SOLVANG_BASE_DTB += solvang.dtb

SOLVANG_BOARDS += \
		 solvang-sip-overlay.dtbo \
		 solvang-sip2-overlay.dtbo \
		 solvang-ff-proto0.0.0-overlay.dtbo \
		 solvang-ff-proto0.1.0-overlay.dtbo \
		 solvang-ff-proto1.0.0-overlay.dtbo \
		 solvang-ff-proto1.1.0-overlay.dtbo \
		 solvang-ned-proto0.1.0-overlay.dtbo \
		 solvang-ned-proto0.1.1-overlay.dtbo \
		 solvang-ff-proto1.1.1-overlay.dtbo \
		 solvang-ff-proto1.1.2-overlay.dtbo \
		 solvang-ned-proto1.0.0-overlay.dtbo \
		 solvang-ned-proto1.0.1-overlay.dtbo \
		 solvang-ned-proto1.0.2-overlay.dtbo \
		 solvang-benchtop-proto0.1-overlay.dtbo \
		 solvang-benchtop-proto1.0.0-overlay.dtbo \
		 solvang-benchtop-proto1.0.1-overlay.dtbo \
		 solvang-benchtop-evt1.0.0-overlay.dtbo \
		 solvang-ned-evt1.0.0-overlay.dtbo \
		 solvang-ff-evt1.0.0-overlay.dtbo \
		 solvang-ff-evt1.0.1-overlay.dtbo \
		 solvang-ff-evt1.0.2-overlay.dtbo \
		 solvang-ff-evt1.0.3-overlay.dtbo \
		 solvang-smt-dvt-overlay.dtbo \
		 solvang-ff-dvt1.0.0-overlay.dtbo \
		 solvang-ff-dvt1.0.1-overlay.dtbo \
		 solvang-ff-dvt1.0.2-overlay.dtbo \
		 solvang-ned-dvt1.0.0-overlay.dtbo \
		 solvang-ned-dvt1.0.1-overlay.dtbo \
		 solvang-ned-dvt1.0.2-overlay.dtbo \
		 solvang-ff-pvt1.0.0-overlay.dtbo

solvang-dtb-$(CONFIG_SOLVANG) += \
	$(call add-overlays, $(SOLVANG_BOARDS),$(SOLVANG_BASE_DTB))

solvang-overlays-dtb-$(CONFIG_SOLVANG) += $(SOLVANG_BOARDS) $(SOLVANG_BASE_DTB)
dtb-y += $(solvang-dtb-y)

always-y        := $(dtb-y)
subdir-y        := $(dts-dirs)
clean-files     := *.dtb *.dtbo
