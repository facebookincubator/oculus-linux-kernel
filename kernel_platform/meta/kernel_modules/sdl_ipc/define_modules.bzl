load("//build/kernel/kleaf:kernel.bzl", "ddk_module")
load("//build/bazel_common_rules/dist:dist.bzl", "copy_to_dist_dir")

targets = [
    # keep sorted
    "solvang",
    "redacted_a",
    "vienna",
]

la_variants = [
    # keep sorted
    "consolidate",
    "perf",
    "gki",
]

def get_all_la_variants():
    return [(t, v) for t in targets for v in la_variants]

def get_all_variants():
    return get_all_la_variants()

def define_modules(target, variant):
    tv = "{}_{}".format(target, variant)
    copts = []
    deps = select({
        "//build/kernel/kleaf:socrepo_true": [
            "//soc-repo:all_headers",
        ],
        "//build/kernel/kleaf:socrepo_false": [
            "//common:all_headers",
        ],
    })
    kernel_build = select({
        "//build/kernel/kleaf:socrepo_true": "//soc-repo:{}_base_kernel".format(tv),
        "//build/kernel/kleaf:socrepo_false": "//common:kernel_aarch64",
    })

    ddk_module(
        name = "{}_sdl_ipc".format(tv),
        out = "sdl_ipc.ko",
        # Remote wake providers are selected by Kconfig, not by the glob.
        srcs = native.glob(["*.c"], exclude = ["sdl_ipc_remote_wake_*.c"]),
        conditional_srcs = {
            "CONFIG_SDL_IPC_REMOTE_WAKE_SW6100": {
                True: ["sdl_ipc_remote_wake_sw6100.c"],
            },
        },
        hdrs = native.glob(["*.h"]),
        includes = [".", "linux"],
        kconfig = "Kconfig",
        defconfig = "defconfig",
        kernel_build = kernel_build,
        deps = deps,
        visibility = ["//visibility:public"],
    )

    copy_to_dist_dir(
        name = "{}_sdl_ipc_dist".format(tv),
        data = [":{}_sdl_ipc".format(tv)],
        dist_dir = "out/target/product/{}/dlkm/lib/modules/".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"}
    )

def define_spi_sdl():
    for (t, v) in get_all_variants():
        define_modules(t, v)
