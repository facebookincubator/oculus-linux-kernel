load("//meta/kleaf:meta_ddk.bzl", "meta_ddk_module", "define_meta_module_x86_64", "ddk_headers")

virtio_spi_targets = ["redacted_a_cf_emu_x86_64", "redacted_a_mcu_cf_emu_x86_64", "solvang_cf_emu_x86_64", "solvang_mcu_cf_emu_x86_64"]

def define_virtio_spi_headers():
    ddk_headers(
        name = "virtio_spi_headers",
        hdrs = ["virtio_spi.h"],
    )

def define_virtio_spi():
    define_virtio_spi_headers()
    spi_mod = meta_ddk_module(
        name = "spi_virtio",
        srcs = ["spi-virtio.c"],
        out = "spi-virtio.ko",
        headers = ":virtio_spi_headers",
    )
    define_meta_module_x86_64(
        meta_targets = virtio_spi_targets,
        ddk_module = spi_mod,
    )
