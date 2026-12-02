load("//build/kernel/kleaf:meta/meta_ddk.bzl", "meta_ddk_module", "define_meta_module", "ddk_headers")

mfi_i2c_targets = [ "solvang", "redacted_a", "vienna" ]

def define_mfi_i2c_headers():
    ddk_headers(
        name = "mfi_i2c_headers",
        hdrs = native.glob(["*.h"]),
    )


def define_mfi_i2c():
    define_mfi_i2c_headers()
    mfi_i2c_mod = meta_ddk_module(
        name = "mfi_i2c",
        srcs = ["mfi_i2c_dev.c", "mfi_i2c_driver.c"],
        headers = ":mfi_i2c_headers",
    )
    define_meta_module(meta_targets = mfi_i2c_targets,
                       ddk_module = mfi_i2c_mod)
