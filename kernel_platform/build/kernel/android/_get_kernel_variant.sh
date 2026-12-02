function get_kernel_variant() {
  _TARGET_BUILD_VARIANT=$1
  case "${_TARGET_BUILD_VARIANT}" in
    eng)
      KERNEL_VARIANT=consolidate ;;
    userdebug)
      KERNEL_VARIANT=perf ;;
    *)
      KERNEL_VARIANT=perf ;;
  esac
  echo ${KERNEL_VARIANT}
}

function get_kernel_prebuilts_path() {
  echo ${ANDROID_BUILD_TOP}/device/meta/${KERNEL_TARGET}-kernel-prebuilts
}

function get_abl_prebuilts_path() {
  echo ${ANDROID_BUILD_TOP}/device/meta/${KERNEL_TARGET}-kernel-prebuilts/kernel-abl
}
