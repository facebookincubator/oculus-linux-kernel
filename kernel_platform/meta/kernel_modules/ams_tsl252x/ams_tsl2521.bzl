load("//build/kernel/kleaf:kernel.bzl", "ddk_module")
load("//build/bazel_common_rules/dist:dist.bzl", "copy_to_dist_dir")

targets = [ "redacted_a", "vienna", "solvang" ]
la_variants = [ "consolidate", "perf", "gki" ]

def get_all_la_variants():
    return [(t, v) for t in targets for v in la_variants]

def get_all_variants():
    return get_all_la_variants()

def _define_module(target, variant):
    tv = "{}_{}".format(target, variant)
    deps = select({
        "//build/kernel/kleaf:socrepo_true": [
            "//soc-repo:all_headers",
            "//soc-repo:{}/drivers/pinctrl/qcom/pinctrl-msm".format(tv),
            "//soc-repo:{}/drivers/virt/gunyah/gh_mem_notifier".format(tv),
            "//soc-repo:{}/drivers/virt/gunyah/gh_irq_lend".format(tv),
            "//soc-repo:{}/drivers/virt/gunyah/gh_rm_drv".format(tv),
            "//soc-repo:{}/drivers/soc/qcom/panel_event_notifier".format(tv),
        ],
        "//build/kernel/kleaf:socrepo_false": ["//msm-kernel:all_headers"],
    })
    kernel_build = select({
        "//build/kernel/kleaf:socrepo_true": "//soc-repo:{}_base_kernel".format(tv),
        "//build/kernel/kleaf:socrepo_false": "//msm-kernel:{}".format(tv),
    })

    ddk_module(
        name = "{}_ams_tsl2521".format(tv),
        srcs = [
            "ams_fft.c",
            "ams_i2c.c",
            "ams_tsl2521.c",
            "ams_tsl2521_als.c",
            "ams_tsl2521_fifo.c",
            "ams_tsl2521_flicker.c",
        ],
        out = "tsl2521.ko",
        defconfig = "defconfig",
        kconfig = "Kconfig",
        copts = [
            "-Wno-unused-function",
            "-D__KERNEL__",
            "-DCONFIG_OF",
        ],
        deps = deps + [":ams_tsl2521_headers"],
        kernel_build = kernel_build,
    )

    copy_to_dist_dir(
        name = "{}_ams_tsl2521_dist".format(tv),
        data = [":{}_ams_tsl2521".format(tv)],
        dist_dir = "out/target/product/{}/dlkm/lib/modules".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"},
    )

def define_ams_tsl2521():
    for (t, v) in get_all_variants():
        _define_module(t, v)
