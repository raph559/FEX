#!/usr/bin/env python3
"""Generates ThunkLibs/libvulkan/vk_low4g_repack.inl from External/Vulkan-Headers/registry/vk.xml.

Translates < 4 GiB guest pointers inside Vulkan structs, pNext chains, and pointer arrays
into host aperture addresses when FEX's virtual < 4 GiB aperture (fex_low_mem_base() != 0)
is active (non-PIE 64-bit executables, MAP_32BIT allocations, 32-bit guests).
"""

from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

FEX_ROOT = Path(__file__).resolve().parents[2]
XML_PATH = FEX_ROOT / "External/Vulkan-Headers/registry/vk.xml"
OUT_PATH = Path(__file__).resolve().parent / "vk_low4g_repack.inl"

ALLOWED_PLATFORMS = {None, "", "xlib", "xcb", "xlib_xrandr", "wayland"}

# Types already handled by FEX Host.cpp or never repacked generically
SKIP_STRUCTS = {
    "VkAllocationCallbacks",
    "VkXlibSurfaceCreateInfoKHR",
    "VkXcbSurfaceCreateInfoKHR",
    "VkWaylandSurfaceCreateInfoKHR",
    "VkBaseInStructure",
    "VkBaseOutStructure",
}

# Opaque non-memory pointer types (never translated by fex_low_to_host_ptr)
OPAQUE_POINTED_TYPES = {
    "Display", "_XDisplay", "xcb_connection_t", "wl_display", "wl_surface",
    "VkInstance_T", "VkPhysicalDevice_T", "VkDevice_T", "VkQueue_T",
    "VkCommandBuffer_T", "VkExternalComputeQueueNV_T",
}

# Commands with custom implementations in Host.cpp (Host.cpp calls vk_low4g_repack_in directly)
HOST_CUSTOM_CMDS = {
    "vkGetInstanceProcAddr",
    "vkGetDeviceProcAddr",
    "vkCreateInstance",
    "vkCreateDevice",
    "vkCreateShaderModule",
    "vkAllocateMemory",
    "vkFreeMemory",
    "vkCreateDebugReportCallbackEXT",
    "vkDestroyDebugReportCallbackEXT",
    "vkCreateDebugUtilsMessengerEXT",
    "vkDestroyDebugUtilsMessengerEXT",
    "vkCreateXlibSurfaceKHR",
    "vkCreateXcbSurfaceKHR",
    "vkAcquireXlibDisplayEXT",
    "vkGetRandROutputDisplayEXT",
    "vkGetPhysicalDeviceXcbPresentationSupportKHR",
    "vkGetPhysicalDeviceXlibPresentationSupportKHR",
}


def parse_member_text(elem):
    """Extract cleaned C declaration tokens from a <member> or <param> XML element, ignoring <comment>."""
    parts = []
    if elem.text:
        parts.append(elem.text)
    for child in elem:
        if child.tag == "comment":
            if child.tail:
                parts.append(child.tail)
            continue
        parts.append("".join(child.itertext()))
        if child.tail:
            parts.append(child.tail)
    return " ".join("".join(parts).split())


def main():
    tree = ET.parse(XML_PATH)
    root = tree.getroot()

    # 1. Collect enabled types and commands for vulkan + allowed platforms (non-provisional)
    enabled_types = set()
    enabled_cmds = set()
    for feat in root.findall("./feature"):
        api = feat.get("api", "vulkan")
        if "vulkan" not in api.split(","):
            continue
        for req in feat.findall("require"):
            if req.get("api") and "vulkan" not in req.get("api").split(","):
                continue
            for ty in req.findall("type"):
                enabled_types.add(ty.get("name"))
            for cm in req.findall("command"):
                enabled_cmds.add(cm.get("name"))

    for ext in root.findall("./extensions/extension"):
        supp = ext.get("supported", "")
        if "vulkan" not in supp.split(","):
            continue
        if ext.get("provisional") == "true":
            continue
        if ext.get("platform") not in ALLOWED_PLATFORMS:
            continue
        for req in ext.findall("require"):
            if req.get("api") and "vulkan" not in req.get("api").split(","):
                continue
            for ty in req.findall("type"):
                enabled_types.add(ty.get("name"))
            for cm in req.findall("command"):
                enabled_cmds.add(cm.get("name"))

    # 2. Parse types: dispatchable handles, funcpointers, unions, structs, aliases
    disp_handles = set()
    all_handles = set()
    funcptrs = set()
    unions = set()
    struct_aliases = {}
    structs = {}  # name -> dict(stype, returnedonly, members)

    for t in root.findall("./types/type"):
        cat = t.get("category")
        if cat == "handle":
            alias = t.get("alias")
            if alias:
                name = t.get("name")
                all_handles.add(name)
                if alias in disp_handles:
                    disp_handles.add(name)
                continue
            name = t.findtext("name")
            def_macro = t.findtext("type")
            if name:
                all_handles.add(name)
                if def_macro == "VK_DEFINE_HANDLE":
                    disp_handles.add(name)
        elif cat == "funcpointer":
            name = t.findtext("name") or t.get("name")
            if name:
                funcptrs.add(name)
        elif cat == "union":
            name = t.get("name")
            if name:
                unions.add(name)
        elif cat == "struct":
            name = t.get("name")
            alias = t.get("alias")
            if alias:
                struct_aliases[name] = alias
                continue
            if name not in enabled_types or name in SKIP_STRUCTS:
                continue
            stype = None
            members = []
            for m in t.findall("member"):
                api = m.get("api")
                if api and "vulkan" not in api.split(","):
                    continue
                mtype = m.findtext("type")
                mname = m.findtext("name")
                full = parse_member_text(m)
                if mname == "sType" and m.get("values"):
                    stype = m.get("values").split(",")[0]
                # Count pointer stars in type portion (before mname)
                idx = full.rfind(mname)
                decl_prefix = full[:idx] if idx != -1 else full
                decl_suffix = full[idx + len(mname):] if idx != -1 else ""
                stars = decl_prefix.count("*")
                is_const_ptr = False
                if stars == 1:
                    is_const_ptr = "const" in decl_prefix.split("*")[0]
                elif stars >= 2:
                    is_const_ptr = "const" in decl_prefix
                is_bitfield = ":" in decl_suffix
                arr_match = re.findall(r"\[([^\]]+)\]", decl_suffix)
                members.append({
                    "type": mtype,
                    "name": mname,
                    "full": full,
                    "prefix": decl_prefix.strip(),
                    "stars": stars,
                    "is_const": is_const_ptr,
                    "len": m.get("len"),
                    "altlen": m.get("altlen"),
                    "bitfield": is_bitfield,
                    "array_dims": arr_match,
                })
            structs[name] = {
                "stype": stype,
                "returnedonly": t.get("returnedonly") == "true",
                "members": members,
            }

    def resolve_struct(tname):
        seen = set()
        while tname in struct_aliases and tname not in seen:
            seen.add(tname)
            tname = struct_aliases[tname]
        return tname

    # Filter out structs referencing types not in vulkan headers (e.g. StdVideo*)
    # Note: StdVideo* headers are included by vulkan_core.h only for video ext structs,
    # and Host.cpp includes vulkan/vulkan.h which includes vk_video headers only if beta/core.
    # Actually let's check if Host.cpp has StdVideo* — they ARE in External/Vulkan-Headers/include/vk_video/!
    # Still, check if any struct has a member whose type is from another platform (e.g. Windows/Android/Metal).
    # Because we filtered extensions by ALLOWED_PLATFORMS, all remaining structs are valid in Host.cpp!

    # 3. Fixed-point compute PTR_STRUCTS (structs that have at least one translatable pointer
    #    or embed another PTR_STRUCT by value).
    def is_translatable_ptr(mtype, stars):
        if stars == 0:
            return False
        if mtype in OPAQUE_POINTED_TYPES:
            return False
        if mtype in funcptrs:
            return False
        if stars == 1 and mtype in disp_handles:
            # Pointer TO a dispatchable handle (e.g. const VkCommandBuffer*) IS a memory pointer!
            return True
        if mtype in ("VkAllocationCallbacks",):
            return False
        return True

    ptr_structs = set()
    changed = True
    while changed:
        changed = False
        for sname, sinfo in structs.items():
            if sname in ptr_structs:
                continue
            for m in sinfo["members"]:
                if m["stars"] > 0 and is_translatable_ptr(m["type"], m["stars"]):
                    ptr_structs.add(sname)
                    changed = True
                    break
                if m["stars"] == 0 and resolve_struct(m["type"]) in ptr_structs:
                    ptr_structs.add(sname)
                    changed = True
                    break

    # Structs that have a pNext field (used for out-struct pNext chain patching)
    pnext_structs = set()
    for sname, sinfo in structs.items():
        if any(m["name"] == "pNext" for m in sinfo["members"]):
            pnext_structs.add(sname)

    # 4. Parse commands (and command aliases)
    raw_cmds = {}
    cmd_aliases = {}
    for c in root.findall("./commands/command"):
        api = c.get("api")
        if api and "vulkan" not in api.split(","):
            continue
        alias = c.get("alias")
        if alias:
            cname = c.get("name")
            if cname in enabled_cmds:
                cmd_aliases[cname] = alias
            continue
        proto = c.find("proto")
        if proto is None:
            continue
        cname = proto.findtext("name")
        if cname not in enabled_cmds:
            continue
        ret_full = parse_member_text(proto)
        ret_type = ret_full[:ret_full.rfind(cname)].strip()
        params = []
        for p in c.findall("param"):
            papi = p.get("api")
            if papi and "vulkan" not in papi.split(","):
                continue
            ptype = p.findtext("type")
            pname = p.findtext("name")
            full = parse_member_text(p)
            idx = full.rfind(pname)
            prefix = full[:idx].strip() if idx != -1 else full
            suffix = full[idx + len(pname):].strip() if idx != -1 else ""
            stars = prefix.count("*")
            is_const = ("const" in prefix.split("*")[0]) if stars == 1 else ("const" in prefix)
            params.append({
                "type": ptype,
                "name": pname,
                "full": full,
                "prefix": prefix,
                "suffix": suffix,
                "stars": stars,
                "is_const": is_const,
                "len": p.get("len"),
                "altlen": p.get("altlen"),
            })
        raw_cmds[cname] = {"ret": ret_type, "params": params}

    # Resolve aliases to full command definitions
    all_cmds = dict(raw_cmds)
    for cname, target in cmd_aliases.items():
        seen = set()
        t = target
        while t in cmd_aliases and t not in seen:
            seen.add(t)
            t = cmd_aliases[t]
        if t in raw_cmds and cname not in all_cmds:
            all_cmds[cname] = raw_cmds[t]

    # 5. Helper to resolve a simple integer count expression from member/param names
    def resolve_count_expr(len_attr, owner_fields, prefix_expr):
        """Return a C++ size_t count expression if len_attr refers to a simple sibling integer/pointer-to-int field."""
        if not len_attr:
            return "1"
        first = len_attr.split(",")[0].strip()
        if first == "null-terminated":
            return "1"
        # Simple sibling field name?
        if first in owner_fields:
            f = owner_fields[first]
            if f["stars"] == 0 and f["type"] in ("uint32_t", "int32_t", "size_t", "uint64_t", "uint16_t", "uint8_t"):
                return f"static_cast<size_t>({prefix_expr}{first})"
            if f["stars"] == 1 and f["type"] in ("uint32_t", "int32_t", "size_t"):
                return f"({prefix_expr}{first} ? static_cast<size_t>(*fex_low_to_host_ptr({prefix_expr}{first})) : size_t{{0}})"
        # Simple member->submember? e.g. pAllocateInfo->commandBufferCount
        if "->" in first:
            lhs, rhs = first.split("->", 1)
            if lhs in owner_fields and owner_fields[lhs]["stars"] == 1:
                st = resolve_struct(owner_fields[lhs]["type"])
                if st in structs:
                    sub = {m["name"]: m for m in structs[st]["members"]}
                    if rhs in sub and sub[rhs]["stars"] == 0:
                        return f"({prefix_expr}{lhs} ? static_cast<size_t>(fex_low_to_host_ptr({prefix_expr}{lhs})->{rhs}) : size_t{{0}})"
        return None

    # 6. Emit C++ header
    out = []
    out.append("// Auto-generated by ThunkLibs/libvulkan/gen_low4g.py from External/Vulkan-Headers/registry/vk.xml")
    out.append("// Translates < 4 GiB guest pointers inside Vulkan structs and pNext chains when fex_low_mem_base() != 0.")
    out.append("#pragma once")
    out.append("#ifndef IS_32BIT_THUNK")
    out.append("#include <atomic>")
    out.append("#include <algorithm>")
    out.append("#include <cstddef>")
    out.append("#include <cstdint>")
    out.append("#include <cstring>")
    out.append("#include <new>")
    out.append("#include <string_view>")
    out.append("#include <vector>")
    out.append("")
    out.append("namespace vk_low4g {")
    out.append("")
    out.append("class Low4GArena {")
    out.append("  alignas(16) uint8_t stack_buf[4096];")
    out.append("  size_t used = 0;")
    out.append("  std::vector<void*> heap_allocs;")
    out.append("public:")
    out.append("  Low4GArena() = default;")
    out.append("  Low4GArena(const Low4GArena&) = delete;")
    out.append("  Low4GArena& operator=(const Low4GArena&) = delete;")
    out.append("  ~Low4GArena() {")
    out.append("    for (void* p : heap_allocs) {")
    out.append("      ::operator delete(p, std::align_val_t{16});")
    out.append("    }")
    out.append("  }")
    out.append("  void* alloc_bytes(size_t bytes) {")
    out.append("    size_t aligned = (used + 15) & ~size_t{15};")
    out.append("    if (aligned + bytes <= sizeof(stack_buf)) {")
    out.append("      void* p = stack_buf + aligned;")
    out.append("      used = aligned + bytes;")
    out.append("      return p;")
    out.append("    }")
    out.append("    void* p = ::operator new(bytes, std::align_val_t{16});")
    out.append("    heap_allocs.push_back(p);")
    out.append("    return p;")
    out.append("  }")
    out.append("  template<typename T>")
    out.append("  T* alloc(size_t count) {")
    out.append("    return static_cast<T*>(alloc_bytes(count * sizeof(T)));")
    out.append("  }")
    out.append("};")
    out.append("")
    out.append("class OutPtrGuard {")
    out.append("  struct Entry { void** slot; void* orig; };")
    out.append("  Entry stack_entries[64];")
    out.append("  size_t stack_count = 0;")
    out.append("  std::vector<Entry> heap_entries;")
    out.append("public:")
    out.append("  OutPtrGuard() = default;")
    out.append("  OutPtrGuard(const OutPtrGuard&) = delete;")
    out.append("  OutPtrGuard& operator=(const OutPtrGuard&) = delete;")
    out.append("  ~OutPtrGuard() {")
    out.append("    for (size_t i = heap_entries.size(); i > 0; --i) {")
    out.append("      *heap_entries[i - 1].slot = heap_entries[i - 1].orig;")
    out.append("    }")
    out.append("    for (size_t i = stack_count; i > 0; --i) {")
    out.append("      *stack_entries[i - 1].slot = stack_entries[i - 1].orig;")
    out.append("    }")
    out.append("  }")
    out.append("  void patch(void** slot) {")
    out.append("    void* orig = *slot;")
    out.append("    void* fixed = fex_low_to_host_ptr(orig);")
    out.append("    if (fixed == orig) return;")
    out.append("    if (stack_count < 64) {")
    out.append("      stack_entries[stack_count++] = {slot, orig};")
    out.append("    } else {")
    out.append("      heap_entries.push_back({slot, orig});")
    out.append("    }")
    out.append("    *slot = fixed;")
    out.append("  }")
    out.append("};")
    out.append("")
    out.append("static inline void patch_out_pnext_one(void* root, OutPtrGuard& guard) {")
    out.append("  VkBaseOutStructure* node = fex_low_to_host_ptr(static_cast<VkBaseOutStructure*>(root));")
    out.append("  for (int depth = 0; node && depth < 256; ++depth) {")
    out.append("    if (node->pNext) {")
    out.append("      guard.patch(reinterpret_cast<void**>(&node->pNext));")
    out.append("    }")
    out.append("    node = node->pNext;")
    out.append("  }")
    out.append("}")
    out.append("")
    out.append("template<typename T>")
    out.append("static inline T* patch_out_pnext_array(T* guest_p, size_t count, OutPtrGuard& guard) {")
    out.append("  if (!guest_p || count == 0) return fex_low_to_host_ptr(guest_p);")
    out.append("  T* host_p = fex_low_to_host_ptr(guest_p);")
    out.append("  for (size_t i = 0; i < count; ++i) {")
    out.append("    patch_out_pnext_one(&host_p[i], guard);")
    out.append("  }")
    out.append("  return host_p;")
    out.append("}")
    out.append("")
    out.append("static inline const char* const* repack_str_array(const char* const* guest_arr, size_t count, Low4GArena& arena) {")
    out.append("  if (!guest_arr || count == 0) return fex_low_to_host_ptr(guest_arr);")
    out.append("  const char* const* host_arr = fex_low_to_host_ptr(guest_arr);")
    out.append("  bool needs_copy = false;")
    out.append("  for (size_t i = 0; i < count; ++i) {")
    out.append("    if (fex_is_low_addr(reinterpret_cast<uintptr_t>(host_arr[i]))) {")
    out.append("      needs_copy = true;")
    out.append("      break;")
    out.append("    }")
    out.append("  }")
    out.append("  if (!needs_copy) return host_arr;")
    out.append("  const char** copy = arena.alloc<const char*>(count);")
    out.append("  for (size_t i = 0; i < count; ++i) {")
    out.append("    copy[i] = fex_low_to_host_ptr(host_arr[i]);")
    out.append("  }")
    out.append("  return copy;")
    out.append("}")
    out.append("")
    out.append("template<typename T>")
    out.append("static inline const T* const* repack_flat_ptr_array(const T* const* guest_arr, size_t count, Low4GArena& arena) {")
    out.append("  if (!guest_arr || count == 0) return fex_low_to_host_ptr(guest_arr);")
    out.append("  const T* const* host_arr = fex_low_to_host_ptr(guest_arr);")
    out.append("  bool needs_copy = false;")
    out.append("  for (size_t i = 0; i < count; ++i) {")
    out.append("    if (fex_is_low_addr(reinterpret_cast<uintptr_t>(host_arr[i]))) {")
    out.append("      needs_copy = true;")
    out.append("      break;")
    out.append("    }")
    out.append("  }")
    out.append("  if (!needs_copy) return host_arr;")
    out.append("  const T** copy = arena.alloc<const T*>(count);")
    out.append("  for (size_t i = 0; i < count; ++i) {")
    out.append("    copy[i] = fex_low_to_host_ptr(host_arr[i]);")
    out.append("  }")
    out.append("  return copy;")
    out.append("}")
    out.append("")
    out.append("static const void* repack_pnext_in(const void* guest_pnext, Low4GArena& arena);")
    out.append("")

    # Forward declare all repack_in overloads
    sorted_ptr_structs = sorted(ptr_structs)
    for sname in sorted_ptr_structs:
        out.append(f"static const {sname}* repack_in(const {sname}* guest_p, size_t count, Low4GArena& arena);")
    out.append("")

    out.append("template<typename T>")
    out.append("static inline const T* const* repack_struct_ptr_array(const T* const* guest_arr, size_t count, Low4GArena& arena) {")
    out.append("  if (!guest_arr || count == 0) return fex_low_to_host_ptr(guest_arr);")
    out.append("  const T* const* host_arr = fex_low_to_host_ptr(guest_arr);")
    out.append("  const T** copy = nullptr;")
    out.append("  for (size_t i = 0; i < count; ++i) {")
    out.append("    const T* elem = repack_in(host_arr[i], 1, arena);")
    out.append("    if (elem != host_arr[i]) {")
    out.append("      if (!copy) {")
    out.append("        copy = arena.alloc<const T*>(count);")
    out.append("        std::memcpy(copy, host_arr, count * sizeof(const T*));")
    out.append("      }")
    out.append("      copy[i] = elem;")
    out.append("    }")
    out.append("  }")
    out.append("  return copy ? copy : host_arr;")
    out.append("}")
    out.append("")

    # Emit repack_in implementations for each PTR_STRUCT
    for sname in sorted_ptr_structs:
        sinfo = structs[sname]
        members = sinfo["members"]
        member_map = {m["name"]: m for m in members}
        out.append(f"static const {sname}* repack_in(const {sname}* guest_p, size_t count, Low4GArena& arena) {{")
        out.append("  if (!guest_p || count == 0) return nullptr;")
        out.append(f"  const {sname}* src = fex_low_to_host_ptr(guest_p);")
        out.append(f"  {sname}* dst = nullptr;")
        out.append("  auto ensure_dst = [&]() {")
        out.append("    if (!dst) {")
        out.append(f"      dst = arena.alloc<{sname}>(count);")
        out.append(f"      std::memcpy(dst, src, count * sizeof({sname}));")
        out.append("    }")
        out.append("  };")
        out.append("  for (size_t i = 0; i < count; ++i) {")

        for m in members:
            mname = m["name"]
            mtype = m["type"]
            stars = m["stars"]
            r_mtype = resolve_struct(mtype)

            if stars == 0:
                if r_mtype in ptr_structs:
                    if not m["array_dims"]:
                        out.append(f"    {{")
                        out.append(f"      const {r_mtype}* np = repack_in(&src[i].{mname}, 1, arena);")
                        out.append(f"      if (np != &src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = *np; }}")
                        out.append(f"    }}")
                    elif len(m["array_dims"]) == 1:
                        dim = m["array_dims"][0]
                        out.append(f"    {{")
                        out.append(f"      const {r_mtype}* np = repack_in(src[i].{mname}, static_cast<size_t>({dim}), arena);")
                        out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); std::memcpy(dst[i].{mname}, np, sizeof(dst[i].{mname})); }}")
                        out.append(f"    }}")
                continue

            if not is_translatable_ptr(mtype, stars):
                continue

            if mname == "pNext":
                if m["is_const"]:
                    out.append("    if (src[i].pNext) {")
                    out.append("      const void* np = repack_pnext_in(src[i].pNext, arena);")
                    out.append("      if (np != src[i].pNext) { ensure_dst(); dst[i].pNext = np; }")
                    out.append("    }")
                else:
                    out.append("    if (src[i].pNext) {")
                    out.append("      const void* np = repack_pnext_in(src[i].pNext, arena);")
                    out.append("      if (np != src[i].pNext) { ensure_dst(); dst[i].pNext = const_cast<void*>(np); }")
                    out.append("    }")
                continue

            if stars == 2:
                cnt_expr = resolve_count_expr(m["len"], member_map, "src[i].")
                if mtype == "char" and cnt_expr:
                    out.append(f"    if (src[i].{mname}) {{")
                    out.append(f"      auto np = repack_str_array(src[i].{mname}, {cnt_expr}, arena);")
                    out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = const_cast<decltype(dst[i].{mname})>(np); }}")
                    out.append("    }")
                elif r_mtype in ptr_structs and cnt_expr:
                    out.append(f"    if (src[i].{mname}) {{")
                    out.append(f"      auto np = repack_struct_ptr_array<{r_mtype}>(src[i].{mname}, {cnt_expr}, arena);")
                    out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = const_cast<decltype(dst[i].{mname})>(np); }}")
                    out.append("    }")
                elif cnt_expr and mtype != "void":
                    out.append(f"    if (src[i].{mname}) {{")
                    out.append(f"      auto np = repack_flat_ptr_array(src[i].{mname}, {cnt_expr}, arena);")
                    out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = const_cast<decltype(dst[i].{mname})>(np); }}")
                    out.append("    }")
                else:
                    out.append(f"    if (src[i].{mname}) {{")
                    out.append(f"      auto np = fex_low_to_host_ptr(src[i].{mname});")
                    out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = np; }}")
                    out.append("    }")
                continue

            # stars == 1
            if r_mtype in ptr_structs:
                cnt_expr = resolve_count_expr(m["len"], member_map, "src[i].")
                if cnt_expr is None:
                    # Fallback: translate pointer itself without dereferencing unknown count
                    out.append(f"    if (src[i].{mname}) {{")
                    out.append(f"      auto np = fex_low_to_host_ptr(src[i].{mname});")
                    out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = np; }}")
                    out.append("    }")
                else:
                    out.append(f"    if (src[i].{mname}) {{")
                    out.append(f"      const {r_mtype}* np = repack_in(src[i].{mname}, {cnt_expr}, arena);")
                    out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = const_cast<decltype(dst[i].{mname})>(np); }}")
                    out.append("    }")
            else:
                out.append(f"    if (src[i].{mname}) {{")
                out.append(f"      auto np = fex_low_to_host_ptr(src[i].{mname});")
                out.append(f"      if (np != src[i].{mname}) {{ ensure_dst(); dst[i].{mname} = np; }}")
                out.append("    }")

        out.append("  }")
        out.append("  return dst ? dst : src;")
        out.append("}")
        out.append("")

    # Emit repack_pnext_in switch table
    out.append("static const void* repack_pnext_in(const void* guest_pnext, Low4GArena& arena) {")
    out.append("  if (!guest_pnext) return nullptr;")
    out.append("  const auto* hdr = fex_low_to_host_ptr(static_cast<const VkBaseInStructure*>(guest_pnext));")
    out.append("  switch (hdr->sType) {")
    seen_stypes = set()
    for sname in sorted_ptr_structs:
        stype = structs[sname]["stype"]
        if not stype or stype in seen_stypes:
            continue
        seen_stypes.add(stype)
        out.append(f"    case {stype}: return repack_in(reinterpret_cast<const {sname}*>(guest_pnext), 1, arena);")
    out.append("    default: return hdr;")
    out.append("  }")
    out.append("}")
    out.append("")

    # 7. Emit command wrappers for every command with pointer-bearing struct params or pNext out params
    wrapped_cmds = []
    for cname in sorted(all_cmds.keys()):
        if cname in HOST_CUSTOM_CMDS:
            continue
        cinfo = all_cmds[cname]
        params = cinfo["params"]
        param_map = {p["name"]: p for p in params}

        actions = []
        needs_arena = False
        needs_out_guard = False
        for p in params:
            pname = p["name"]
            ptype = p["type"]
            stars = p["stars"]
            r_ptype = resolve_struct(ptype)

            if stars == 0:
                continue
            if not is_translatable_ptr(ptype, stars):
                continue

            if stars == 1 and p["is_const"] and r_ptype in ptr_structs:
                cnt_expr = resolve_count_expr(p["len"], param_map, "")
                if cnt_expr is None:
                    cnt_expr = "1"
                needs_arena = True
                actions.append(("const_struct", pname, r_ptype, cnt_expr))
            elif stars == 1 and (not p["is_const"]) and r_ptype in pnext_structs:
                cnt_expr = resolve_count_expr(p["len"], param_map, "")
                if cnt_expr is None:
                    cnt_expr = "1"
                needs_out_guard = True
                actions.append(("out_pnext", pname, r_ptype, cnt_expr))
            elif stars == 2 and p["is_const"]:
                cnt_expr = resolve_count_expr(p["len"], param_map, "")
                if ptype == "char" and cnt_expr:
                    needs_arena = True
                    actions.append(("str_array", pname, ptype, cnt_expr))
                elif r_ptype in ptr_structs and cnt_expr:
                    needs_arena = True
                    actions.append(("struct_ptr_array", pname, r_ptype, cnt_expr))
                elif cnt_expr and ptype != "void":
                    needs_arena = True
                    actions.append(("flat_ptr_array", pname, ptype, cnt_expr))

        if not actions:
            continue

        wrapped_cmds.append(cname)
        param_decls = ", ".join(p["full"] for p in params)
        raw_args = ", ".join(p["name"] for p in params)
        ret = cinfo["ret"]

        out.append(f"static std::atomic<PFN_{cname}> s_real_{cname} {{nullptr}};")
        out.append(f"static {ret} VKAPI_PTR wrap_{cname}({param_decls}) {{")
        out.append(f"  auto fn = s_real_{cname}.load(std::memory_order_acquire);")
        out.append("  if (!fex_low_mem_base()) {")
        out.append(f"    {'return ' if ret != 'void' else ''}fn({raw_args});")
        if ret == "void":
            out.append("    return;")
        out.append("  }")
        if needs_arena:
            out.append("  Low4GArena arena;")
        if needs_out_guard:
            out.append("  OutPtrGuard out_guard;")
        action_by_name = {a[1]: a for a in actions}
        call_args = []
        for p in params:
            pname = p["name"]
            if pname not in action_by_name:
                call_args.append(pname)
                continue
            kind, _, tname, cnt_expr = action_by_name[pname]
            if kind == "const_struct":
                out.append(f"  const {tname}* _w_{pname} = repack_in({pname}, {cnt_expr}, arena);")
                call_args.append(f"_w_{pname}")
            elif kind == "out_pnext":
                out.append(f"  {tname}* _w_{pname} = patch_out_pnext_array({pname}, {cnt_expr}, out_guard);")
                call_args.append(f"_w_{pname}")
            elif kind == "str_array":
                out.append(f"  auto _w_{pname} = repack_str_array({pname}, {cnt_expr}, arena);")
                call_args.append(f"_w_{pname}")
            elif kind == "struct_ptr_array":
                out.append(f"  auto _w_{pname} = repack_struct_ptr_array<{tname}>({pname}, {cnt_expr}, arena);")
                call_args.append(f"_w_{pname}")
            elif kind == "flat_ptr_array":
                out.append(f"  auto _w_{pname} = repack_flat_ptr_array({pname}, {cnt_expr}, arena);")
                call_args.append(f"_w_{pname}")
        out.append(f"  {'return ' if ret != 'void' else ''}fn({', '.join(call_args)});")
        out.append("}")
        out.append(f"static PFN_vkVoidFunction reg_{cname}(PFN_vkVoidFunction real_fn) {{")
        out.append(f"  s_real_{cname}.store(reinterpret_cast<PFN_{cname}>(real_fn), std::memory_order_release);")
        out.append(f"  return reinterpret_cast<PFN_vkVoidFunction>(&wrap_{cname});")
        out.append("}")
        out.append("")

    # Emit sorted lookup table for vkGetInstanceProcAddr / vkGetDeviceProcAddr
    out.append("struct WrapEntry {")
    out.append("  const char* name;")
    out.append("  PFN_vkVoidFunction (*reg)(PFN_vkVoidFunction);")
    out.append("};")
    out.append("static constexpr WrapEntry kWrapEntries[] = {")
    for cname in wrapped_cmds:
        out.append(f'  {{"{cname}", &reg_{cname}}},')
    out.append("};")
    out.append("")
    out.append("static inline PFN_vkVoidFunction wrap_proc_addr(const char* name, PFN_vkVoidFunction real_fn) {")
    out.append("  if (!name || !real_fn) return real_fn;")
    out.append("  std::string_view key {name};")
    out.append("  size_t lo = 0, hi = sizeof(kWrapEntries) / sizeof(kWrapEntries[0]);")
    out.append("  while (lo < hi) {")
    out.append("    size_t mid = lo + (hi - lo) / 2;")
    out.append("    int cmp = std::string_view {kWrapEntries[mid].name}.compare(key);")
    out.append("    if (cmp == 0) return kWrapEntries[mid].reg(real_fn);")
    out.append("    if (cmp < 0) lo = mid + 1;")
    out.append("    else hi = mid;")
    out.append("  }")
    out.append("  return real_fn;")
    out.append("}")
    out.append("")

    # Also detect which commands are statically declared as fexldr_ptr_libvulkan_<name>
    # in libvulkan_interface.cpp (those with fex_gen_config<vkFoo>).
    iface_text = (FEX_ROOT / "ThunkLibs/libvulkan/libvulkan_interface.cpp").read_text()
    static_iface_cmds = set(re.findall(r"fex_gen_config<\s*(vk\w+)\s*>", iface_text))

    out.append("static inline void wrap_static_loaders() {")
    for cname in wrapped_cmds:
        if cname in static_iface_cmds:
            out.append(f"  if (fexldr_ptr_libvulkan_{cname}) {{")
            out.append(f"    fexldr_ptr_libvulkan_{cname} = reinterpret_cast<decltype(fexldr_ptr_libvulkan_{cname})>(")
            out.append(f"      reg_{cname}(reinterpret_cast<PFN_vkVoidFunction>(fexldr_ptr_libvulkan_{cname})));")
            out.append("  }")
    out.append("}")
    out.append("")

    out.append("} // namespace vk_low4g")
    out.append("#endif // !IS_32BIT_THUNK")
    out.append("")

    OUT_PATH.write_text("\n".join(out), encoding="utf-8", newline="\n")
    print(f"Generated {OUT_PATH}: {len(sorted_ptr_structs)} structs, {len(seen_stypes)} sTypes, {len(wrapped_cmds)} command wrappers")


if __name__ == "__main__":
    main()
