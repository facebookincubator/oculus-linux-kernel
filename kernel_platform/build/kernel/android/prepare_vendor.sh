#!/bin/bash

# Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met:
#     * Redistributions of source code must retain the above copyright
#       notice, this list of conditions and the following disclaimer.
#     * Redistributions in binary form must reproduce the above
#       copyright notice, this list of conditions and the following
#       disclaimer in the documentation and/or other materials provided
#       with the distribution.
#     * Neither the name of The Linux Foundation nor the names of its
#       contributors may be used to endorse or promote products derived
#       from this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED
# WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
# MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT
# ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
# BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
# CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
# SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
# BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
# WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
# OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
# IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
#
# Changes from Qualcomm Innovation Center are provided under the following license:
# Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause-Clear

## prepare_vendor.sh prepares kernel/build's output for direct consumption in AOSP
# - Script assumes running after lunch w/Android build environment variables available
# - Select which kernel target+variant (defconfig) to use
#    - Default target based on TARGET_PRODUCT from lunch
#    - Default variant based on corresponding target's build.config
# - Remove all Android.mk and Android.bp files from source so they don't conflict with Android's
#   Kernel Platform has same clang/gcc prebuilt projects, which both have Android.mk/Android.bp that
#   would conflict
# - Compile in-vendor-tree devicetrees
# - Overlay those devicetrees onto the kernel platform's dtb/dtbos
#
# The root folder for kernel prebuilts in Android build system is following:
# KP_OUT = device/qcom/$(TARGET_PRODUCT)-kernel
# Default boot.img kernel Image: $(KP_OUT)/Image
# All Kernel Platform DLKMs: $(KP_OUT)/*.ko
# Processed Board UAPI Headers: $(KP_OUT)/kernel-headers
# First-stage DLKMs listed in $(KP_OUT)/modules.load
#   - If not present, all modules are for first-stage init
# Second-stage blocklist listed in $(KP_OUT)/modules.blocklist
#   - If not present, no modules should be blocked
# DTBs, DTBOs, dtb.img, and dtbo.img in $(KP_OUT)/merged-dtbs/
#
# The following optional arguments can be passed to prepare_vendor.sh:
#  prepare_vendor.sh [KERNEL_TARGET [KERNEL_VARIANT [OUT_DIR]]]
#   See below for descriptions of the arguments and default behavior when unspecified.
#   Note that in order for KERNEL_VARIANT to be defined, KERNEL_TARGET must also be
#   explicitly mentioned. Similarly, in order for OUT_DIR to be mentioned,
#   KERNEL_TARGET and KERNEL_VARIANT must also be mentioned.
#
# The following environment variables are considered during execution
#   ANDROID_KERNEL_OUT - The output location to copy artifacts to.
#                        If unset, then ANDROID_BUILD_TOP and TARGET_BOARD_PLATFORM
#                        (usually set by Android's "lunch" command)
#                        are used to figure it out
#   KERNEL_TARGET      - Kernel target to use. This variable can also be the first argument
#                        to prepare_vendor.sh [KERNEL_TARGET], or is copied from
#                        BOARD_TARGET_PRODUCT
#   KERNEL_VARIANT     - Kernel target variant to use. This variable can also be the second argument
#                        to prepare_vendor.sh [KERNEL_TARGET] [KERNEL_VARIANT]. If left unset,
#                        the default kernel variant is used for the kernel target.
#   OUT_DIR            - Kernel Platform output folder for the KERNEL_TARGET and KERNEL_VARIANT.
#                        This variable can also be the third argument to
#                        prepare_vendor.sh [KERNEL_TARGET] [KERNEL_VARIANT] [OUT_DIR].
#                        If left unset, conventional locations will be checked:
#                        $ANDROID_BUILD_TOP/out/$BRANCH and $KP_ROOT_DIR/out/$BRANCH
#   DIST_DIR           - Kernel Platform dist folder for the KERNEL_TARGET and KERNEL_VARIANT
#   RECOMPILE_KERNEL   - Recompile the kernel platform
#   LTO                - Specify Link-Time Optimization level. See LTO_VALUES in kleaf/constants.bzl
#                        for list of valid values.
#   EXTRA_KBUILD_ARGS  - Arguments to pass to kernel build (build_with_bazel.py)
#   DESKTOPOS_PREBUILT - Create the QCOM kernel prebuilt path in desktop_OS when enable.
#   USE_KERNEL_BAZEL_ARTIFACTS - Keep kernel bazel diretory, which is deleted at every
#                            prepare_vendor.sh by default. This is experimental.
#
# To compile out-of-tree kernel objects and set up the prebuilt UAPI headers,
# these environment variables must be set.
# ${ANDROID_BUILD_TOP}/vendor/**/*-devicetree/
#   ANDROID_BUILD_TOP   - The root source tree folder
#   ANDROID_PRODUCT_OUT - The root output folder. Output is placed in ${OUT}/obj/DLKM_OBJ
# Currently only DTBs are compiled from folders matching this pattern:

set -e

# Use host readlink. b/348003050
MYPATH=$(readlink -f "$0")
MYDIR=${MYPATH%/*}
ROOT_DIR=${MYDIR%build/kernel/android}
ROOT_DIR=${ROOT_DIR%/}
echo "  kernel platform root: $ROOT_DIR"

# Make sure RECOMPILE_ABL is explicit set if not specified by the caller
# This must be done before calling _setup_kernel_env.sh
if [ "${RECOMPILE_ABL}" != "0" ]; then
  RECOMPILE_ABL=1
fi

# Default to RECOMPILE_KERNEL=1 if nothing is specified
if [ "${RECOMPILE_KERNEL}" != "0" ]; then
  RECOMPILE_KERNEL=1
fi

# Default to USE_KERNEL_BAZEL_ARTIFACTS=1 if nothing is specified
if [ "${USE_KERNEL_BAZEL_ARTIFACTS}" != "0" ]; then
  USE_KERNEL_BAZEL_ARTIFACTS=1
fi

if [ "${RECOMPILE_MODULE}" != "0" ]; then
  RECOMPILE_MODULE=1
fi

if [ "${RECOMPILE_DTBO}" != "0" ]; then
  RECOMPILE_DTBO=1
fi

source ${ROOT_DIR}/build/kernel/android/_setup_kernel_env.sh

################################################################################
echo
echo "  cleaning up kernel_platform tree for Android"

set -xv
set +e

# Unfortunately, "-delete" defeats "-prune", so use "rm" instead.
find "${ROOT_DIR}" \
  \( -path "${ROOT_DIR}/meta/kernel_modules" -prune -false \) -o \
  \( \( -name Android.mk -o -name Android.bp \) \
  -not -path "${ROOT_DIR}/soc-repo/Android.bp" -print0 \) |
    xargs --null -- rm -f

if [ "${DESKTOPOS_PREBUILT}" == "1" ] \
      && [ -d "${ANDROID_BUILD_TOP}/device/google/desktop/${TARGET_PRODUCT}/kernel-headers" ]; then
        find "${ANDROID_BUILD_TOP}/device/google/desktop/${TARGET_PRODUCT}/kernel-headers" \
  -name Android.bp -delete
fi
set +xv
set -e

################################################################################
# Build the kernel
if [ "${RECOMPILE_KERNEL}" == "1" ]; then
  (
    START_TIME=$(date +%s)

    set -x
    ANDROID_KERNEL_OUT=${ANDROID_KERNEL_OUT} \
    ANDROID_ABL_OUT=${ANDROID_ABL_OUT} \
    KERNEL_TARGET=${KERNEL_TARGET} \
    KERNEL_VARIANT=${KERNEL_VARIANT} \
    TARGET_BUILD_VARIANT=${TARGET_BUILD_VARIANT} \
    RECOMPILE_MODULE=${RECOMPILE_MODULE} \
    ANDROID_KP_OUT_DIR=${ANDROID_KP_OUT_DIR} \
    BAZEL_CACHE=${BAZEL_CACHE} \
    LTO=${LTO} \
    ${ROOT_DIR}/build/kernel/android/build_kernel.sh
    set +x

    END_TIME=$(date +%s)
    RUNTIME=$((END_TIME - START_TIME))
    echo "build_kernel.sh took $RUNTIME seconds"

    START_TIME=$(date +%s)

    set -x
    ANDROID_KERNEL_OUT=${ANDROID_KERNEL_OUT} \
    ANDROID_ABL_OUT=${ANDROID_ABL_OUT} \
    KERNEL_TARGET=${KERNEL_TARGET} \
    KERNEL_VARIANT=${KERNEL_VARIANT} \
    RECOMPILE_KERNEL=${RECOMPILE_KERNEL} \
    ANDROID_KP_OUT_DIR=${ANDROID_KP_OUT_DIR} \
    BAZEL_CACHE=${BAZEL_CACHE} \
    ${ROOT_DIR}/build/kernel/android/build_all_dlkms.sh
    set +x

    END_TIME=$(date +%s)
    RUNTIME=$((END_TIME - START_TIME))
    echo "build_all_dlkms.sh took $RUNTIME seconds"
  )
fi

if [ "${RECOMPILE_GBL}" == "1" ]; then
  echo
  echo "  Recompiling GBL"
  # shellcheck disable=SC2086
  "${ROOT_DIR}/build_with_bazel.py" \
    -t "$KERNEL_TARGET" "$KERNEL_VARIANT" --build_gbl \
    --out_dir "${ANDROID_KP_OUT_DIR}" --cache_dir ${BAZEL_CACHE}

  COPY_GBL_NEEDED=1
fi

################################################################################
if [ "${COPY_GBL_NEEDED}" == "1" ]; then
  ANDROID_GBL_OUT_DIR=${ANDROID_KERNEL_OUT}/kernel-gbl

  GBL_IMAGE=gbl_aarch64.efi

  # Source and destination paths
  SRC_GBL_IMAGE="out/gbl_efi/${GBL_IMAGE}"
  DST_GBL_DIR="${ANDROID_GBL_OUT_DIR}"

  # Ensure destination directory exists
  mkdir -p "${DST_GBL_DIR}"

  # Check if copy is needed
  if [ ! -e "${DST_GBL_DIR}/${GBL_IMAGE}" ] || ! diff -q "${DST_GBL_DIR}/${GBL_IMAGE}" \
      "${SRC_GBL_IMAGE}" > /dev/null; then
    cp "${ANDROID_KP_OUT_DIR}"/../gbl_efi/${GBL_IMAGE} "${DST_GBL_DIR}"/
  fi
fi

################################################################################
if [ "${RECOMPILE_ABL}" == "1" ]; then
  (
    START_TIME=$(date +%s)

    set -x
    ANDROID_KERNEL_OUT=${ANDROID_KERNEL_OUT} \
    ANDROID_ABL_OUT=${ANDROID_ABL_OUT} \
    KERNEL_TARGET=${KERNEL_TARGET} \
    KERNEL_VARIANT=${KERNEL_VARIANT} \
    RECOMPILE_ABL=${RECOMPILE_ABL} \
    BAZEL_CACHE=${BAZEL_CACHE} \
    ${ROOT_DIR}/build/kernel/android/compile_abl.sh
    set +x

    END_TIME=$(date +%s)
    RUNTIME=$((END_TIME - START_TIME))
    echo "compile_abl.sh took $RUNTIME seconds"
  )
fi
################################################################################
if [ "${RECOMPILE_MODULE}" == "1" ]; then
  (
    set -x
    ANDROID_KERNEL_OUT=${ANDROID_KERNEL_OUT} \
    ANDROID_ABL_OUT=${ANDROID_ABL_OUT} \
    ANDROID_EXT_MODULES_OUT=${ANDROID_EXT_MODULES_OUT} \
    ${ROOT_DIR}/build/kernel/android/module_setup.sh
    set +x
  )
fi

################################################################################
if [ "${RECOMPILE_DTBO}" == "1" ]; then
(
  set -x
  ANDROID_KERNEL_OUT=${ANDROID_KERNEL_OUT} \
  ANDROID_ABL_OUT=${ANDROID_ABL_OUT} \
  KERNEL_TARGET=${KERNEL_TARGET} \
  KERNEL_VARIANT=${KERNEL_VARIANT} \
  ${ROOT_DIR}/build/kernel/android/build_dtbs.sh
  set +x
)
fi

# Source must be vendor_dlkm.modules.blocklist only.
if [ -f "${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.blocklist" ]; then
  VENDOR_RAMDISK_MODULES_DIR="${ANDROID_PRODUCT_OUT}/vendor_ramdisk/lib/modules"
  if [ -d "${VENDOR_RAMDISK_MODULES_DIR}" ]; then
    mkdir -p "${VENDOR_RAMDISK_MODULES_DIR}"
    cp "${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.blocklist" \
      "${VENDOR_RAMDISK_MODULES_DIR}/modules.blocklist"
    echo "  Copied vendor_dlkm.modules.blocklist to vendor_ramdisk"
  fi
fi

if [ "${USE_KERNEL_BAZEL_ARTIFACTS}" != "1" ]; then
  # remove bazel dir to avoid build issues
  rm -rf ${ANDROID_BUILD_TOP}/kernel_platform/out/bazel
fi

# Remove bazel-cache for incremental builds for Desktop OS
if [ "${RECOMPILE_MODULE}" == "1" ] && [ "${DESKTOPOS_PREBUILT}" == "1" ]; then
    KP_OUT_DIR="${ANDROID_BUILD_TOP}/bazel-cache/"

    if [ -d "${KP_OUT_DIR}" ]; then
        echo "Cleaning Bazel Cache for incremental builds..."
        chmod -R 0755 "${KP_OUT_DIR}"

        # Remove METADATA and TEST_MAPPING files inside Bazel Cache
        find "${KP_OUT_DIR}" \( -name METADATA -o -name TEST_MAPPING \) -delete
    fi
fi

# Genarate fit image for Desktop Image
if [ "${DESKTOPOS_PREBUILT}" == "1" ]; then
    TOP="${ANDROID_BUILD_TOP}"
    ITS="${TOP}/vendor/google/desktop/dev/kernel/build_fit_image_desktop/generate-its-script.sh"

    # Run fdtoverlay to generate new dtb
    fdtoverlay -v -i "${ANDROID_KERNEL_OUT}/dtbs/x1e80100.dtb" \
      "${ANDROID_KERNEL_OUT}/dtbs/x1e80100-crd-overlay.dtbo" \
        -o "${ANDROID_KERNEL_OUT}/dtbs/x1e80100-crd.dtb"

    # Generate FIT image using script and dtc
    "${ITS}" -a arm64 -c lz4 -d "${ANDROID_KERNEL_OUT}/dtbs" \
      "${ANDROID_KERNEL_OUT}/Image" x1e80100-crd.dtb \
        | dtc -I dts -O dtb -p 1024 > "${ANDROID_KERNEL_OUT}/Image.fit"

    # Move Image.fit to Image
    mv "${ANDROID_KERNEL_OUT}/Image.fit" \
      "${ANDROID_KERNEL_OUT}/Image"
fi
