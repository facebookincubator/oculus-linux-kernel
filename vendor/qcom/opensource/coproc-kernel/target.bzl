load(":wtech_kernel.bzl", "define_wtech_modules")

def _define_vienna(target):
        define_wtech_modules(
            target = target,
            modules = [
                "smc_client_driver",
                "smc_interface_client",
                "am_shared_mem",
                "wm_shared_mem",
                "rsb_rpmsg",
                "rsb_offload",
                "pat9401_linux_driver",
            ],
            config_options = [
                "CONFIG_MSM_SMC_CLIENT_DRIVER",
                "CONFIG_MSM_SMC_INTERFACE_CLIENT",
                "CONFIG_MSM_AM_SHARED_MEM",
                "CONFIG_MSM_WM_SHARED_MEM",
                "CONFIG_RSB_RPMSG",
                "CONFIG_RSB_OFFLOAD",
                "CONFIG_INPUT_PIXART_OTS_PAT9401_SWITCH",
            ]
        )

def define_vienna():
    for target in ["vienna", "vienna-le"]:
        _define_vienna(target)

def define_redacted_a():
    _define_vienna("redacted_a")

def define_solvang():
    _define_vienna("solvang")
