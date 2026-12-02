load("//build/kernel/kleaf:meta/meta_ddk.bzl", "ddk_headers", "define_meta_module", "meta_ddk_module")

uefi_log_targets = [
    # keep sorted
    "solvang",
    "redacted_a",
]

def define_uefi_log_headers():
    ddk_headers(
        name = "uefi_log_headers",
        hdrs = native.glob(["*.h"]),
    )

def define_uefi_log():
    define_uefi_log_headers()
    uefi_log_mod = meta_ddk_module(
        name = "uefi-log",
        srcs = native.glob(["*.c"]),
        headers = ":uefi_log_headers",
    )
    define_meta_module(meta_targets = uefi_log_targets,
                       ddk_module = uefi_log_mod)
