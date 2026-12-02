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
    deps = select({
        "//build/kernel/kleaf:socrepo_true": [
            "//soc-repo:all_headers",
            "//soc-repo:{}/drivers/remoteproc/rproc_qcom_common".format(tv),
        ],
        "//build/kernel/kleaf:socrepo_false": ["//msm-kernel:all_headers"],
    })
    kernel_build = select({
        "//build/kernel/kleaf:socrepo_true": "//soc-repo:{}_base_kernel".format(tv),
        "//build/kernel/kleaf:socrepo_false": "//msm-kernel:{}".format(tv),
    })

    ddk_module(
        name = "{}_lpai_event".format(tv),
        out = "lpai_event.ko",
        defconfig = "defconfig",
        kconfig = "Kconfig",
        srcs = native.glob(["*.c"]),
        deps = deps + [
            ":lpai_headers",
        ],
        visibility = ["//visibility:public"],
        kernel_build = kernel_build,
    )

    copy_to_dist_dir(
        name = "{}_lpai_event_dist".format(tv),
        data = [":{}_lpai_event".format(tv)],
        dist_dir = "out/target/product/{}/dlkm/lib/modules/".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"}
    )

def define_lpai_event():
    for (t, v) in get_all_variants():
        define_modules(t, v)
