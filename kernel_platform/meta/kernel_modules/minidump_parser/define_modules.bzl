load("//meta/kleaf:meta_ddk.bzl", "meta_ddk_module", "define_meta_module")

minidump_parser_targets = ["redacted_a", "vienna", "solvang"]

def define_minidump_parser():
    mod = meta_ddk_module(
        name = "minidump_parser",
        srcs = native.glob(["*.c"]),
    )
    define_meta_module(
        meta_targets = minidump_parser_targets,
        ddk_module = mod,
    )
