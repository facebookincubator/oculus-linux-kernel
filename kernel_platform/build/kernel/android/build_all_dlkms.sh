#!/bin/bash

set -e

if [ -z ${ROOT_DIR+x} ]; then
  MYPATH=$(readlink -f "$0")
  MYDIR=${MYPATH%/*}
  ROOT_DIR=${MYDIR%build/kernel/android}
  ROOT_DIR=${ROOT_DIR%/}
  echo "  kernel platform root: $ROOT_DIR"
fi

source ${ROOT_DIR}/build/kernel/android/_setup_kernel_env.sh

################################################################################
# Set up recompile and copy variables
if [ ! -e "${ANDROID_KERNEL_OUT}/Image" ]; then
    echo "Kernel must be built first"
    exit 1
fi

DIST_DIR=${ROOT_DIR}/out/target/product/${KERNEL_TARGET}/kernel_prebuilts/dlkm
mkdir -p ${DIST_DIR}

################################################################################
# Phase 1: Query all DLKM targets from all module paths
################################################################################
echo
echo "  Querying DLKM targets..."

ALL_TARGETS=()
ALL_KLEAF_OUTS=()
ALL_MODULE_OUT_DIRS=()

for MODULE_SRC_PATH in meta/kernel_modules vendor/qcom/opensource vendor/st/opensource; do
    if [ ! -d "${ROOT_DIR}/${MODULE_SRC_PATH}" ]; then
        echo "  No modules found under ${MODULE_SRC_PATH}... skipping"
        continue
    fi

    QUERY=filter\("${KERNEL_TARGET}_${KERNEL_VARIANT}.*_dist$","${MODULE_SRC_PATH}/..."\)

    cd "${ROOT_DIR}"
    echo "Query: $QUERY"
    TARGETS=$(./tools/bazel --output_user_root=${BAZEL_CACHE} \
        query --ui_event_filters=-info ${QUERY}) || true

    if [ -z "${TARGETS}" ]; then
        echo "  No targets found under ${MODULE_SRC_PATH}"
        continue
    fi

    for BUILD_TARGET in $TARGETS
    do
        OIFS=$IFS
        IFS=':'
        read -ra TARGET_ARRAY <<< ${BUILD_TARGET}
        _MOD_PATH=${TARGET_ARRAY[0]#*//}
        _MOD_TARGET=${TARGET_ARRAY[1]#*_*_}
        _MOD_TARGET=${_MOD_TARGET%*_dist}
        IFS=$OIFS

        case "${MODULE_SRC_PATH}" in
            meta/kernel_modules)
                _MOD_OUT_DIR=meta/${_MOD_TARGET}
                ;;
            vendor/qcom/opensource)
                _TMP=${_MOD_PATH#*/*/*/*}
                _MOD_OUT_PREFIX=${_TMP//\//_}
                _MOD_OUT_DIR=qcom/${_MOD_OUT_PREFIX}_${_MOD_TARGET}
                ;;
            vendor/st/opensource)
                _TMP=${_MOD_PATH#*/*/*/*}
                _MOD_OUT_PREFIX=${_TMP//\//_}
                _MOD_OUT_DIR=st/${_MOD_OUT_PREFIX}_${_MOD_TARGET}
                ;;
        esac

        echo "  Found: ${BUILD_TARGET} -> ${_MOD_OUT_DIR}"
        ALL_TARGETS+=("${BUILD_TARGET}")
        ALL_KLEAF_OUTS+=("${DIST_DIR}/${_MOD_OUT_DIR}")
        ALL_MODULE_OUT_DIRS+=("${_MOD_OUT_DIR}")
    done
done

if [ ${#ALL_TARGETS[@]} -eq 0 ]; then
    echo "  No DLKM targets found"
    exit 0
fi

################################################################################
# Phase 2: Build all targets in parallel
################################################################################
echo
echo "  Building ${#ALL_TARGETS[@]} DLKM targets in a single Bazel invocation..."
(
    cd "${ROOT_DIR}"
    set -x
    ./tools/bazel --output_user_root=${BAZEL_CACHE} build ${ALL_TARGETS[@]}
    set +x
)

################################################################################
# Phase 3: Install each target's artifacts
################################################################################
echo
echo "  Installing DLKM artifacts..."

for i in "${!ALL_TARGETS[@]}"; do
    BUILD_TARGET=${ALL_TARGETS[$i]}
    KLEAF_OUT=${ALL_KLEAF_OUTS[$i]}
    _MOD_OUT_DIR=${ALL_MODULE_OUT_DIRS[$i]}

    mkdir -p ${KLEAF_OUT}
    mkdir -p ${ANDROID_KERNEL_OUT}/${_MOD_OUT_DIR}

    echo "  Installing ${BUILD_TARGET}"
    (
        cd "${ROOT_DIR}"
        set -x
        ./tools/bazel --output_user_root=${BAZEL_CACHE} run \
            "${BUILD_TARGET}" \
            -- --destdir "${KLEAF_OUT}"
        set +x
    )

    cp -a ${KLEAF_OUT}/* ${ANDROID_KERNEL_OUT}/${_MOD_OUT_DIR}/
done
