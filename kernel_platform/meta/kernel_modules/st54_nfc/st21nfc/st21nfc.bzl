load("//build/kernel/kleaf:meta/meta_ddk.bzl", "MetaDdkModuleInfo", "meta_ddk_module", "define_meta_module")
load("st54_nfc_common.bzl", "define_st54_nfc_common_headers");

st21nfc_targets = [ "solvang", "redacted_a", "vienna" ]

def define_st21nfc():
    define_st54_nfc_common_headers()
    st21nfc_mod = meta_ddk_module(
        name = "st21nfc",
        srcs = ["st21nfc.c"],
        headers = "st54_nfc_common_headers",
    )
    define_meta_module(meta_targets = st21nfc_targets,
                       ddk_module = st21nfc_mod)
