load(":touch_modules.bzl", "touch_driver_modules")
load(":touch_modules_build.bzl", "define_target_variant_modules")
load(":target_variants.bzl", "get_all_variants")

def define_shikra(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "gt9xx-ts",
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_SHIKRA",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_GT9XX",
            "CONFIG_TOUCHSCREEN_GT9XX_UPDATE",
            "CONFIG_TOUCHSCREEN_GT9XX_DEBUG"
        ],
)

def define_redacted_a(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
               "glink_comm",
            "raydium_ts",
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_VIENNA",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_RM_TS",
            "CONFIG_TOUCHSCREEN_MSM_GLINK"
        ],
)

def define_solvang(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
	        "glink_comm",
            "raydium_ts",
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_VIENNA",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_RM_TS",
            "CONFIG_TOUCHSCREEN_MSM_GLINK"
        ],
)

def define_vienna(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
	        "glink_comm",
            "raydium_ts",
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_VIENNA",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_RM_TS",
            "CONFIG_TOUCHSCREEN_MSM_GLINK"
        ],
)

def define_sun(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "atmel_mxt_ts",
            "dummy_ts",
            "goodix_ts",
            "st_fts",
            "focaltech_fts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_SUN",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_GOODIX_BRL",
            "CONFIG_TOUCHSCREEN_ATMEL_MXT",
            "CONFIG_TOUCHSCREEN_ST",
            "CONFIG_TOUCH_FOCALTECH",
            "CONFIG_QTS_ENABLE",
            "CONFIG_TOUCHSCREEN_DUMMY"
        ],
)

def define_sunvm(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "goodix_ts",
            "st_fts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_SUN",
        ],
        vm_target = True,
)

def define_alor_le(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "atmel_mxt_ts",
            "dummy_ts",
            "goodix_ts",
            "st_fts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_ALOR",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_GOODIX_BRL",
            "CONFIG_TOUCHSCREEN_ATMEL_MXT",
            "CONFIG_TOUCHSCREEN_ST",
            "CONFIG_QTS_ENABLE",
            "CONFIG_TOUCHSCREEN_DUMMY"
        ],
)

def define_canoevm(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "goodix_ts",
            "st_fts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_CANOE",
        ],
        vm_target = True,
)

def define_canoe(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "atmel_mxt_ts",
            "dummy_ts",
            "focaltech_fts",
            "goodix_ts",
            "st_fts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_CANOE",
            "CONFIG_TOUCH_FOCALTECH",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_GOODIX_BRL",
            "CONFIG_TOUCHSCREEN_ATMEL_MXT",
            "CONFIG_TOUCHSCREEN_ST",
            "CONFIG_QTS_ENABLE",
            "CONFIG_TOUCHSCREEN_DUMMY"
        ],
)

def define_art(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "atmel_mxt_ts",
            "dummy_ts",
            "goodix_ts",
            "st_fts",
            "synaptics_tcm2_ts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_ART",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_GOODIX_BRL",
            "CONFIG_TOUCHSCREEN_ATMEL_MXT",
            "CONFIG_TOUCHSCREEN_ST",
            "CONFIG_QTS_ENABLE",
            "CONFIG_TOUCHSCREEN_SYNAPTICS_TCM2",
            "CONFIG_TOUCHSCREEN_DUMMY"
        ],
)

def define_artvm(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "goodix_ts",
            "st_fts",
            "focaltech_fts",
            "synaptics_tcm2_ts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_ART",
        ],
        vm_target = True,
)

def define_bengal(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "synaptics_tcm_ts",
            "nt36xxx-i2c",
            "qts"


        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_MSM_TOUCH",
            "CONFIG_ARCH_BENGAL",
            "CONFIG_TOUCHSCREEN_SYNAPTICS_TCM",
            "CONFIG_TOUCHSCREEN_NT36XXX_I2C",
            "CONFIG_QTS_ENABLE",
            "CONFIG_TOUCHSCREEN_DUMMY"
        ],
)

def define_pineapple(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "atmel_mxt_ts",
            "dummy_ts",
            "goodix_ts",
            "qts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_PINEAPPLE",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_GOODIX_BRL",
            "CONFIG_TOUCHSCREEN_ATMEL_MXT",
            "CONFIG_TOUCHSCREEN_DUMMY",
            "CONFIG_QTS_ENABLE"
        ],
)

def define_malabarvm(t,v):
    define_target_variant_modules(
	target = t,
	variant = v,
	registry = touch_driver_modules,
	modules = [
	    "focaltech_fts",
	    "goodix_ts",
	    "qts"
	],
	config_options = [
	    "TOUCH_DLKM_ENABLE",
	    "CONFIG_ARCH_MALABAR",
	],
        vm_target = True,
)

def define_malabar(t,v):
    define_target_variant_modules(
	target = t,
	variant = v,
	registry = touch_driver_modules,
	modules = [
	    "focaltech_fts",
            "dummy_ts",
	    "goodix_ts",
	    "qts"
	],
	config_options = [
	    "TOUCH_DLKM_ENABLE",
	    "CONFIG_ARCH_MALABAR",
	    "CONFIG_MSM_TOUCH",
	    "CONFIG_TOUCH_FOCALTECH",
	    "CONFIG_TOUCHSCREEN_GOODIX_BRL",
	    "CONFIG_QTS_ENABLE",
            "CONFIG_TOUCHSCREEN_DUMMY"
	],
)

def define_blair(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "nt36xxx-i2c",
            "goodix_ts",
            "focaltech_fts",
            "synaptics_tcm_ts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_BLAIR",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_NT36XXX_I2C",
            "CONFIG_TOUCHSCREEN_GOODIX_BRL",
            "CONFIG_TOUCH_FOCALTECH",
            "CONFIG_TOUCHSCREEN_SYNAPTICS_TCM"
        ],
)

def define_parrot(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "nt36xxx-i2c",
	    "goodix_ts",
	    "qts",
	    "focaltech_fts",
	    "st_fts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_PARROT",
	    "CONFIG_ARCH_RAVELIN",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_NT36XXX_I2C",
	    "CONFIG_TOUCHSCREEN_GOODIX_BRL",
	    "CONFIG_QTS_ENABLE",
	    "CONFIG_TOUCH_FOCALTECH",
	    "CONFIG_TOUCHSCREEN_ST"
        ],
)

def define_lahaina(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "nt36xxx-i2c",
	    "qts",
	    "focaltech_fts"
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_LAHAINA",
            "CONFIG_MSM_TOUCH",
	    "CONFIG_QTS_ENABLE",
            "CONFIG_TOUCHSCREEN_NT36XXX_I2C",
	    "CONFIG_TOUCH_FOCALTECH",
        ],
)

def define_monaco(t,v):
    define_target_variant_modules(
        target = t,
        variant = v,
        registry = touch_driver_modules,
        modules = [
            "glink_comm",
            "pt_ts",
            "pt_i2c",
            "pt_device_access",
            "pt_debug",
            "raydium_ts",
        ],
        config_options = [
            "TOUCH_DLKM_ENABLE",
            "CONFIG_ARCH_MONACO",
            "CONFIG_MSM_TOUCH",
            "CONFIG_TOUCHSCREEN_PARADE",
            "CONFIG_TOUCHSCREEN_PARADE_DEVICETREE_SUPPORT",
            "CONFIG_TOUCHSCREEN_PARADE_I2C",
            "CONFIG_TOUCHSCREEN_PARADE_DEVICE_ACCESS",
            "CONFIG_TOUCHSCREEN_PARADE_BUTTON",
            "CONFIG_TOUCHSCREEN_PARADE_PROXIMITY",
            "CONFIG_TOUCHSCREEN_PARADE_DEBUG_MDL",
            "CONFIG_TOUCHSCREEN_RM_TS",
            "CONFIG_TOUCHSCREEN_MSM_GLINK"
        ],
)

def define_touch_target():
    for (t, v) in get_all_variants():
        if t == "blair":
            define_blair(t, v)
        elif t == "pineapple":
            define_pineapple(t, v)
        elif t == "parrot":
            define_parrot(t, v)
        elif t == "malabar":
            define_malabar(t, v)
        elif t == "lahaina":
            define_lahaina(t, v)
        elif t == "monaco":
            define_monaco(t, v)
        elif t == "sun-tuivm":
            define_sunvm(t, v)
        elif t == "sun-oemvm":
            define_sunvm(t, v)
        elif t == "canoe":
            define_canoe(t, v)
        elif t == "alor-le":
            define_alor_le(t, v)
        elif t == "bengal":
            define_bengal(t, v)
        elif t == "canoe-tuivm":
            define_canoevm(t, v)
        elif t == "canoe-oemvm":
            define_canoevm(t, v)
        elif t == "malabar-tuivm":
            define_malabarvm(t, v)
        elif t == "malabar-oemvm":
            define_malabarvm(t, v)
        elif t == "sun":
            define_sun(t, v)
        elif t == "solvang":
            define_solvang(t, v)
        elif t == "redacted_a":
            define_redacted_a(t, v)
        elif t == "vienna":
            define_vienna(t, v)
        elif t == "art":
            define_art(t, v)
        elif t == "art-tuivm":
            define_artvm(t, v)
        elif t == "art-oemvm":
            define_artvm(t, v)
        elif t == "art16k":
            define_art(t, v)
        elif t == "shikra":
            define_shikra(t, v)
        else:
            pass
