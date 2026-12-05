#!/usr/bin/env python3
"""Generates runtime/vulkan_thunks.c: ms_abi -> SysV thunks for every Vulkan command handed to PE code.

Input is the Vulkan registry (vk.xml from KhronosGroup/Vulkan-Headers, registry/vk.xml).
Usage: tools/gen_vk_thunks.py path/to/vk.xml [out.c]

Vulkan types have the same layout on Win64 and x86-64 Linux (fixed-size integers, pointers, 64-bit
non-dispatchable handles), so a thunk only has to convert the calling convention.  No command passes a
struct by value and none returns a float, so every command whose parameters are all integers or pointers
goes through one of three shared assembly thunks:

    stub:   lea  r11, [rip + vk_slot + 8*i]     ; the host function for this command
            (xor <reg>, <reg>)                  ; pAllocator := NULL (see below)
            jmp  aw_vk_th4 / aw_vk_th6 / aw_vk_th16

The shared thunk saves rdi, rsi and xmm6-15 (callee-saved on Windows, not on Linux), moves the first six
arguments into the SysV registers and copies the rest of the stack arguments.  Commands with float
parameters (5 of them) get a C thunk instead.

VkAllocationCallbacks holds ms_abi function pointers the host driver cannot call, so pAllocator is
replaced by NULL in every stub (consistently for create and destroy, which Vulkan allows).

x86 (32-bit PE) programs: the same file also holds the x86 thunks, under `#if AW_X86`.  Win32 x86 aligns
64-bit structure members to 8 and the host's i386 libvulkan to 4, and Win32 calls are stdcall, so the
structures are converted (see vk_model.py, vk_x86gen.py and runtime/vulkan_conv32.c).

Commands listed in CUSTOM are written by hand in runtime/vulkan_1.c (API(vulkan_1, ...)); the
table still lists them so that vkGetInstanceProcAddr finds them.  Commands in EXPORT_FEATURES /
EXPORT_EXTENSIONS are also exported from the vulkan_1 namespace (what vulkan-1.dll exports on Windows).
"""
import sys, os, re
import xml.etree.ElementTree as ET
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vk_model, vk_x86gen

if len(sys.argv) < 2:
    sys.exit(__doc__)
REG = sys.argv[1]
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), "..", "runtime", "vulkan_thunks.c")

CUSTOM = {
    "vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkCreateInstance", "vkEnumerateInstanceVersion",
    "vkEnumerateInstanceExtensionProperties", "vkEnumerateInstanceLayerProperties",
    "vkEnumerateDeviceExtensionProperties", "vkCreateWin32SurfaceKHR",
    "vkGetPhysicalDeviceWin32PresentationSupportKHR", "vkDestroySurfaceKHR",
}
# core 1.0 - 1.4; newer registries split each version into internal BASE / COMPUTE / GRAPHICS features
EXPORT_FEATURES = re.compile(r"VK_(BASE_|COMPUTE_|GRAPHICS_)?VERSION_1_[0-4]$")
EXPORT_EXTENSIONS = {"VK_KHR_surface", "VK_KHR_swapchain", "VK_KHR_display", "VK_KHR_display_swapchain",
                     "VK_KHR_win32_surface"}
DISPATCH_DEVICE = {"VkDevice", "VkQueue", "VkCommandBuffer", "VkExternalComputeQueueNV"}
DISPATCH_INSTANCE = {"VkInstance", "VkPhysicalDevice"}
ARGREG = ["ecx", "edx", "r8d", "r9d"]

root = ET.parse(REG).getroot()


def vulkan_api(e):
    a = e.get("api")
    return not a or "vulkan" in a.split(",")


cmds, aliases = {}, {}
for c in root.find("commands"):
    if not vulkan_api(c):
        continue
    if c.get("alias"):
        aliases[c.get("name")] = c.get("alias")
        continue
    proto = c.find("proto")
    name = proto.find("name").text
    ret = proto.find("type").text + ("*" if "*" in "".join(proto.itertext()) else "")
    params = []
    for p in c.findall("param"):
        if not vulkan_api(p):
            continue
        txt = "".join(p.itertext())
        params.append((p.find("type").text, "*" in txt or "[" in txt, p.find("name").text))
    cmds[name] = (ret, params)

exported = set()
for f in root.findall("feature"):
    if EXPORT_FEATURES.match(f.get("name")) and vulkan_api(f):
        for r in f.iter("command"):
            exported.add(r.get("name"))
for e in root.find("extensions"):
    if e.get("name") in EXPORT_EXTENSIONS:
        for r in e.iter("command"):
            exported.add(r.get("name"))

names = sorted(set(cmds) | set(aliases))

# extensions the program may see: the ones this registry describes (so every command they add has a
# thunk), minus those whose structures hold function pointers the host would call with the SysV ABI
# (debug report / utils, device memory report, direct driver loading)
pfn_structs = set()
for t in root.find("types"):
    if t.get("category") in ("struct", "union"):
        for m in t.findall("member"):
            ty = m.find("type")
            if ty is not None and ty.text.startswith("PFN_") and t.get("name") != "VkAllocationCallbacks":
                pfn_structs.add(t.get("name"))
known_ext, callback_ext = [], []
for e in root.find("extensions"):
    if "vulkan" not in e.get("supported", "").split(","):
        continue
    if set(x.get("name") for x in e.iter("type")) & pfn_structs:
        callback_ext.append(e.get("name"))
    else:
        known_ext.append(e.get("name"))
known_ext.sort()
by_value = set(t.get("name") for t in root.find("types") if t.get("category") in ("struct", "union"))


def proto_of(n):
    return cmds[aliases.get(n, n)] if aliases.get(n, n) in cmds else cmds[aliases[aliases[n]]]


FLOATS = {"float", "double"}
out = []
w = out.append
w("/* GENERATED by tools/gen_vk_thunks.py from the Vulkan registry (vk.xml): do not edit.")
w(" * One ms_abi -> SysV thunk per Vulkan command, %d commands (%d exported from the vulkan_1 namespace," %
  (len(names), len([n for n in names if n in exported])))
w(" * %d written by hand in vulkan_1.c).  vk_slot[i] holds the host (libvulkan) function and is filled by" %
  len(CUSTOM))
w(" * vulkan_1.c when the program asks for the command; the stubs only jump through it. */")
w("#include \"aw.h\"")
w("")
w("const int vk_ncmds = %d;" % len(names))
w("void *vk_slot[%d];" % len(names))
w("")
# names
w("const char *const vk_names[%d] = {" % len(names))
for n in names:
    w("    \"%s\"," % n)
w("};")
w("")
w("/* extensions with a thunk for every command; hidden because of callbacks: %s */" % ", ".join(sorted(callback_ext)))
w("const int vk_next = %d;" % len(known_ext))
w("const char *const vk_ext_names[%d] = {" % len(known_ext))
for n in known_ext:
    w("    \"%s\"," % n)
w("};")
w("")
# levels: 0 global (no dispatchable handle), 1 instance, 2 device
lv = []
for n in names:
    ret, ps = proto_of(n)
    first = ps[0][0] if ps else None
    lv.append(2 if first in DISPATCH_DEVICE else 1 if first in DISPATCH_INSTANCE else 0)
w("const unsigned char vk_level[%d] = {" % len(names))
for i in range(0, len(lv), 32):
    w("    " + ", ".join(str(x) for x in lv[i:i + 32]) + ",")
w("};")
w("")
# custom functions
for n in names:
    if n in CUSTOM:
        w("extern char __aw_vulkan_1_%s[];" % n)
w("")
model = vk_model.Model(REG, vk_x86gen.SUPPORTED_CALLBACKS)
x86_cmds, x86_aliases = vk_model.parse_commands(model)
x86 = vk_x86gen.X86Gen(model, x86_cmds, x86_aliases, names, exported, known_ext, callback_ext, CUSTOM)
w("#if AW_X86")
x86.emit(w)
w("#else")
# C thunks for float commands
ctype = lambda t, ptr: "void *" if ptr else ("float" if t == "float" else "double" if t == "double" else "uint64_t")
cfuncs = set()
for i, n in enumerate(names):
    if n in CUSTOM:
        continue
    ret, ps = proto_of(n)
    if not any(t in FLOATS and not ptr for t, ptr, _ in ps):
        continue
    cfuncs.add(n)
    rt = "void" if ret == "void" else "uint64_t"
    args = ", ".join("%s a%d" % (ctype(t, p), k) for k, (t, p, _) in enumerate(ps))
    types = ", ".join(ctype(t, p) for t, p, _ in ps)
    call = ", ".join("a%d" % k for k in range(len(ps)))
    w("static %s WINAPI vk_c_%s(%s)" % (rt, n, args))
    w("{")
    w("    %s(*fn)(%s) = (%s(*)(%s))vk_slot[%d];" % (rt, types, rt, types, i))
    w("    %sfn(%s);" % ("" if rt == "void" else "return ", call))
    w("}")
w("")
# assembly: shared thunks and per-command stubs
asm = []
a = asm.append
a(".text")
a(".p2align 4")
a("aw_vk_th4:")  # up to 4 arguments
a("    push %rbp")
a("    mov %rsp, %rbp")
a("    push %rsi")
a("    push %rdi")
a("    sub $160, %rsp")
for k in range(10):
    a("    movaps %%xmm%d, %d(%%rsp)" % (6 + k, 16 * k))
a("    mov (%r11), %rax")
a("    mov %rcx, %rdi")
a("    mov %rdx, %rsi")
a("    mov %r8, %rdx")
a("    mov %r9, %rcx")
a("    call *%rax")
a("    jmp aw_vk_th_ret")
a(".p2align 4")
a("aw_vk_th6:")  # 5 or 6 arguments
a("    push %rbp")
a("    mov %rsp, %rbp")
a("    push %rsi")
a("    push %rdi")
a("    sub $160, %rsp")
for k in range(10):
    a("    movaps %%xmm%d, %d(%%rsp)" % (6 + k, 16 * k))
a("    mov (%r11), %rax")
a("    mov %rcx, %rdi")
a("    mov %rdx, %rsi")
a("    mov %r8, %rdx")
a("    mov %r9, %rcx")
a("    mov 48(%rbp), %r8")
a("    mov 56(%rbp), %r9")
a("    call *%rax")
a("aw_vk_th_ret:")
for k in range(10):
    a("    movaps %d(%%rsp), %%xmm%d" % (16 * k, 6 + k))
a("    add $160, %rsp")
a("    pop %rdi")
a("    pop %rsi")
a("    pop %rbp")
a("    ret")
a(".p2align 4")
a("aw_vk_th16:")  # 7 to 16 arguments: 10 stack slots copied
a("    push %rbp")
a("    mov %rsp, %rbp")
a("    push %rsi")
a("    push %rdi")
a("    sub $240, %rsp")
for k in range(10):
    a("    movaps %%xmm%d, %d(%%rsp)" % (6 + k, 80 + 16 * k))
for k in range(10):
    a("    mov %d(%%rbp), %%r10" % (64 + 8 * k))
    a("    mov %%r10, %d(%%rsp)" % (8 * k))
a("    mov (%r11), %rax")
a("    mov %rcx, %rdi")
a("    mov %rdx, %rsi")
a("    mov %r8, %rdx")
a("    mov %r9, %rcx")
a("    mov 48(%rbp), %r8")
a("    mov 56(%rbp), %r9")
a("    call *%rax")
for k in range(10):
    a("    movaps %d(%%rsp), %%xmm%d" % (80 + 16 * k, 6 + k))
a("    add $240, %rsp")
a("    pop %rdi")
a("    pop %rsi")
a("    pop %rbp")
a("    ret")
nstub = 0
for i, n in enumerate(names):
    if n in CUSTOM or n in cfuncs:
        continue
    ret, ps = proto_of(n)
    if len(ps) > 16:
        sys.exit("%s: %d parameters" % (n, len(ps)))
    for t, p, pn in ps:
        if not p and t in by_value:
            sys.exit("%s: %s %s passed by value: needs a C thunk" % (n, t, pn))
    th = "aw_vk_th4" if len(ps) <= 4 else "aw_vk_th6" if len(ps) <= 6 else "aw_vk_th16"
    a(".p2align 3")
    if n in exported:
        a(".globl __aw_vulkan_1_%s" % n)
        a(".type __aw_vulkan_1_%s, @function" % n)
        a("__aw_vulkan_1_%s:" % n)
    a("vk_s_%s:" % n)
    a("    lea vk_slot+%d(%%rip), %%r11" % (8 * i))
    for k, (t, p, pn) in enumerate(ps):
        if t == "VkAllocationCallbacks" and p:
            if k < 4:
                a("    xor %%%s, %%%s" % (ARGREG[k], ARGREG[k]))
            else:
                a("    movq $0, %d(%%rsp)" % (8 + 8 * k))
    a("    jmp %s" % th)
    nstub += 1

w("__asm__(")
for line in asm:
    w("    \"%s\\n\"" % line)
w(");")
w("")
for n in names:
    if n not in CUSTOM and n not in cfuncs:
        w("extern char vk_s_%s[];" % n)
w("")
w("void *const vk_stub[%d] = {" % len(names))
for n in names:
    if n in CUSTOM:
        w("    __aw_vulkan_1_%s," % n)
    elif n in cfuncs:
        w("    (void *)vk_c_%s," % n)
    else:
        w("    vk_s_%s," % n)
w("};")
w("")
w("/* exports of the vulkan_1 namespace (vulkan-1.dll); the hand-written ones are exported in vulkan_1.c */")
for n in names:
    if n in exported and n not in CUSTOM:
        if n in cfuncs:
            w("__asm__(\".globl __aw_vulkan_1_%s\\n\\t.set __aw_vulkan_1_%s, vk_c_%s\");" % (n, n, n))
            w("AW_EXPORT_ENTRY(vulkan_1, \"%s\", vk_c_%s)" % (n, n))
        else:
            w("extern char __aw_vulkan_1_%s[];" % n)
            w("AW_EXPORT_ENTRY(vulkan_1, \"%s\", __aw_vulkan_1_%s)" % (n, n))
w("#endif")
with open(OUT, "w") as f:
    f.write("\n".join(out) + "\n")
print("%s: %d commands, %d asm stubs, %d C thunks, %d custom, %d exported, %d extensions (%d hidden)" %
      (OUT, len(names), nstub, len(cfuncs), len(CUSTOM & set(names)), len([n for n in names if n in exported]),
       len(known_ext), len(callback_ext)))
print("x86: %d converting C thunks, %d pass-through stubs (%d shared thunks), %d commands and %d extensions "
      "not offered, %d structures described (%d converted), %d members" %
      (x86.stats[0], x86.stats[1], x86.stats[3], x86.stats[2], x86.stats[4], len(x86.order),
       sum(1 for d in x86.desc if d[4] & 1), len(x86.fields)))
