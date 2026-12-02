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
        "linux_includes": "Array of header locations to add to header search path",
    },
)

def meta_ddk_module(name,
                    srcs,
                    headers = None,
                    out = None,
                    defconfig = "defconfig",
                    kconfig = "Kconfig",
                    linux_includes = None):
    if out == None:
        out = "{}.ko".format(name)

    return MetaDdkModuleInfo(
        name = name,
        srcs = srcs,
        out = out,
        headers = headers,
        defconfig = defconfig,
        kconfig = kconfig,
        linux_includes = linux_includes,
    )


def _define_meta_module(name_prefix, dist_target, deps, kernel_build, ddk_mod):
    ddk_module(
        name = "{}_{}".format(name_prefix, ddk_mod.name),
        srcs = ddk_mod.srcs,
        linux_includes = ddk_mod.linux_includes,
        out = ddk_mod.out,
        defconfig = ddk_mod.defconfig,
        kconfig = ddk_mod.kconfig,
        deps = deps + ([ddk_mod.headers] if ddk_mod.headers else []),
        kernel_build = kernel_build,
    )

    copy_to_dist_dir(
        name = "{}_{}_dist".format(name_prefix, ddk_mod.name),
        data = [":{}_{}".format(name_prefix, ddk_mod.name)],
        dist_dir = "out/target/product/{}/dlkm/lib/modules".format(dist_target),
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
            tv = "{}_{}".format(t, v)
            deps = select({
                "//build/kernel/kleaf:socrepo_true": ["//soc-repo:all_headers"],
                "//build/kernel/kleaf:socrepo_false": ["//msm-kernel:all_headers"],
            })
            kernel_build = select({
                "//build/kernel/kleaf:socrepo_true": "//soc-repo:{}_base_kernel".format(tv),
                "//build/kernel/kleaf:socrepo_false": "//msm-kernel:{}".format(tv),
            })
            _define_meta_module(tv, t, deps, kernel_build, ddk_module)

def define_meta_module_x86_64(meta_targets = None,
                               ddk_module = None):
    for t in meta_targets:
        _define_meta_module(t, t, ["//common:all_headers_x86_64"], "//common:kernel_x86_64", ddk_module)
