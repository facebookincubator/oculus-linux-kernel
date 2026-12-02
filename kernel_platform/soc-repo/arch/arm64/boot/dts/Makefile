# SPDX-License-Identifier: GPL-2.0
vendor  := $(src)/vendor
ifneq "$(wildcard $(vendor)/Makefile)" ""
#	subdir-y += vendor
endif
# Key this off QCOM so Vienna will be built too
subdir-$(ARCH_QCOM) += meta
