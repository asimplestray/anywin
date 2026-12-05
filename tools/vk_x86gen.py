"""x86 (32-bit) half of tools/gen_vk_thunks.py: what vulkan_thunks.c holds for a PE32 program.

A Win32 x86 program calls stdcall functions with structures laid out the Win32 way; the host's libvulkan
is cdecl and lays 64-bit members out the i386 way (see vk_model.py).  Per command the generator emits one of

    pass      no structure has to be converted: a stub `mov $slot, %eax / mov $alloc, %ecx / jmp pass_N`
              into a shared assembly thunk for N bytes of arguments (it re-pushes them on an aligned
              stack, replaces pAllocator, calls the host function and pops N bytes: stdcall <-> cdecl)
    convert   a C thunk that converts the structure arguments with the descriptors below
              (runtime/vulkan_conv32.c), calls the host function and copies results back
    custom    written by hand in vulkan_1.c
    --        cannot be converted (a union that needs a selector, ...): not offered

The descriptors (vkc_descs / vkc_fields / vkc_stypes) are interpreted by vulkan_conv32.c.
"""
import re
from vk_model import vulkan_api

# commands written by hand on x86 only (the descriptor-update template data is in the program's layout)
CUSTOM_X86 = {
    "vkCreateDescriptorUpdateTemplate", "vkCreateDescriptorUpdateTemplateKHR",
    "vkDestroyDescriptorUpdateTemplate", "vkDestroyDescriptorUpdateTemplateKHR",
    "vkUpdateDescriptorSetWithTemplate", "vkUpdateDescriptorSetWithTemplateKHR",
    "vkCmdPushDescriptorSetWithTemplate", "vkCmdPushDescriptorSetWithTemplateKHR",
    "vkCmdPushDescriptorSetWithTemplate2", "vkCmdPushDescriptorSetWithTemplate2KHR",
    # the wrappers of these messengers / callbacks live until the object is destroyed
    "vkCreateDebugUtilsMessengerEXT", "vkDestroyDebugUtilsMessengerEXT",
    "vkCreateDebugReportCallbackEXT", "vkDestroyDebugReportCallbackEXT",
}

# structures with callbacks that vulkan_x86.c wraps (the program's are stdcall, the host calls cdecl)
SUPPORTED_CALLBACKS = {"VkDebugUtilsMessengerCreateInfoEXT", "VkDebugReportCallbackCreateInfoEXT",
                       "VkDeviceDeviceMemoryReportCreateInfoEXT"}

# pointers that are only read for some values of a selector member of the same structure
IMAGE_DESCRIPTORS = [0, 1, 2, 3, 10, 1000440000, 1000440001]
BUFFER_DESCRIPTORS = [6, 7, 8, 9]
CONDS = {
    ("VkWriteDescriptorSet", "pImageInfo"): ("descriptorType", IMAGE_DESCRIPTORS),
    ("VkWriteDescriptorSet", "pBufferInfo"): ("descriptorType", BUFFER_DESCRIPTORS),
}


class X86Gen:
    def __init__(self, model, cmds, aliases, names, exported, known_ext, callback_ext, custom):
        self.m = model
        self.cmds, self.aliases, self.names, self.exported = cmds, aliases, names, exported
        self.known_ext, self.callback_ext = known_ext, callback_ext
        self.custom = custom | CUSTOM_X86
        self.unsupported = {}
        self.plans = {}
        self.build_descs()
        self.plan_commands()
        self.hide_extensions()

    # ------------------------------------------------------------------ descriptors
    def build_descs(self):
        m = self.m
        by_stype = {}
        for n, s in m.structs.items():
            if s.stype is not None and not s.union:
                if s.stype in by_stype:
                    raise SystemExit("sType %d of %s and %s" % (s.stype, by_stype[s.stype], n))
                by_stype[s.stype] = n
        self.stypes = sorted(by_stype)
        order = [by_stype[v] for v in self.stypes]
        extra = sorted(n for n, s in m.structs.items()
                       if n not in order and (m.W[n] or m.D[n]) and s.stype is None)
        self.order = order + extra
        self.index = {n: i for i, n in enumerate(self.order)}
        self.fields = []
        self.conds = []
        self.desc = []
        for n in self.order:
            self.desc.append(self.gen_desc(n))

    def di(self, t):
        return self.index[self.m.real(t)]

    def cond_index(self, sname, mname, s, L):
        r = CONDS.get((sname, mname))
        if not r:
            return 0
        sel = [i for i, x in enumerate(s.members) if x.name == r[0]][0]
        c = (L["woffs"][sel], L["hoffs"][sel], tuple(r[1]))
        if c not in self.conds:
            self.conds.append(c)
        return self.conds.index(c) + 1

    def gen_desc(self, n):
        m = self.m
        s = m.structs[n]
        L = m.lay[n]
        flags = (1 if m.D[n] else 0) | (2 if m.W[n] else 0) | (4 if n in m.bad else 0) | \
            (8 if n in m.cb and n not in m.bad else 0)
        first = len(self.fields)
        fl = []
        if n not in m.bad and (m.W[n] or m.D[n]):
            full = m.D[n]
            run = None  # [woff, hoff, length]

            def flush():
                nonlocal run
                if run:
                    fl.append((run[0], run[1], 0, run[2], 0xffff, 0xffff, 0, 0, 0))
                    run = None

            for i, x in enumerate(s.members):
                wo, ho = L["woffs"][i], L["hoffs"][i]
                k = m._kind(x)
                pointee = m.ptr_pointee(x)
                if x.name == "pNext" and x.stars:
                    flush()
                    fl.append((wo, ho, 0, 0, 0xffff, 0xffff, 3, 0, 0))  # VKC_CHAIN
                elif k == "ptr" and pointee and (m.W[pointee] or m.D[pointee]):
                    flush()
                    lw = lh = 0xffff
                    if x.lenidx >= 0:
                        lw, lh = L["woffs"][x.lenidx], L["hoffs"][x.lenidx]
                    fl.append((wo, ho, self.di(pointee), 0, lw, lh, 2, 1 if x.const_data else 0,
                               self.cond_index(n, x.name, s, L)))
                elif k in ("struct", "union") and (m.W[m.real(x.type)] or m.D[m.real(x.type)]):
                    flush()
                    fl.append((wo, ho, self.di(x.type), x.count, 0xffff, 0xffff, 1, 0, 0))
                elif full:
                    wl, hl = self.member_len(x)
                    ln = min(wl, hl)
                    if run and run[1] - run[0] == ho - wo and wo >= run[0]:
                        run[2] = max(run[2], wo + ln - run[0])
                    else:
                        flush()
                        run = [wo, ho, ln]
            flush()
        self.fields.extend(fl)
        return (L["wsize"], L["hsize"], first, len(fl), flags)

    def member_len(self, x):
        """bytes of a plain member (all array elements) in the Win32 and host layouts"""
        m = self.m
        k = m._kind(x)
        if k == "ptr":
            return 4, 4
        if k == "bits":
            sz = m.scalar_size(x.type) or 4
            return sz, sz
        if k in ("struct", "union"):
            l = m.lay[m.real(x.type)]
            return l["wsize"] * x.count, l["hsize"] * x.count
        sz = m.scalar_size(x.type)
        return sz * x.count, sz * x.count

    # ------------------------------------------------------------------ commands
    def proto(self, n):
        a = self.aliases.get(n, n)
        return self.cmds[a] if a in self.cmds else self.cmds[self.aliases[a]]

    def psize(self, x):
        if x.stars:
            return 4
        sz = self.m.scalar_size(x.type)
        if sz is None:
            raise SystemExit("parameter type %s of %s" % (x.type, x.name))
        return sz

    def ctype(self, x):
        if x.stars:
            return "void *"
        if x.type == "float":
            return "float"
        if x.type == "double":
            return "double"
        return "uint64_t" if self.psize(x) == 8 else "uint32_t"

    def ret_ctype(self, ret):
        if ret == "void":
            return "void"
        if ret.endswith("*"):
            return "void *"
        sz = self.m.scalar_size(ret)
        if sz is None:
            raise SystemExit("return type %s" % ret)
        return "uint64_t" if sz == 8 else "uint32_t"

    def count_expr(self, ps, x, post=False):
        """C expression for the element count of parameter x (a len naming another parameter)"""
        l = x.len.split(",")[0].strip()
        if not l or l == "1":
            return "1"
        for j, y in enumerate(ps):
            if y.name == l:
                if y.stars == 0 and self.psize(y) == 4 and self.m.scalar_size(y.type) == 4:
                    return "a%d" % j
                if y.stars == 1 and self.m.scalar_size(y.type) == 4 and not self.m.cat(y.type) in ("struct", "union"):
                    return "(a%d ? *(uint32_t *)a%d : 0)" % (j, j)
        return None

    def plan_commands(self):
        m = self.m
        for i, n in enumerate(self.names):
            if n in self.custom:
                continue
            ret, ps = self.proto(n)
            plan = {"conv": [], "alloc": None}
            bad = None
            off = 0
            for j, x in enumerate(ps):
                if x.type == "VkAllocationCallbacks" and x.stars == 1:
                    plan["alloc"] = (j, off)
                t = m.real(x.type)
                if x.stars and m.cat(t) in ("struct", "union") and (m.W[t] or m.D[t]):
                    if x.stars != 1:
                        bad = "%s: pointer to pointers to %s" % (x.name, t)
                    elif t in m.bad:
                        bad = "%s: %s (%s)" % (x.name, t, m.bad[t])
                    else:
                        cnt = self.count_expr(ps, x)
                        if cnt is None:
                            bad = "%s: length %r" % (x.name, x.len)
                        else:
                            plan["conv"].append((j, t, cnt, bool(x.const_data)))
                off += self.psize(x)
            plan["bytes"] = off
            if bad:
                self.unsupported[n] = bad
            self.plans[n] = plan

    def hide_extensions(self):
        m = self.m
        ext_el = {e.get("name"): e for e in m.root.find("extensions")}
        hidden = {}
        # extensions that x64 hides because of callbacks: offered when all their callbacks are wrapped
        self.extra_ext = sorted(n for n in self.callback_ext
                                if not any(m.real(t.get("name")) in m.bad for t in ext_el[n].iter("type")))
        for name in self.known_ext + self.extra_ext:
            e = ext_el[name]
            why = None
            for r in e.iter("command"):
                c = r.get("name")
                if c in self.unsupported:
                    why = "%s: %s" % (c, self.unsupported[c])
                    break
            if not why:
                for r in e.iter("type"):
                    t = m.real(r.get("name"))
                    if t in m.bad:
                        why = "%s: %s" % (t, m.bad[t])
                        break
            if why:
                hidden[name] = why
        for _ in range(8):  # extensions that require a hidden one
            for name in self.known_ext + self.extra_ext:
                if name in hidden:
                    continue
                req = ext_el[name].get("depends") or ext_el[name].get("requires") or ""
                for d in re.findall(r"VK_\w+", req):
                    if d in hidden:
                        hidden[name] = "requires %s" % d
                        break
        self.hidden_ext = hidden

    # ------------------------------------------------------------------ output
    def emit(self, w):
        m = self.m
        names = self.names
        w("#include \"vulkan_conv.h\"")
        w("/* the host's i386 libraries assume a 16-byte aligned stack at entry, a Windows caller gives 4 */")
        w("#define VKA __attribute__((force_align_arg_pointer))")
        w("")
        # ----- tables
        w("/* x86: commands that cannot be converted are not offered (vkGet*ProcAddr returns NULL) */")
        w("const unsigned char vk_cmd_ok[%d] = {" % len(names))
        ok = [0 if (n in self.unsupported) else 1 for n in names]
        for i in range(0, len(ok), 40):
            w("    " + ", ".join(str(x) for x in ok[i:i + 40]) + ",")
        w("};")
        w("")
        extra = [n for n in self.extra_ext if n not in self.hidden_ext]
        w("/* extensions that x64 hides because of the callbacks in their structures and that x86 offers */")
        w("const char *const vk_x86_extra_ext[%d] = {" % (len(extra) + 1))
        for e in extra:
            w("    \"%s\"," % e)
        w("    0};")
        w("")
        hid = sorted(self.hidden_ext)
        w("/* extensions of the list above that x86 does not offer */")
        w("const char *const vk_x86_hidden_ext[%d] = {" % (len(hid) + 1))
        for h in hid:
            w("    \"%s\",  /* %s */" % (h, self.hidden_ext[h]))
        w("    0};")
        w("")
        # descriptors
        w("/* structure descriptors for the Win32 <-> i386 conversion: %d structures, %d with a different layout" %
          (len(self.order), sum(1 for d in self.desc if d[4] & 1)))
        w(" * (D), %d more to walk (W), %d members */" % (sum(1 for d in self.desc if d[4] & 2 and not d[4] & 1),
                                                           len(self.fields)))
        w("const int vkc_nstypes = %d;" % len(self.stypes))
        w("const uint32_t vkc_stypes[%d] = {" % len(self.stypes))
        for i in range(0, len(self.stypes), 8):
            w("    " + ", ".join("%du" % v for v in self.stypes[i:i + 8]) + ",")
        w("};")
        w("const struct vkc_desc vkc_descs[%d] = {" % len(self.desc))
        for i, d in enumerate(self.desc):
            w("    {%d, %d, %d, %d, %d},  /* %d %s */" % (d[0], d[1], d[2], d[3], d[4], i, self.order[i]))
        w("};")
        w("const struct vkc_field vkc_fields[%d] = {" % max(1, len(self.fields)))
        for f in self.fields:
            w("    {%d, %d, %d, %d, %d, %d, %d, %d, %d, 0}," % f)
        w("};")
        w("const struct vkc_cond vkc_conds[%d] = {" % max(1, len(self.conds)))
        for c in self.conds:
            w("    {%d, %d, %d, {%s}}," % (c[0], c[1], len(c[2]), ", ".join(str(v) for v in c[2])))
        w("};")
        w("")
        for n in names:
            if n in self.custom:
                w("extern char __aw_vulkan_1_%s[];" % n)
        w("")
        # ----- C thunks
        cfuncs = set()
        for i, n in enumerate(names):
            if n in self.custom or n in self.unsupported:
                continue
            plan = self.plans[n]
            if not plan["conv"]:
                continue
            cfuncs.add(n)
            ret, ps = self.proto(n)
            rt = self.ret_ctype(ret)
            args = ", ".join("%s a%d" % (self.ctype(x), k) for k, x in enumerate(ps)) or "void"
            w("static VKA %s WINAPI vk_c_%s(%s)" % (rt, n, args))
            w("{")
            w("    struct vkc_arena A;")
            if rt != "void":
                w("    %s r;" % rt)
            conv = {j: (t, cnt, const) for j, t, cnt, const in plan["conv"]}
            for j, (t, cnt, const) in conv.items():
                if not const:
                    w("    size_t n%d = a%d ? (size_t)%s : 0;" % (j, j, cnt))
            w("    vkc_init(&A);")
            call = []
            for k, x in enumerate(ps):
                if k in conv:
                    t, cnt, const = conv[k]
                    if const:
                        w("    const void *h%d = vkc_in(&A, %d, a%d, %s);  /* %s */" % (k, self.index[t], k, cnt, t))
                    else:
                        w("    void *h%d = vkc_out_pre(&A, %d, a%d, n%d);  /* %s */" % (k, self.index[t], k, k, t))
                    call.append("h%d" % k)
                elif plan["alloc"] and plan["alloc"][0] == k:
                    call.append("aw_vk_alloc_conv(a%d)" % k)
                else:
                    call.append("a%d" % k)
            types = ", ".join(("const void *" if (k in conv or (plan["alloc"] and plan["alloc"][0] == k))
                               else self.ctype(x)) for k, x in enumerate(ps)) or "void"
            w("    %s((%s(*)(%s))vk_slot[%d])(%s);" % ("" if rt == "void" else "r = ", rt, types, i, ", ".join(call)))
            for j, (t, cnt, const) in conv.items():
                if not const:
                    pc = "n%d" % j
                    l = ps[j].len.split(",")[0].strip()
                    if l and l != "1":
                        for q, y in enumerate(ps):
                            if y.name == l and y.stars == 1:
                                pc = "(a%d && *(uint32_t *)a%d < n%d ? *(uint32_t *)a%d : n%d)" % (q, q, j, q, j)
                    w("    vkc_out_post(%d, h%d, a%d, %s);" % (self.index[t], j, j, pc))
            w("    vkc_done(&A);")
            if rt != "void":
                w("    return r;")
            w("}")
        w("")
        # ----- shared pass-through thunks and stubs
        asm = []
        a = asm.append
        a(".text")
        sizes = sorted({self.plans[n]["bytes"] for n in names
                        if n not in self.custom and n not in self.unsupported and n not in cfuncs})
        for nb in sizes:
            a(".p2align 4")
            a("aw_vk_pass_%d:" % nb)
            a("    push %ebp")
            a("    mov %esp, %ebp")
            a("    push %esi")
            a("    push %edi")
            a("    mov %eax, %esi")
            a("    mov %ecx, %edi")
            if nb:
                a("    sub $%d, %%esp" % ((nb + 15) // 16 * 16))
            a("    and $-16, %esp")
            for k in range(nb // 4):
                a("    mov %d(%%ebp), %%edx" % (8 + 4 * k))
                a("    mov %%edx, %d(%%esp)" % (4 * k))
            a("    test %edi, %edi")
            a("    jz 1f")
            a("    mov (%esp,%edi), %eax")
            a("    test %eax, %eax")
            a("    jz 1f")
            a("    sub $16, %esp")
            a("    mov %eax, (%esp)")
            a("    call aw_vk_alloc_conv")
            a("    add $16, %esp")
            a("    mov %eax, (%esp,%edi)")
            a("1:")
            a("    call *(%esi)")
            a("    lea -8(%ebp), %esp")
            a("    pop %edi")
            a("    pop %esi")
            a("    pop %ebp")
            a("    ret $%d" % nb)
        nstub = 0
        for i, n in enumerate(names):
            if n in self.custom or n in self.unsupported or n in cfuncs:
                continue
            plan = self.plans[n]
            a(".p2align 2")
            if n in self.exported:
                a(".globl __aw_vulkan_1_%s" % n)
                a(".type __aw_vulkan_1_%s, @function" % n)
                a("__aw_vulkan_1_%s:" % n)
            a("vk_s_%s:" % n)
            a("    mov $vk_slot+%d, %%eax" % (4 * i))
            ao = plan["alloc"][1] if plan["alloc"] else 0
            if plan["alloc"] and ao == 0:
                raise SystemExit("%s: allocator is the first parameter" % n)
            a("    mov $%d, %%ecx" % ao)
            a("    jmp aw_vk_pass_%d" % plan["bytes"])
            nstub += 1
        w("__asm__(")
        for line in asm:
            w("    \"%s\\n\"" % line)
        w(");")
        w("")
        for n in names:
            if n not in self.custom and n not in self.unsupported and n not in cfuncs:
                w("extern char vk_s_%s[];" % n)
        w("")
        w("void *const vk_stub[%d] = {" % len(names))
        for n in names:
            if n in self.custom:
                w("    __aw_vulkan_1_%s," % n)
            elif n in self.unsupported:
                w("    0,  /* %s */" % n)
            elif n in cfuncs:
                w("    (void *)vk_c_%s," % n)
            else:
                w("    vk_s_%s," % n)
        w("};")
        w("")
        w("/* exports of the vulkan_1 namespace (vulkan-1.dll); the hand-written ones are exported in vulkan_1.c */")
        for n in names:
            if n in self.exported and n not in self.custom and n not in self.unsupported:
                if n in cfuncs:
                    w("__asm__(\".globl __aw_vulkan_1_%s\\n\\t.set __aw_vulkan_1_%s, vk_c_%s\");" % (n, n, n))
                    w("AW_EXPORT_ENTRY(vulkan_1, \"%s\", vk_c_%s)" % (n, n))
                else:
                    w("extern char __aw_vulkan_1_%s[];" % n)
                    w("AW_EXPORT_ENTRY(vulkan_1, \"%s\", __aw_vulkan_1_%s)" % (n, n))
        self.stats = (len(cfuncs), nstub, len(self.unsupported), len(sizes), len(self.hidden_ext))
