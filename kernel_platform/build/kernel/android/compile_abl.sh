#!/bin/bash

set -e

# Use host readlink. b/348003050
if [ -z ${ROOT_DIR+x} ]; then
  MYPATH=$(readlink -f "$0")
  MYDIR=${MYPATH%/*}
  ROOT_DIR=${MYDIR%build/kernel/android}
  ROOT_DIR=${ROOT_DIR%/}
  echo "  kernel platform root: $ROOT_DIR"
fi

# If calling compile_abl.sh we assume we actually want to build abl
RECOMPILE_ABL=1

source ${ROOT_DIR}/build/kernel/android/_setup_kernel_env.sh

################################################################################
# Make sure Bazel extensions are linked properly
if [ ! -f "${ROOT_DIR}/build/abl_extensions.bzl" ] \
      && [ -f "${ROOT_DIR}/bootable/bootloader/edk2/abl_extensions.bzl" ]; then
  ln -fs "../bootable/bootloader/edk2/abl_extensions.bzl" "${ROOT_DIR}/build/abl_extensions.bzl"
fi

# Set up recompile and copy variables for edk2
ANDROID_ABL_OUT_DIR=${ANDROID_ABL_OUT}

if [ "${KERNEL_TARGET}" == "autogvm" ]; then
  ABL_IMAGE=LinuxLoader.efi
else
  ABL_IMAGE=unsigned_abl.elf
fi

if [ ! -e "${ANDROID_ABL_OUT_DIR}/abl-${TARGET_BUILD_VARIANT}/${ABL_IMAGE}" ] || \
    ! diff -q "${ANDROID_ABL_OUT_DIR}/abl-${TARGET_BUILD_VARIANT}/${ABL_IMAGE}" \
  "${ANDROID_KP_OUT_DIR}/dist/unsigned_abl_${TARGET_BUILD_VARIANT}.elf" ; then
  COPY_ABL_NEEDED=1
fi

if [ "${COPY_ABL_NEEDED}" == "1" ]; then
  rm -rf ${ANDROID_ABL_OUT_DIR}/abl-${TARGET_BUILD_VARIANT}
fi

################################################################################
if [ -n "${TARGET_BUILD_VARIANT}" ] && \
   [ "${KERNEL_TARGET}" != "autogvm" ]; then
  echo
  echo "  Recompiling edk2"
    (
      cd "${ROOT_DIR}"

      ./tools/bazel run \
        --"//bootable/bootloader/edk2:target_build_variant=${TARGET_BUILD_VARIANT}" \
        "//soc-repo:${KERNEL_TARGET}_${KERNEL_VARIANT}_abl_dist" \
        -- --dist_dir "${ANDROID_KP_OUT_DIR}/dist" # --cache_dir ${BAZEL_CACHE}
    )

  COPY_ABL_NEEDED=1
fi

################################################################################
if [ "${COPY_ABL_NEEDED}" == "1" ]; then
  ABL_BUILD_VARIANT=("${TARGET_BUILD_VARIANT}")
  [ -z "${ABL_BUILD_VARIANT}" ] && ABL_BUILD_VARIANT=("userdebug" "user")
  for variant in "${ABL_BUILD_VARIANT[@]}"
  do
    if [ "${KERNEL_TARGET}" == "autogvm" ]; then
      file_list="LinuxLoader_${variant}.debug LinuxLoader_${variant}.efi"
    else
      file_list="LinuxLoader_${variant}.debug unsigned_abl_${variant}.elf"
    fi
    for file in ${file_list}; do
      if [ -e ${ANDROID_KP_OUT_DIR}/dist/${file} ]; then
        FILE_NAME=$(echo ${file} | sed 's/_'${variant}'//g')
        cp ${ANDROID_KP_OUT_DIR}/dist/${file} ${ANDROID_ABL_OUT_DIR}/${FILE_NAME}
      fi
    done
  done
fi
