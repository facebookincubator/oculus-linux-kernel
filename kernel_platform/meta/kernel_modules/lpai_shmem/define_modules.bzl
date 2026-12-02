load("//build/kernel/kleaf:meta/meta_ddk.bzl", "ddk_headers", "define_meta_module", "meta_ddk_module")

lpai_shmem_targets = [
    # keep sorted
    "solvang",
    "redacted_a",
    "vienna",
]

def define_lpai_shmem_headers():
    ddk_headers(
        name = "lpai_shmem_headers",
        hdrs = native.glob(["*.h"]),
    )

def define_lpai_shmem():
    define_lpai_shmem_headers()
    lpai_shmem_mod = meta_ddk_module(
        name = "lpai_shmem",
        srcs = native.glob(["*.c"]),
        headers = ":lpai_shmem_headers",
    )
    define_meta_module(meta_targets = lpai_shmem_targets,
                       ddk_module = lpai_shmem_mod)
