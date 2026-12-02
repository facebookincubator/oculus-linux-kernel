load(":bt_kernel.bzl", "define_bt_modules")

def define_vienna(target):
    define_bt_modules(
        target = target,
        modules = [
            "spi_cnss_proto",
         ],
         config_options = [
             "CONFIG_SPI_CNSS_PROTO",
        ]
    )

