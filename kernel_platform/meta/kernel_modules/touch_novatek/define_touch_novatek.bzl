load("//build/kernel/kleaf:kernel.bzl", "ddk_module")
load("//build/bazel_common_rules/dist:dist.bzl", "copy_to_dist_dir")
# load("//vendor/qcom/opensource/mm-drivers:target_variants.bzl", "get_all_variants")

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
        name = "{}_touch_novatek".format(tv),
        srcs = ["nt383xx.c", "nt383xx_ext_proc.c", "nt383xx_fw_update.c", "nt383xx_mp_ctrlram.c", "meta_touch_ext_fun.c", "meta_touch_analytics.c", "nt383xx_touch_offload.c", "nt383xx_touch_inject.c", "nt383xx_health.c"],
        out = "touch_nt383xx.ko",
        defconfig = "defconfig",
        kconfig = "Kconfig",
        deps = deps + [
            ":touch_novatek_headers",
            "//vendor/qcom/opensource/touch-drivers:glink_interface_ts_headers",
            "//vendor/qcom/opensource/touch-drivers:{}_glink_comm".format(tv),
        ],
        kernel_build = kernel_build,
    )

    copy_to_dist_dir(
        name = "{}_touch_novatek_dist".format(tv),
        data = [":{}_touch_novatek".format(tv)],
        dist_dir = "out/target/product/{}/dlkm/lib/modules".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"},
        log = "info",
    )

def define_touch_novatek():
    for (t, v) in get_all_variants():
        _define_module(t, v)
