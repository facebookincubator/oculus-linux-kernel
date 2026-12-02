#!/bin/bash

if [ -z "${MODULE_TARGET}" ]; then
    echo "No module target defined"
    exit 1
fi

DEFAULT_MODULE_PATH=meta/kernel_modules/${MODULE_TARGET}
MODULE_PATH=${MODULE_PATH:-${DEFAULT_MODULE_PATH}}

set -e

if [ -z ${ROOT_DIR+x} ]; then
  MYPATH=$(readlink -f "$0")
  MYDIR=${MYPATH%/*}
  ROOT_DIR=${MYDIR%build/kernel/android}
  ROOT_DIR=${ROOT_DIR%/}
  echo "  kernel platform root: $ROOT_DIR"
fi

source ${ROOT_DIR}/build/kernel/android/_setup_kernel_env.sh

# This needs to be handled after _setup_kernel_env.sh due to
# ANDROID_KERNEL_OUT being defined there.
MODULE_OUT_DIR=${MODULE_OUT_DIR:-${ANDROID_KERNEL_OUT}/meta}

echo "KERNEL_VARIANT: ${KERNEL_VARIANT}"
echo "KERNEL_TARGET: ${KERNEL_TARGET}"

################################################################################
# Set up recompile and copy variables
if [ ! -e "${ANDROID_KERNEL_OUT}/Image" ]; then
    echo "Kernel must be built first"
    exit 1
fi

DIST_DIR=${ROOT_DIR}/out/target/product/${KERNEL_TARGET}/kernel_prebuilts/dlkm
KLEAF_OUT=${DIST_DIR}/${MODULE_OUT_DIR}
mkdir -p ${DIST_DIR}
mkdir -p ${KLEAF_OUT}
mkdir -p ${ANDROID_KERNEL_OUT}/${MODULE_OUT_DIR}

echo "  Recompiling ${MODULE_PATH}:${MODULE_TARGET}"
(
    cd "${ROOT_DIR}"

    ./tools/bazel  --output_user_root=${BAZEL_CACHE} run \
	"//${MODULE_PATH}:${KERNEL_TARGET}_${KERNEL_VARIANT}_${MODULE_TARGET}_dist" \
        -- --destdir "${KLEAF_OUT}"
)

echo "Copying DLKM ${KLEAF_OUT} to ${ANDROID_KERNEL_OUT}/${MODULE_OUT_DIR}/"
cp -a ${KLEAF_OUT}/* ${ANDROID_KERNEL_OUT}/${MODULE_OUT_DIR}/
