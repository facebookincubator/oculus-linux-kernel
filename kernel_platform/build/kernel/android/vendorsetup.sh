VND_SETUP_BASE=$(dirname ${BASH_SOURCE[0]})

ROOT_DIR=${VND_SETUP_BASE%/build/kernel/android}

if [ ! -e "${ROOT_DIR}/build/qcom_build_extensions" ]; then
  if [ -e "${ROOT_DIR}/soc-repo/qcom_build_extensions" ]; then
    ln -s ../soc-repo/qcom_build_extensions ${ROOT_DIR}/build/qcom_build_extensions	 
    echo "Creating missing ${ROOT_DIR}/build/qcom_build_extensions symlink"
  fi
fi
