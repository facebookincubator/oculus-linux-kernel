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

if [ -z "${RECOMPILE_KERNEL}" ]; then
  RECOMPILE_KERNEL=1
fi

################################################################################
# LTO is no longer supported as of r00038.1
#if [ -n "$LTO" ]; then
#  LTO_KBUILD_ARG="--lto=$LTO"
#fi


################################################################################
if [ "${RECOMPILE_ABL}" == "0" ]; then
  EXTRA_KBUILD_ARGS="--skip abl ${EXTRA_KBUILD_ARGS}"
fi

echo "ANDROID_KP_OUT_DIR: ${ANDROID_KP_OUT_DIR}"
echo "KERNEL_VARIANT: ${KERNEL_VARIANT}"
echo "KERNEL_TARGET: ${KERNEL_TARGET}"

################################################################################
# Set up recompile and copy variables
set -x
if [ ! -e "${ANDROID_KERNEL_OUT}/Image" ]; then
  COPY_NEEDED=1
fi

if [ ! -e "${ANDROID_KERNEL_OUT}/build.config" ] || \
  ! diff -q "${ANDROID_KERNEL_OUT}/build.config" "${ROOT_DIR}/build.config" ; then
  COPY_NEEDED=1
fi

if [ ! -e "${ANDROID_KP_OUT_DIR}/dist/Image" -a "${COPY_NEEDED}" == "1" ]; then
  RECOMPILE_KERNEL=1
fi
set +x

# If prepare_vendor.sh fails and nobody checked the error code, make sure the android build fails
# by removing the kernel Image which is needed to build boot.img
if [ "${RECOMPILE_KERNEL}" == "1" -o "${COPY_NEEDED}" == "1" ]; then
  rm -f ${ANDROID_KERNEL_OUT}/Image ${ANDROID_KERNEL_OUT}/vmlinux ${ANDROID_KERNEL_OUT}/System.map
fi

cp "${ROOT_DIR}/build.config" "${ANDROID_KERNEL_OUT}/build.config"

if [ "${RECOMPILE_KERNEL}" == "1" ]; then
  echo
  echo "  Recompiling kernel"
  # shellcheck disable=SC2086
  "${ROOT_DIR}/build_with_bazel.py" \
    -t "$KERNEL_TARGET" "$KERNEL_VARIANT" $LTO_KBUILD_ARG $EXTRA_KBUILD_ARGS \
    --skip abl --out_dir "${ANDROID_KP_OUT_DIR}" --cache_dir ${BAZEL_CACHE} \
    --target_build_variant "${TARGET_BUILD_VARIANT}"

  COPY_NEEDED=1
fi

################################################################################
if [ "${COPY_NEEDED}" == "1" ]; then
  if [ ! -e "${ANDROID_KP_OUT_DIR}" ]; then
    echo "!! kernel platform output directory doesn't exist. Bad path or output wasn't copied?"
    exit 1
  fi

  echo
  echo "  Preparing prebuilt folder ${ANDROID_KERNEL_OUT}"

  # QCom has invented their own prebuilt system it seems
  if [ "${RECOMPILE_MODULE}" == "1" ] && [ "${DESKTOPOS_PREBUILT}" == "1" ]; then
    echo " Prepare desktop_OS Kernel prebuilt folder"
    rm -f "${ANDROID_KERNEL_OUT}/vendor_dlkm/"*.ko "${ANDROID_KERNEL_OUT}/"vendor_dlkm/modules.*
    mkdir -p "${ANDROID_KERNEL_OUT}/vendor_dlkm"
    cp "${ANDROID_KP_OUT_DIR}/dist/"*.ko "${ANDROID_KERNEL_OUT}/vendor_dlkm"
    if [ -e "${ANDROID_KP_OUT_DIR}"/dist/vendor_dlkm.modules.blocklist ]; then
      cp "${ANDROID_KP_OUT_DIR}"/dist/vendor_dlkm.modules.blocklist \
        "${ANDROID_KERNEL_OUT}"/vendor_dlkm/modules.blocklist
    fi
    if [ -e "${ANDROID_KP_OUT_DIR}"/dist/system_dlkm.modules.blocklist ]; then
      cp "${ANDROID_KP_OUT_DIR}"/dist/system_dlkm.modules.blocklist \
        "${ANDROID_KERNEL_OUT}"/vendor_dlkm/system_dlkm.modules.blocklist
    fi
    cp "${ANDROID_KP_OUT_DIR}/dist/"*.modules.load "${ANDROID_KERNEL_OUT}"
    mv "${ANDROID_KERNEL_OUT}/vendor_boot.modules.load" \
	 "${ANDROID_KERNEL_OUT}/vendor_kernel_boot.modules.load"

    rm -rf "${ANDROID_KERNEL_OUT}/system_dlkm/"*
    rm -rf "${ANDROID_PRODUCT_OUT}/"system_dlkm*
    system_dlkm_archive="${ANDROID_KP_OUT_DIR}/dist/system_dlkm_staging_archive.tar.gz"
    if [ -e "$system_dlkm_archive" ]; then
       mkdir -p "${ANDROID_KERNEL_OUT}/system_dlkm/"
       # Unzip the system_dlkm staging tar copied from kernel_platform to system_dlkm out directory
       tar -xf "$system_dlkm_archive" -C "${ANDROID_KERNEL_OUT}/system_dlkm/"
    else
       echo "  WARNING!! No system_dlkm (second stage) modules found"
    fi
  fi

  # The DESKTOPOS_PREBUILT condition was removed from line 252, should it be removed here too?
  if [ "${RECOMPILE_MODULE}" == "1" ] && [ "${DESKTOPOS_PREBUILT}" != "1" ]; then
    first_stage_kos=$(mktemp)
    if [ -e ${ANDROID_KP_OUT_DIR}/dist/modules.load ]; then
      cat ${ANDROID_KP_OUT_DIR}/dist/modules.load | \
        xargs -L 1 basename | \
        xargs -L 1 find ${ANDROID_KP_OUT_DIR}/dist/ -name > ${first_stage_kos}
    else
      find ${ANDROID_KP_OUT_DIR}/dist/ -name \*.ko > ${first_stage_kos}
    fi

    rm -f ${ANDROID_KERNEL_OUT}/*.ko ${ANDROID_KERNEL_OUT}/modules.*
    if [ -s "${first_stage_kos}" ]; then
      cp $(cat ${first_stage_kos}) ${ANDROID_KERNEL_OUT}/
    else
      echo "  WARNING!! No first stage modules found"
    fi

    if [ -e ${ANDROID_KP_OUT_DIR}/dist/modules.blocklist ]; then
      cp ${ANDROID_KP_OUT_DIR}/dist/modules.blocklist ${ANDROID_KERNEL_OUT}/modules.blocklist
    fi

    if [ -e ${ANDROID_KP_OUT_DIR}/dist/modules.load ]; then
      cp ${ANDROID_KP_OUT_DIR}/dist/modules.load ${ANDROID_KERNEL_OUT}/modules.load
    fi

    unprotected_dlkm_kos=$(mktemp)
    if [ -e ${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.unprotectedlist ]; then
      cat ${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.unprotectedlist | \
      tr " " "\n" | xargs -L 1 basename | \
      xargs -L 1 find ${ANDROID_KP_OUT_DIR}/dist/ -name > ${unprotected_dlkm_kos}
    else
      echo "  vendor_dlkm.modules.unprotectedlist file is not found or is empty"
    fi

    system_dlkm_kos=$(mktemp)
    if [ -s ${ANDROID_KP_OUT_DIR}/dist/system_dlkm.modules.load ]; then
      xargs -L 1 -a "${ANDROID_KP_OUT_DIR}/dist/system_dlkm.modules.load" basename | \
      sed -e "s|^|${ANDROID_KP_OUT_DIR}/dist/|g" | \
      grep -v -F -f ${unprotected_dlkm_kos} > "$system_dlkm_kos"
    else
      echo "  system_dlkm_kos.modules.load file is not found or is empty"
    fi

    rm -rf ${ANDROID_KERNEL_OUT}/system_dlkm/*
    rm -rf ${ANDROID_PRODUCT_OUT}/system_dlkm*
    system_dlkm_archive="${ANDROID_KP_OUT_DIR}/dist/system_dlkm_staging_archive.tar.gz"
    if [ -e "$system_dlkm_archive" ]; then
      mkdir -p "${ANDROID_KERNEL_OUT}/system_dlkm/"
      # Unzip the system_dlkm staging tar copied from kernel_platform to system_dlkm out directory
      tar -xf "$system_dlkm_archive" -C "${ANDROID_KERNEL_OUT}/system_dlkm/"
    else
      echo "  WARNING!! No system_dlkm (second stage) modules found"
    fi

    rm -f ${ANDROID_KERNEL_OUT}/vendor_dlkm/*.ko ${ANDROID_KERNEL_OUT}/vendor_dlkm/modules.*
    second_stage_kos=$(find ${ANDROID_KP_OUT_DIR}/dist/ -name \*.ko | \
    grep -v -F -f ${first_stage_kos} -f ${system_dlkm_kos} || true)
    if [ -n "${second_stage_kos}" ]; then
      mkdir -p ${ANDROID_KERNEL_OUT}/vendor_dlkm
      cp ${second_stage_kos} ${ANDROID_KERNEL_OUT}/vendor_dlkm
      if [ -e ${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.blocklist ]; then
        cp ${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.blocklist \
          ${ANDROID_KERNEL_OUT}/vendor_dlkm/modules.blocklist
      fi

      if [ -e ${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.load ]; then
        cp ${ANDROID_KP_OUT_DIR}/dist/vendor_dlkm.modules.load \
          ${ANDROID_KERNEL_OUT}/vendor_dlkm/modules.load
      fi

      if [ -e ${ANDROID_KP_OUT_DIR}/dist/system_dlkm.modules.blocklist ]; then
        cp ${ANDROID_KP_OUT_DIR}/dist/system_dlkm.modules.blocklist \
          ${ANDROID_KERNEL_OUT}/vendor_dlkm/system_dlkm.modules.blocklist
      fi
    else
      echo "  WARNING!! No vendor_dlkm (second stage) modules found"
    fi
  fi

  if [ -e "${ANDROID_KP_OUT_DIR}/dist/board_extra_cmdline_${KERNEL_TARGET}_${KERNEL_VARIANT}" ];
  then
    cp "${ANDROID_KP_OUT_DIR}/dist/board_extra_cmdline_${KERNEL_TARGET}_${KERNEL_VARIANT}" \
      "${ANDROID_KERNEL_OUT}/extra_cmdline"
  fi

  if [ -e "${ANDROID_KP_OUT_DIR}/dist/board_extra_bootconfig_${KERNEL_TARGET}_${KERNEL_VARIANT}" ];
  then
    cp "${ANDROID_KP_OUT_DIR}/dist/board_extra_bootconfig_${KERNEL_TARGET}_${KERNEL_VARIANT}" \
      "${ANDROID_KERNEL_OUT}/extra_bootconfig"
  fi

  if [ -e "${ANDROID_KP_OUT_DIR}/dist/${KERNEL_TARGET}_${KERNEL_VARIANT}_kernel-uapi-headers.tar.gz" ];
  then
    cp "${ANDROID_KP_OUT_DIR}/dist/${KERNEL_TARGET}_${KERNEL_VARIANT}_kernel-uapi-headers.tar.gz" \
      "${ANDROID_KP_OUT_DIR}/dist/kernel-uapi-headers.tar.gz"
  fi

  rm -rf ${ANDROID_KP_OUT_DIR}/dist/Module.symvers
  rm -rf ${ANDROID_KP_OUT_DIR}/dist/Module_staging.symvers
  touch ${ANDROID_KP_OUT_DIR}/dist/Module_staging.symvers
  for each_symver in $(ls ${ANDROID_KP_OUT_DIR}/dist/*Module\.symvers);do
    cat $each_symver >> ${ANDROID_KP_OUT_DIR}/dist/Module_staging.symvers
  done
  mv ${ANDROID_KP_OUT_DIR}/dist/Module_staging.symvers ${ANDROID_KP_OUT_DIR}/dist/Module.symvers

  files=(
    "Image"
    "vmlinux"
    "System.map"
    "out_dir/.config"
    "Module.symvers"
    "kernel-uapi-headers.tar.gz"
    "build_opts.txt"
  )

  cp "${files[@]/#/${ANDROID_KP_OUT_DIR}/dist/}" ${ANDROID_KERNEL_OUT}/

  rm -rf ${ANDROID_KERNEL_OUT}/kp-dtbs
  mkdir ${ANDROID_KERNEL_OUT}/kp-dtbs
  cp ${ANDROID_KP_OUT_DIR}/dist/*.dtb* ${ANDROID_KERNEL_OUT}/kp-dtbs/

  rm -rf ${ANDROID_KERNEL_OUT}/host
  cp -r ${ANDROID_KP_OUT_DIR}/host ${ANDROID_KERNEL_OUT}/

  rm -rf "${ANDROID_KERNEL_OUT}/debug"
  debug_tar="${ANDROID_KP_OUT_DIR}/dist/${KERNEL_TARGET}_${KERNEL_VARIANT}_debug.tar.gz"
  if [ -f "$debug_tar" ]; then
    mkdir -p "${ANDROID_KERNEL_OUT}/debug"
    tar -C "${ANDROID_KERNEL_OUT}/debug" -xf "$debug_tar"
  fi

  if [ -z "${KERNEL_VARIANT}" ]; then
    KERNEL_VARIANT=${2}
    echo "$KERNEL_VARIANT" > ${ANDROID_KERNEL_OUT}/_variant
  fi

  if [ "${RECOMPILE_MODULE}" == "1" ]; then
    rm ${first_stage_kos}
    rm ${unprotected_dlkm_kos}
    rm ${system_dlkm_kos}
  fi
fi

  echo
  echo "  Preparing UAPI headers for Android"

  if [ ! -e ${ANDROID_KERNEL_OUT}/kernel-uapi-headers.tar.gz ]; then
    echo "!! Did not find exported kernel UAPI headers"
    echo "!! was kernel platform compiled with SKIP_CP_KERNEL_HDR?"
    exit 1
  fi

  rm -rf ${ANDROID_KERNEL_OUT}/kernel-uapi-headers
  mkdir ${ANDROID_KERNEL_OUT}/kernel-uapi-headers
  tar xf ${ANDROID_KERNEL_OUT}/kernel-uapi-headers.tar.gz \
      -C ${ANDROID_KERNEL_OUT}/kernel-uapi-headers

  set -x
  ${ROOT_DIR}/build/android/export_headers.py \
    ${ANDROID_KERNEL_OUT}/kernel-uapi-headers/usr/include \
    ${ANDROID_BUILD_TOP}/bionic/libc/kernel/uapi \
    ${ANDROID_KERNEL_OUT}/kernel-headers \
    arm64
  set +x
