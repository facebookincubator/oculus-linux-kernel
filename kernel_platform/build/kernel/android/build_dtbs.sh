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

source ${ROOT_DIR}/build/kernel/android/_setup_kernel_env.sh

ANDROID_TO_KP=$(rel_path ${ROOT_DIR} ${ANDROID_BUILD_TOP})
KP_TO_ANDROID=$(rel_path ${ANDROID_BUILD_TOP} ${ROOT_DIR})
if [[ "${ANDROID_TO_KP}" != "kernel_platform" ]] ; then
  echo "!! Kernel platform source is currently only supported to be in ${ANDROID_BUILD_TOP}/kernel_platform"
  echo "!! Move kernel platform source or try creating a symlink."
  exit 1
fi


if [ "${KERNEL_TARGET}" == "vienna" ]; then
  DEVICETREE_FOLDERS="vendor/qcom"

  echo
  echo "  Compiling vendor devicetree overlays"
  for project in $(cd ${ANDROID_BUILD_TOP} && find -L ${DEVICETREE_FOLDERS} -maxdepth 3 -type d -name "*-devicetree")
  do
    if [ ! -e "${project}/Makefile" ]; then
      echo "${project} does not have expected build configuration files, skipping..."
      continue
    fi

    echo "Building ${project}"

    (
      set -x
      cd ${ROOT_DIR}
      OUT_DIR=${ANDROID_EXT_MODULES_OUT} \
      EXT_MODULES="${KP_TO_ANDROID}/${project}" \
      KERNEL_KIT=${ANDROID_KERNEL_OUT} \
      ./build/build_module.sh dtbs
      set +x
    )
  done
fi

################################################################################
echo
echo "  Merging vendor devicetree overlays"

rm -rf ${ANDROID_KERNEL_OUT}/dtbs
mkdir ${ANDROID_KERNEL_OUT}/dtbs

(
  cd ${ROOT_DIR}
  OUT_DIR=${ANDROID_EXT_MODULES_OUT} ./build/android/merge_dtbs.sh \
  ${ANDROID_KERNEL_OUT}/kp-dtbs \
  ${ANDROID_EXT_MODULES_COMMON_OUT} \
  ${ANDROID_KERNEL_OUT}/dtbs
)
