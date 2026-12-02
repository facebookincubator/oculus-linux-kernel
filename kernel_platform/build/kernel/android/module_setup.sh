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

echo
echo "  setting up Android tree for compiling modules"
(
  cd ${ROOT_DIR}
  set -x
  OUT_DIR=${ANDROID_EXT_MODULES_OUT} \
  KERNEL_KIT=${ANDROID_KERNEL_OUT} \
  RECOMPILE_MODULE=${RECOMPILE_MODULE} \
  ./build/build_module.sh
  set +x
)

if [ "${RECOMPILE_KERNEL}" != "1" ]; then
(
  cd ${ANDROID_PRODUCT_OUT}
  if [ -f "kernel" -o -f "boot.img" -o -f "vendor_boot.img" ]; then
    echo "Artifacts of previous boot images found at:"
    echo "  ${ANDROID_PRODUCT_OUT}!"
    echo "Deleting to force regeneration of boot images"
    set -x
    pwd
    rm -rf vendor_ramdisk/lib/modules kernel vendor_dlkm system_dlkm kernel vendor_boot.img boot.img vendor-bootconfig.img  obj/PACKAGING/vendor_boot_intermediates obj/PACKAGING/vendor_ramdisk_recovery_module_list_intermediates obj/PACKAGING/system_dlkm_intermediates obj/PACKAGING/vendor_dlkm_intermediates obj/PACKAGING/depmod_*
    set +x
  fi
)
fi
