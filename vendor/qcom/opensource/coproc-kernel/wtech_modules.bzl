WTECH = "src"
RSB = "rsb"
LPI = "lpi"

# This dictionary holds all the wear coproc-kernel modules included in the coproc-kernel.
wtech_modules = {}

def register_wtech_modules(name, path = None, config_opt = None, srcs = [], config_srcs = {}, deps = [], config_deps = {}):
    """
    Register modules
    Args:
        name: Name of the module (which will be used to generate the name of the .ko file)
        path: Path in which the source files can be found
        config_opt: Config name used in Kconfig (not needed currently)
        srcs: source files and local headers
        config_srcs: source files and local headers that depend on a config define being enabled.
        deps: a list of dependent targets
        config_deps: a list of dependent targets that depend on a config define being enabled.
    """
    processed_config_srcs = {}
    processed_config_deps = {}

    for config_src_name in config_srcs:
        config_src = config_srcs[config_src_name]

        if type(config_src) == "list":
            processed_config_srcs[config_src_name] = {True: config_src}
        else:
            processed_config_srcs[config_src_name] = config_src

    for config_deps_name in config_deps:
        config_dep = config_deps[config_deps_name]

        if type(config_dep) == "list":
            processed_config_deps[config_deps_name] = {True: config_dep}
        else:
            processed_config_deps[config_deps_name] = config_dep

    module = struct(
        name = name,
        path = path,
        srcs = srcs,
        config_srcs = processed_config_srcs,
        config_opt = config_opt,
        deps = deps,
        config_deps = processed_config_deps,
    )
    wtech_modules[name] = module

# --- Wtech Modules ---

register_wtech_modules(
    name = "smc_client_driver",
    path = WTECH,
    config_opt = "CONFIG_MSM_SMC_CLIENT_DRIVER",
    srcs = [
        "smc_client_driver.c",
        "smc_client_driver.h",
    ],
    deps = [
        "//vendor/qcom/opensource/coproc-kernel:weartech-headers",
    ],
)

register_wtech_modules(
    name = "smc_interface_client",
    path = WTECH,
    config_opt = "CONFIG_MSM_SMC_INTERFACE_CLIENT",
    srcs = [
        "smc_interface_client.c",
    ],
    deps = [
        ":%b_smc_client_driver",
        "//vendor/qcom/opensource/coproc-kernel:weartech-headers",
    ],
)

register_wtech_modules(
    name = "am_shared_mem",
    path = WTECH,
    config_opt = "CONFIG_MSM_AM_SHARED_MEM",
    srcs = [
        "am_shared_mem.c",
        "am_shared_mem.h",
    ],
)
register_wtech_modules(
    name = "wm_shared_mem",
    path = LPI,
    config_opt = "CONFIG_MSM_WM_SHARED_MEM",
    srcs = [
        "wm_shared_mem.c",
        "wm_shared_mem.h",
    ],
)

register_wtech_modules(
    name = "rsb_rpmsg",
    path = RSB,
    config_opt = "CONFIG_RSB_RPMSG",
    srcs = [
        "rsb_rpmsg.c",
        "rsb_rpmsg.h",
     ],
)

register_wtech_modules(
    name = "rsb_offload",
    path = RSB,
    config_opt = "CONFIG_RSB_OFFLOAD",
    srcs = [
        "rsb_offload.c",
        "rsb_offload.h",
        "rsb_rpmsg.h",
        "pixart_platform.h",
        "pixart_ots.h",
    ],
    deps = [
        ":%b_rsb_rpmsg",
    ],
)

register_wtech_modules(
    name = "pat9401_linux_driver",
    path = RSB,
    config_opt = "CONFIG_INPUT_PIXART_OTS_PAT9401_SWITCH",
    srcs = [
        "pat9401_linux_driver.c",
        "pixart_ots.c",
        "pixart_ots.h",
        "pixart_platform.h",
        "rsb_offload.h",
    ],
    deps = [
        ":%b_rsb_offload",
    ],
)
