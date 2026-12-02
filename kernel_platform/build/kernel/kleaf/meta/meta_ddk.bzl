load("//build/kernel/kleaf:kernel.bzl", "ddk_module", _ddk_headers = "ddk_headers")
load("//build/bazel_common_rules/dist:dist.bzl", "copy_to_dist_dir")
load("//soc-repo:target_variants.bzl", "get_all_la_variants")

ddk_headers = _ddk_headers

MetaDdkModuleInfo = provider(
    """Struct defining the module to build""",
    fields = {
        "name": "Name of module to build",
        "srcs": "Array of source files to build",
	"headers": "A ddk_headers object of dependencies (optional)",
	"out": "Output kernel module name, default <name>.ko",
        "defconfig": "Name of defconfig file, default is 'defconfig'",
        "kconfig": "Name of Kconfig file, default is 'Kconfig'",
    },
)

def meta_ddk_module(name,
                    srcs,
                    headers = None,
                    out = None,
                    defconfig = "defconfig",
                    kconfig = "Kconfig"):
    if out == None:
        out = "{}.ko".format(name)

    return MetaDdkModuleInfo(
        name = name,
        srcs = srcs,
        out = out,
        headers = headers,
        defconfig = defconfig,
        kconfig = kconfig,
    )


def _define_meta_module(target, variant, ddk_mod):
    tv = "{}_{}".format(target, variant)

    deps = select({
        "//build/kernel/kleaf:socrepo_true": [ "//soc-repo:all_headers", ],
        "//build/kernel/kleaf:socrepo_false": ["//msm-kernel:all_headers"],
    })
    kernel_build = select({
        "//build/kernel/kleaf:socrepo_true": "//soc-repo:{}_base_kernel".format(tv),
        "//build/kernel/kleaf:socrepo_false": "//msm-kernel:{}".format(tv),
    })

    ddk_module(
        name = "{}_{}".format(tv, ddk_mod.name),
        srcs = ddk_mod.srcs,
        out = ddk_mod.out,
        defconfig = ddk_mod.defconfig,
        kconfig = ddk_mod.kconfig,
        deps = deps + [ ddk_mod.headers, ],
        kernel_build = kernel_build,
    )

    copy_to_dist_dir(
        name = "{}_{}_dist".format(tv, ddk_mod.name),
        data = [":{}_{}".format(tv, ddk_mod.name)],
        dist_dir = "out/target/product/{}/dlkm/lib/modules".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"},
        log = "info",
    )

def define_meta_module(meta_targets = None,
                       ddk_module = None):
    for (t, v) in get_all_la_variants():
        if t in meta_targets:
            _define_meta_module(t, v, ddk_module)

