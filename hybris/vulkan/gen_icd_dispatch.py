#!/usr/bin/env python3
"""Generate Vulkan ICD handle-unwrapping trampolines and sorted lookup table from vk.xml."""

import os
import sys
import xml.etree.ElementTree as ET

BAD_PLATFORMS = {
    "win32", "macos", "ios", "metal", "xlib", "xlib_xrandr", "xcb",
    "directfb", "fuchsia", "ggp", "vi", "screen", "qnx",
}

SPECIAL_CANONICAL = {
    "vkCreateInstance",
    "vkDestroyInstance",
    "vkEnumerateInstanceVersion",
    "vkEnumerateInstanceLayerProperties",
    "vkEnumerateInstanceExtensionProperties",
    "vkGetInstanceProcAddr",
    "vkEnumeratePhysicalDevices",
    "vkEnumeratePhysicalDeviceGroups",
    "vkCreateDevice",
    "vkGetDeviceProcAddr",
    "vkDestroyDevice",
    "vkGetDeviceQueue",
    "vkGetDeviceQueue2",
    "vkAllocateCommandBuffers",
    "vkFreeCommandBuffers",
    "vkDestroyCommandPool",
    "vkCmdExecuteCommands",
    "vkCmdPreprocessGeneratedCommandsEXT",
    "vkGetCommandPoolMemoryConsumption",
    "vkQueueSubmit",
    "vkQueueSubmit2",
    "vkCreateWaylandSurfaceKHR",
    "vkGetPhysicalDeviceWaylandPresentationSupportKHR",
    "vkCreateAndroidSurfaceKHR",
    "vkDestroySurfaceKHR",
    "vkGetPhysicalDeviceSurfaceSupportKHR",
    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
    "vkGetPhysicalDeviceSurfaceCapabilities2KHR",
    "vkGetPhysicalDeviceSurfaceCapabilities2EXT",
    "vkGetPhysicalDeviceSurfaceFormatsKHR",
    "vkGetPhysicalDeviceSurfaceFormats2KHR",
    "vkGetPhysicalDeviceSurfacePresentModesKHR",
    "vkGetPhysicalDeviceSurfacePresentModes2EXT",
    "vkGetPhysicalDevicePresentRectanglesKHR",
    "vkGetDeviceGroupSurfacePresentModesKHR",
    "vkGetDeviceGroupSurfacePresentModes2EXT",
    "vkCreateSwapchainKHR",
    "vkCreateSharedSwapchainsKHR",
}

WSI_ALIASES = {
    "vkCreateWaylandSurfaceKHR",
    "vkGetPhysicalDeviceWaylandPresentationSupportKHR",
    "vkDestroySurfaceKHR",
    "vkGetPhysicalDeviceSurfaceSupportKHR",
    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
    "vkGetPhysicalDeviceSurfaceCapabilities2KHR",
    "vkGetPhysicalDeviceSurfaceFormatsKHR",
    "vkGetPhysicalDeviceSurfaceFormats2KHR",
    "vkGetPhysicalDeviceSurfacePresentModesKHR",
    "vkGetPhysicalDeviceSurfacePresentModes2EXT",
    "vkGetPhysicalDevicePresentRectanglesKHR",
    "vkGetDeviceGroupSurfacePresentModesKHR",
    "vkCreateSwapchainKHR",
    "vkCreateSharedSwapchainsKHR",
}

def main():
    xml_path = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/vulkan/registry/vk.xml"
    out_path = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), "vulkan_icd_generated.h")

    tree = ET.parse(xml_path)
    root = tree.getroot()

    raw_cmds = {}
    for c in root.findall("./commands/command"):
        if c.get("api") == "vulkansc":
            continue
        alias = c.get("alias")
        name = c.get("name") or c.findtext("./proto/name")
        if name:
            raw_cmds[name] = (alias, c)

    def resolve_canonical(cname):
        cur = cname
        alias, c = raw_cmds[cur]
        while alias:
            cur = alias
            alias, c = raw_cmds[cur]
        return cur, c

    allowed_guards = {}
    def add_req(cname, guard):
        if cname in raw_cmds:
            allowed_guards.setdefault(cname, []).append(guard)

    for feat in root.findall("./feature"):
        apis = (feat.get("api") or "vulkan").split(",")
        if "vulkan" not in apis:
            continue
        g = feat.get("name")
        for req in feat.findall("require"):
            if req.get("api") == "vulkansc":
                continue
            for cmd in req.findall("command"):
                add_req(cmd.get("name"), g)

    for ext in root.findall("./extensions/extension"):
        if "vulkan" not in (ext.get("supported") or "").split(","):
            continue
        if ext.get("platform", "") in BAD_PLATFORMS or ext.get("provisional") == "true":
            continue
        g = ext.get("name")
        for req in ext.findall("require"):
            if req.get("api") == "vulkansc":
                continue
            for cmd in req.findall("command"):
                add_req(cmd.get("name"), g)

    entries = []
    for cname in sorted(allowed_guards.keys()):
        guards = sorted(set(allowed_guards[cname]))
        canonical, elem = resolve_canonical(cname)
        proto_text = "".join(elem.find("proto").itertext())
        proto_name = elem.findtext("./proto/name")
        ret_type = proto_text.replace(proto_name, "").strip()

        params = []
        for p in elem.findall("param"):
            if p.get("api") == "vulkansc":
                continue
            ptype = p.findtext("type")
            pname = p.findtext("name")
            pdecl = " ".join("".join(p.itertext()).split())
            params.append((ptype, pname, pdecl))

        p0_type = params[0][0] if params else ""
        if p0_type == "VkInstance":
            scope = "HYBRIS_VK_SCOPE_INST"
        elif p0_type == "VkPhysicalDevice":
            scope = "HYBRIS_VK_SCOPE_PHYS"
        elif p0_type in ("VkDevice", "VkQueue", "VkCommandBuffer"):
            scope = "HYBRIS_VK_SCOPE_DEV"
        else:
            scope = "HYBRIS_VK_SCOPE_GLOBAL"

        is_special = canonical in SPECIAL_CANONICAL
        is_wsi = cname in WSI_ALIASES or canonical in WSI_ALIASES
        entries.append({
            "name": cname,
            "canonical": canonical,
            "guards": guards,
            "ret_type": ret_type,
            "params": params,
            "scope": scope,
            "is_special": is_special,
            "is_wsi": is_wsi,
        })

    lines = []
    lines.append("/* Auto-generated by gen_icd_dispatch.py from vk.xml. Do not edit manually. */")
    lines.append("#ifdef HYBRIS_VK_SECTION_ENUM")
    lines.append("#ifndef HYBRIS_VULKAN_ICD_ENUM_H")
    lines.append("#define HYBRIS_VULKAN_ICD_ENUM_H")
    lines.append("enum HybrisVkCmdId {")
    for e in entries:
        lines.append(f"    HYBRIS_VK_CMD_{e['name']},")
    lines.append("    HYBRIS_VK_CMD_COUNT")
    lines.append("};")
    lines.append("#endif")
    lines.append("#endif /* HYBRIS_VK_SECTION_ENUM */")
    lines.append("")
    lines.append("#ifdef HYBRIS_VK_SECTION_IMPL")
    lines.append("#ifndef HYBRIS_VULKAN_ICD_IMPL_H")
    lines.append("#define HYBRIS_VULKAN_ICD_IMPL_H")

    for e in entries:
        if e["is_special"]:
            continue
        guard_expr = " || ".join(f"defined({g})" for g in e["guards"])
        lines.append(f"#if {guard_expr}")
        params_decl = ", ".join(p[2] for p in e["params"])
        arg0_type, arg0_name, _ = e["params"][0]
        fwd_args = ", ".join(["wrap->android"] + [p[1] for p in e["params"][1:]])
        lines.append(f"static VKAPI_ATTR {e['ret_type']} VKAPI_CALL hybris_wrap_{e['name']}({params_decl})")
        lines.append("{")
        if arg0_type == "VkInstance":
            lines.append(f"    HybrisVkInstance *wrap = (HybrisVkInstance *){arg0_name};")
            lines.append(f"    PFN_{e['name']} fn = (PFN_{e['name']})wrap->fns[HYBRIS_VK_CMD_{e['name']}];")
            lines.append(f"    if (!fn) fn = (PFN_{e['name']})hybris_vk_resolve_inst(wrap, HYBRIS_VK_CMD_{e['name']}, \"{e['name']}\");")
        elif arg0_type == "VkPhysicalDevice":
            lines.append(f"    HybrisVkPhysicalDevice *wrap = (HybrisVkPhysicalDevice *){arg0_name};")
            lines.append(f"    PFN_{e['name']} fn = (PFN_{e['name']})wrap->instance->fns[HYBRIS_VK_CMD_{e['name']}];")
            lines.append(f"    if (!fn) fn = (PFN_{e['name']})hybris_vk_resolve_inst(wrap->instance, HYBRIS_VK_CMD_{e['name']}, \"{e['name']}\");")
        elif arg0_type == "VkDevice":
            lines.append(f"    HybrisVkDevice *wrap = (HybrisVkDevice *){arg0_name};")
            lines.append(f"    PFN_{e['name']} fn = (PFN_{e['name']})wrap->fns[HYBRIS_VK_CMD_{e['name']}];")
            lines.append(f"    if (!fn) fn = (PFN_{e['name']})hybris_vk_resolve_dev(wrap, HYBRIS_VK_CMD_{e['name']}, \"{e['name']}\");")
        elif arg0_type == "VkQueue":
            lines.append(f"    HybrisVkQueue *wrap = (HybrisVkQueue *){arg0_name};")
            lines.append(f"    PFN_{e['name']} fn = (PFN_{e['name']})wrap->device->fns[HYBRIS_VK_CMD_{e['name']}];")
            lines.append(f"    if (!fn) fn = (PFN_{e['name']})hybris_vk_resolve_dev(wrap->device, HYBRIS_VK_CMD_{e['name']}, \"{e['name']}\");")
        elif arg0_type == "VkCommandBuffer":
            lines.append(f"    HybrisVkCommandBuffer *wrap = (HybrisVkCommandBuffer *){arg0_name};")
            lines.append(f"    PFN_{e['name']} fn = (PFN_{e['name']})wrap->device->fns[HYBRIS_VK_CMD_{e['name']}];")
            lines.append(f"    if (!fn) fn = (PFN_{e['name']})hybris_vk_resolve_dev(wrap->device, HYBRIS_VK_CMD_{e['name']}, \"{e['name']}\");")
        else:
            raise ValueError(f"Unexpected arg0_type {arg0_type} for {e['name']}")

        if e["ret_type"] == "void":
            lines.append(f"    if (fn) fn({fwd_args});")
        else:
            lines.append(f"    if (!fn) return ({e['ret_type']})0;")
            lines.append(f"    return fn({fwd_args});")
        lines.append("}")
        lines.append("#endif")

    lines.append("")
    lines.append("static const HybrisVkCmdEntry hybris_vk_cmd_table[] = {")
    for e in entries:
        guard_expr = " || ".join(f"defined({g})" for g in e["guards"])
        wrapper = f"hybris_special_{e['canonical']}" if e["is_special"] else f"hybris_wrap_{e['name']}"
        special_flag = 1 if e["is_special"] else 0
        wsi_flag = 1 if e["is_wsi"] else 0
        lines.append(f"#if {guard_expr}")
        lines.append(f"    {{ \"{e['name']}\", HYBRIS_VK_CMD_{e['name']}, {e['scope']}, {special_flag}, {wsi_flag}, (PFN_vkVoidFunction){wrapper} }},")
        lines.append("#endif")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* HYBRIS_VULKAN_ICD_IMPL_H */")
    lines.append("#endif /* HYBRIS_VK_SECTION_IMPL */")

    with open(out_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print(f"Generated {out_path} with {len(entries)} entries.")

if __name__ == "__main__":
    main()
