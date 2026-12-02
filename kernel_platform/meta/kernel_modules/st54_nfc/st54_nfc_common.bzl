load("//build/kernel/kleaf:meta/meta_ddk.bzl", "ddk_headers")

def define_st54_nfc_common_headers():
    """Define the shared headers used by both st21nfc and st54spi modules."""
    ddk_headers(
        name = "st54_nfc_common_headers",
        hdrs = ["include/st21nfc.h"],
        includes = ["include"],
        visibility = ["//visibility:public"],
    )
