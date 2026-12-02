load(":target_variants.bzl", "get_all_variants")
load("//build/kernel/kleaf:kernel.bzl", "ddk_module", "kernel_module_group")
load("//build/bazel_common_rules/dist:dist.bzl", "copy_to_dist_dir")
load(":wtech_modules.bzl", "wtech_modules")

def _get_config_choices(config_srcs, options):
    choices = []

    for option in config_srcs:
        choices.extend(config_srcs[option].get(option in options, []))

    return choices

def _get_module_srcs(module, options):
    """
    Gets all the module sources, formats them with the path for that module
    and then groups them together
    It also includes all the headers within the `include` directory
    `native.glob()` returns a new list with every file need for the current package
    """
    srcs = module.srcs + _get_config_choices(module.config_srcs, options)
    return native.glob(
        ["{}/{}".format(module.path, src) for src in srcs] + ["include/*.h"],
    )

def _get_module_deps(module, options, formatter):
    """
    Formats the dependent targets with the necessary prefix
    Args:
        module: kernel module
        options: dependencies that rely on a config option
        formatter: function that will replace the format string within `deps`
    Example:
        kernel build = "vienna_gki"
        dep = "%b_smc_client_driver"
        The formatted string will look as follow
        formatted_dep = formatter(dep) = "vienna_gki_smc_client_driver"
    """
    deps = module.deps + _get_config_choices(module.config_deps, options)
    return [formatter(dep) for dep in deps]

def _get_build_options(modules, config_options):
    all_options = {option: True for option in config_options}
    all_options = all_options | {module.config_opt: True for module in modules if module.config_opt}

    return all_options

def define_target_variant_modules(target, variant, modules, config_options = []):
    """
    Generates the ddk_module for each of our kernel modules
    Args:
        target: either `vienna`
        variant: either `gki` or `consolidate`
        modules: wtech_modules dictionary defined in `wtech_modules.bzl`
        config_options: decides which kernel modules to build
    """
    kernel_build = "{}_{}".format(target, variant)
    kernel_build_label = select({
        "//build/kernel/kleaf:socrepo_true": "//soc-repo:{}_base_kernel".format(kernel_build),
        "//build/kernel/kleaf:socrepo_false": "//msm-kernel:{}".format(kernel_build),
    })
    deps = select({
            "//build/kernel/kleaf:socrepo_true": [
              "//soc-repo:all_headers",
              "//soc-repo:{}/drivers/soc/qcom/smem".format(kernel_build),
              "//soc-repo:{}/drivers/soc/qcom/qcom_aoss".format(kernel_build),
            ],
            "//build/kernel/kleaf:socrepo_false": ["//msm-kernel:all_headers"],
    })

    modules = [wtech_modules.get(module_name) for module_name in modules]
    options = _get_build_options(modules, config_options)
    formatter = lambda s : s.replace("%b", kernel_build)
    print("enter define_target_variant_modules")
    all_modules = []
    for module in modules:
        rule_name = "{}_{}".format(kernel_build, module.name)
        module_srcs = _get_module_srcs(module, options)

        print("ddk_module rule_name = ", rule_name)
        ddk_module(
            name = rule_name,
            kernel_build = kernel_build_label,
            srcs = module_srcs,
            out = "{}.ko".format(module.name),
            deps = deps + _get_module_deps(module, options, formatter),
            includes = ["include"],
            local_defines = options.keys(),
            visibility = ["//visibility:public"],
        )

        all_modules.append(rule_name)

    kernel_module_group(
        name = "{}_coproc_modules".format(kernel_build),
        srcs = all_modules,
    )

    copy_to_dist_dir(
        name = "{}_wtech-kernel_dist".format(kernel_build),
        data = all_modules,
        dist_dir = "out/target/product/{}/dlkm/lib/modules".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"},
        log = "info",
    )

def define_wtech_modules(target, modules, config_options = []):
    print("enter define_wtech_modules")
    for (t, v) in get_all_variants():
        if t == target:
            define_target_variant_modules(t, v, modules, config_options)
