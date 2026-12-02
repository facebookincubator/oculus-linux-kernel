load("//build/kernel/kleaf:meta/meta_ddk.bzl", "MetaDdkModuleInfo", "meta_ddk_module", "define_meta_module")
load("st54_nfc_common.bzl", "define_st54_nfc_common_headers");

st54spi_targets = [ "solvang", "redacted_a", "vienna" ]

def define_st54spi():
    define_st54_nfc_common_headers()
    st54spi_mod = meta_ddk_module(
        name = "st54spi",
        srcs = ["st54spi.c"],
        headers = "st54_nfc_common_headers",
    )
    define_meta_module(meta_targets = st54spi_targets,
                       ddk_module = st54spi_mod)
