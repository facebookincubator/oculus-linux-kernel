load("//meta/devicetree:solvang_platform_map.bzl", solvang_platform_map = "solvang_platform_map")

def _get_dtb_lists(target, platform_map, dt_overlay_supported):
    if not target in platform_map:
        fail("{} not in device tree platform map!".format(target))

    ret = {
        "dtb_list": [],
        "dtbo_list": [],
    }

    for dtb_node in [target] + platform_map[target].get("binary_compatible_with", []):
        ret["dtb_list"].extend(platform_map[dtb_node].get("dtb_list", []))
        if dt_overlay_supported:
            ret["dtbo_list"].extend(platform_map[dtb_node].get("dtbo_list", []))
        else:
            # Translate the dtbo list into dtbs we can append to main dtb_list
            for dtb in platform_map[dtb_node].get("dtb_list", []):
                dtb_base = dtb["name"].replace(".dtb", "")
                for dtbo in platform_map[dtb_node].get("dtbo_list", []):
                    if not dtbo.get("apq", True) and dtb.get("apq", False):
                        continue

                    dtbo_base = dtbo["name"].replace(".dtbo", "")
                    ret["dtb_list"].append({"name": "{}-{}.dtb".format(dtb_base, dtbo_base)})

    return ret

def get_dtb_list(target, dt_overlay_supported = True):
    if target == "redacted_a":
        return [dtb["name"] for dtb in _get_dtb_lists(target, {}, dt_overlay_supported).get("dtb_list", [])]
    elif target == "solvang":
        return [dtb["name"] for dtb in _get_dtb_lists(target, solvang_platform_map, dt_overlay_supported).get("dtb_list", [])]
    else:
        return []

def get_dtbo_list(target, dt_overlay_supported = True):
    if target == "redacted_a":
        return [dtb["name"] for dtb in _get_dtb_lists(target, {}, dt_overlay_supported).get("dtbo_list", [])]
    elif target == "solvang":
        return [dtb["name"] for dtb in _get_dtb_lists(target, solvang_platform_map, dt_overlay_supported).get("dtbo_list", [])]
    else:
        return []

def get_custom_dtbo_img_list(target, dt_overlay_supported = True):
    if target == "redacted_a":
        return _get_dtb_lists(target, {}, dt_overlay_supported).get("custom_dtbo_img_list", [])
    else:
        return []
