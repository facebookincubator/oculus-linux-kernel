# Setup kernel_platform environment for scripts related to prepare_vendor.sh
#
# Note this script expects to be called from a script that normally has
# KERNEL_TARGET set as it's first argument (ie. redacted_c, redacted_a, etc) and
# potentially VARIANT as it's second argument (ie. gki/consolidate)

if [ -z "${ANDROID_BUILD_TOP}" ]; then
  echo "ANDROID_BUILD_TOP is not set. Have you run lunch yet?" 1>&2
  exit 1
fi

if [ -z "${ANDROID_PRODUCT_OUT}" ]; then
  echo "ANDROID_PRODUCT_OUT is not set. Have you run lunch yet?" 1>&2
  exit 1
fi

if [ -z "${TARGET_BOARD_PLATFORM}" ]; then
  echo "TARGET_BOARD_PLATFORM is not set. Have you run lunch yet?" 1>&2
  exit 1
fi

if [ -z "${ROOT_DIR}" ]; then
  echo "Calling _setup_kernel_env.sh directly is not supported" 1>&2
  exit 1
fi

if [ -z "${BAZEL_CACHE}" ]; then
  BAZEL_CACHE=${ANDROID_PRODUCT_OUT}/bazel-cache
fi
if [ ! -d "${BAZEL_CACHE}" ]; then
    mkdir -p ${BAZEL_CACHE}
fi

# rel_path <to> <from>
# Generate relative directory path to reach directory <to> from <from>
function rel_path() {
  python -c "import os.path; import sys; print(os.path.relpath(sys.argv[1], sys.argv[2]))" "$1" "$2"
}

# ANDROID_PRODUCT_OUT must exist to support prebuilts
if [ ! -d "${ANDROID_PRODUCT_OUT}" ]; then
  mkdir -p ${ANDROID_PRODUCT_OUT}
fi

if [ "${RECOMPILE_MODULE}" != "0" ]; then
  RECOMPILE_MODULE=1
fi

if [ "${RECOMPILE_DTBO}" != "0" ]; then
  RECOMPILE_DTBO=1
fi

source ${ROOT_DIR}/build/kernel/android/_get_kernel_variant.sh

# Make sure Bazel extensions are linked properly
if [ ! -f "${ROOT_DIR}/build/msm_kernel_extensions.bzl" ] && \
   [ -f "${ROOT_DIR}/soc-repo/kleaf-scripts/msm_kernel_extensions.bzl" ]; then
  echo "Creating build/msm_kernel_extensions.bzl symlink"
  ln -fs "../soc-repo/kleaf-scripts/msm_kernel_extensions.bzl" "${ROOT_DIR}/build/msm_kernel_extensions.bzl"
fi

# Create symlink to be able to build QCom DLKMs
# This would normally be created by build_module.sh when using
# Build_external_kernelmodule.mk
if [ ! -f "${ROOT_DIR}/vendor" ]; then
  echo "Creating vendor symlink"
  ln -fs "../vendor" "${ROOT_DIR}/"
fi

################################################################################
# Determine requested kernel target and variant

unset KERNEL_OUTPUT_TARGET
case "${TARGET_PRODUCT}" in
  *_vendor)
    KERNEL_OUTPUT_TARGET=${TARGET_PRODUCT}
    ;;
esac

if [ -z "${KERNEL_TARGET}" ]; then
  case "${TARGET_PRODUCT}" in
    redacted_d)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT}}
      ;;
    redacted_e)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT}}
      ;;
    redacted_f)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT}}
      ;;
    redacted_a)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT}}
      ;;
    solvang)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT}}
      ;;
    *_vendor)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT}}
      KERNEL_TARGET=${KERNEL_TARGET%*_vendor}
      ;;
    mfg_*)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT#mfg_}}
      ;;
    redacted_g)
      KERNEL_TARGET=${1:-${TARGET_PRODUCT}}
      ;;
    *)
      KERNEL_TARGET=${1:-${TARGET_BOARD_PLATFORM}}
      ;;
  esac
fi

if [ -z "${KERNEL_VARIANT}" ]; then
  KERNEL_VARIANT=${2}
fi

# HWASan instruments userspace only, so a sanitized product builds the same
# kernel as its base.
KERNEL_TARGET="${KERNEL_TARGET#hwasan_}"

case "${KERNEL_TARGET}" in
  taro)
    KERNEL_TARGET="waipio"
    ;;
  chora)
    KERNEL_TARGET="canoe"
    ;;
esac

export KERNEL_TARGET

ANDROID_OUT=${ANDROID_BUILD_TOP}/out/target/product/${KERNEL_OUTPUT_TARGET:-${KERNEL_TARGET}}

if [ "${KERNEL_VARIANT}" == "gki" ]; then
  if [ "${PLATFORM_VERSION}" -ge 16 ]; then
    echo "  WARNING!! QCom AOSP16+ kernels use perf target for gki kernels"
    echo "  WARNING!! Please switch to perf kernel target to avoid this warning"
    KERNEL_VARIANT=perf
  fi
fi

if [ -z "${KERNEL_VARIANT}" -o -n "${USE_TARGET_BUILD_VARIANT}" ]; then
  # If not explicitly set, derive the kernel variant from the Android build variant: eng builds
  # get the consolidate (debug) variant, user and userdebug get the GKI kernel.
  KERNEL_VARIANT=$(get_kernel_variant ${TARGET_BUILD_VARIANT})
  echo "Using kernel variant ${KERNEL_VARIANT} in ${TARGET_BUILD_VARIANT} build"
fi

################################################################################
# If KERNEL_VARIANT is still unset at this point, grab it from the brunch output
if [ -z "$KERNEL_VARIANT" ]; then
  KERNEL_VARIANT=$(cd "$ROOT_DIR" && source build/_setup_env.sh && echo "$VARIANT")
fi

################################################################################
# Discover where to put Android output
if [ -z "${ANDROID_KERNEL_OUT}" ]; then
  case "${KERNEL_TARGET}" in
    canoe)
      ANDROID_KERNEL_OUT=${ANDROID_BUILD_TOP}/device/qcom/${KERNEL_TARGET}-kernel
      ;;
    seraph)
      ANDROID_KERNEL_OUT=${ANDROID_BUILD_TOP}/device/qcom/${KERNEL_TARGET}-kernel
      ;;
    vienna)
      ANDROID_KERNEL_OUT=${ANDROID_BUILD_TOP}/device/qcom/${KERNEL_TARGET}-kernel
      ;;
    *)
      ANDROID_KERNEL_PREBUILTS=$(get_kernel_prebuilts_path)
      ANDROID_OUT=${ANDROID_BUILD_TOP}/out/target/product/${KERNEL_OUTPUT_TARGET:-${KERNEL_TARGET}}
      ANDROID_KERNEL_BUILD_OUT=${ANDROID_OUT}/obj/KERNEL_OBJ/kernel
      ANDROID_KERNEL_OUT=${ANDROID_OUT}/kernel_prebuilts
      rm -rf ${ANDROID_KERNEL_OUT}
      if [ "${RECOMPILE_KERNEL}x" == "1x" ]; then
	  mkdir -p ${ANDROID_KERNEL_BUILD_OUT}
	  PREBUILTS_REL_PATH=$(realpath -s --relative-to=${ANDROID_OUT} ${ANDROID_KERNEL_BUILD_OUT})
	  ln -s ${PREBUILTS_REL_PATH} ${ANDROID_KERNEL_OUT}
      else
	  echo "Creating symlink to kernel prebuilts"
	  PREBUILTS_REL_PATH=$(realpath -s --relative-to=${ANDROID_OUT} ${ANDROID_KERNEL_PREBUILTS}/${KERNEL_VARIANT})
	  ln -s ${PREBUILTS_REL_PATH} ${ANDROID_KERNEL_OUT}
      fi
  esac
else
  if [ ! -e ${ANDROID_KERNEL_OUT} ]; then
    mkdir -p ${ANDROID_KERNEL_OUT}
  fi
fi

if [ -z "${ANDROID_ABL_OUT}" ]; then
  ANDROID_ABL_PREBUILTS=$(get_abl_prebuilts_path)/abl-${TARGET_BUILD_VARIANT}
  ANDROID_ABL_BUILD_OUT=${ANDROID_OUT}/obj/KERNEL_OBJ/kernel/kernel-abl/abl-${TARGET_BUILD_VARIANT}
  ANDROID_ABL_OUT=${ANDROID_OUT}/abl_prebuilts
  rm -rf ${ANDROID_ABL_OUT}
  if [ "${RECOMPILE_ABL}x" == "1x" ]; then
    mkdir -p ${ANDROID_ABL_BUILD_OUT}
    PREBUILTS_REL_PATH=$(realpath -s --relative-to=${ANDROID_OUT} ${ANDROID_ABL_BUILD_OUT})
    ln -s ${PREBUILTS_REL_PATH} ${ANDROID_ABL_OUT}
  else
    echo "Creating symlink to abl prebuilts"
    PREBUILTS_REL_PATH=$(realpath -s --relative-to=${ANDROID_OUT} ${ANDROID_ABL_PREBUILTS})
    ln -s ${PREBUILTS_REL_PATH} ${ANDROID_ABL_OUT}
  fi
fi

# Intentionally aligned with Android's location in order to have a consistent location for output,
# This isn't necessary from technical point, but helps to avoid making Android build system
# redundantly do the same thing.
if [ -z "${ANDROID_EXT_MODULES_OUT}" ]; then
  ANDROID_EXT_MODULES_COMMON_OUT=${ANDROID_PRODUCT_OUT}/obj/DLKM_OBJ
  ANDROID_EXT_MODULES_OUT=${ANDROID_EXT_MODULES_COMMON_OUT}/kernel_platform
fi

################################################################################
# Create a build config used for this run of prepare_vendor
# Temporary KP output directory so as to not accidentally touch a prebuilt KP output folder
if [ -z "${ANDROID_KP_OUT_DIR}" ]; then
  export TEMP_KP_OUT_DIR=$(mktemp -d ${ANDROID_PRODUCT_OUT:+-p ${ANDROID_PRODUCT_OUT}})
  trap "rm -rf ${TEMP_KP_OUT_DIR}" exit
  (
    cd ${ROOT_DIR}
    OUT_DIR=${TEMP_KP_OUT_DIR} ./build/brunch ${KERNEL_TARGET} ${KERNEL_VARIANT}
  )

  ANDROID_KP_OUT_DIR="${3:-${OUT_DIR}}"
  if [ -z "${ANDROID_KP_OUT_DIR}" ]; then
    ANDROID_KP_OUT_DIR="out/msm-kernel-${KERNEL_TARGET}-${KERNEL_VARIANT}"

    if [ -n "${ANDROID_BUILD_TOP}" -a -e "${ANDROID_BUILD_TOP}/${ANDROID_KP_OUT_DIR}" ] ; then
      ANDROID_KP_OUT_DIR="${ANDROID_BUILD_TOP}/${ANDROID_KP_OUT_DIR}"
    else
      ANDROID_KP_OUT_DIR="${ROOT_DIR}/${ANDROID_KP_OUT_DIR}"
    fi
  fi

# Clean up temporary KP output directory
  rm -rf ${TEMP_KP_OUT_DIR}
  trap - EXIT
  echo "  kernel platform output: ${ANDROID_KP_OUT_DIR}"
fi
