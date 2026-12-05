"""Vulkan registry model for tools/gen_vk_thunks.py: structure layouts on both ABIs and what the 32-bit
(x86) thunks have to convert.

A Win32 x86 program and the host's i386 libvulkan disagree about structures in one way: Win32 aligns
64-bit members (uint64_t, int64_t, double, VkDeviceSize, VkDeviceAddress and the non-dispatchable handles,
which are uint64_t on 32-bit) to 8, the i386 SysV ABI to 4.  A structure that holds such a member after a
4-byte one gets different member offsets and possibly a different size, and so do arrays of it and every
structure that embeds it.  The model computes both layouts from the registry and decides per structure:

    layout_diff   a member offset or the size differs between the two ABIs
    D             the structure must be converted: layout_diff, a callback pointer (the program's is stdcall:
                  a host-callable wrapper replaces it), or a member (by value or through a pointer) of a
                  type that must be
    W             the structure must be walked: D, or it can reach a pNext chain (whose nodes are only
                  known at run time) through itself, a by-value member or a pointer member
    unsupported   the structure holds something this converter does not handle (a union whose members need
                  conversion, a pointer to pointers of such structures, a length expression it does not
                  know); commands and extensions that need it are not offered on x86.
"""
import re
import xml.etree.ElementTree as ET


def vulkan_api(e):
    a = e.get("api")
    return not a or "vulkan" in a.split(",")


# size of the types the registry does not define (all are the same for both ABIs except 64-bit ones, whose
# alignment differs and which are listed with their size)
SCALARS = {"char": 1, "uint8_t": 1, "int8_t": 1, "uint16_t": 2, "int16_t": 2, "int": 4, "int32_t": 4,
           "uint32_t": 4, "float": 4, "size_t": 4, "uint64_t": 8, "int64_t": 8, "double": 8,
           "DWORD": 4, "HANDLE": 4, "HINSTANCE": 4, "HWND": 4, "HMONITOR": 4, "LPCWSTR": 4, "Window": 4,
           "xcb_window_t": 4, "xcb_visualid_t": 4, "VisualID": 4, "RROutput": 4, "zx_handle_t": 4, "GgpFrameToken": 4, "GgpStreamDescriptor": 4,
           "IOSurfaceRef": 4, "MTLBuffer_id": 4, "MTLCommandQueue_id": 4, "MTLDevice_id": 4,
           "MTLSharedEvent_id": 4, "MTLTexture_id": 4, "NvSciBufAttrList": 4, "NvSciBufObj": 4,
           "NvSciSyncAttrList": 4, "NvSciSyncObj": 4, "VkBool32": 4, "VkFlags": 4, "VkSampleMask": 4,
           "VkFlags64": 8, "VkDeviceSize": 8, "VkDeviceAddress": 8, "VkRemoteAddressNV": 4}
CALLBACK_PTYPES = re.compile(r"PFN_")


class Member:
    pass


class Struct:
    pass


class Model:
    def __init__(self, path, supported_callbacks=()):
        """supported_callbacks: structures holding callback pointers that the runtime wraps"""
        self.supported_callbacks = set(supported_callbacks)
        self.root = ET.parse(path).getroot()
        r = self.root
        self.types = {}
        self.alias = {}
        for t in r.find("types"):
            n = t.get("name")
            if not n and t.find("name") is not None:
                n = t.find("name").text
            if not n and t.find("proto") is not None:  # function pointer typedefs
                n = t.find("proto").find("name").text
            if not n or not vulkan_api(t):
                continue
            if t.get("alias"):
                self.alias[n] = t.get("alias")
            else:
                self.types[n] = t
        self.consts = {}
        for e in r.iter("enums"):
            if e.get("name") == "API Constants":
                for c in e.findall("enum"):
                    if c.get("value", "").isdigit():
                        self.consts[c.get("name")] = int(c.get("value"))
        self._enum_values()
        self.structs = {}
        for n, t in self.types.items():
            if t.get("category") in ("struct", "union"):
                self.structs[n] = self._parse_struct(n, t)
        self._layout_all()
        self._classify()

    # ------------------------------------------------------------------ names and kinds
    def real(self, n):
        while n in self.alias:
            n = self.alias[n]
        return n

    def cat(self, n):
        n = self.real(n)
        t = self.types.get(n)
        return t.get("category") if t is not None else None

    def scalar_size(self, n):
        """size of a non-struct type (None for structs / unknown)"""
        n = self.real(n)
        if n in SCALARS:
            return SCALARS[n]
        c = self.cat(n)
        t = self.types.get(n)
        if c == "handle":
            return 8 if "NON_DISPATCHABLE" in "".join(t.itertext()) else 4
        if c == "enum":
            return 8 if t.get("bitwidth") == "64" else 4
        if c == "bitmask":
            return 8 if t.find("type") is not None and t.find("type").text == "VkFlags64" else 4
        if c == "funcpointer":
            return 4
        if n.startswith("StdVideo"):  # only enumerations are held by value
            return 4
        return None

    # ------------------------------------------------------------------ structure type values
    def _enum_values(self):
        vals = {}
        pend = []
        for e in self.root.iter("enums"):
            if e.get("name") == "VkStructureType":
                for c in e.findall("enum"):
                    if c.get("value"):
                        vals[c.get("name")] = int(c.get("value"), 0)
                    elif c.get("alias"):
                        pend.append((c.get("name"), c.get("alias")))
        for parent in list(self.root.find("extensions")) + list(self.root.findall("feature")):
            if not vulkan_api(parent):
                continue
            num = parent.get("number")
            for c in parent.iter("enum"):
                if c.get("extends") != "VkStructureType":
                    continue
                if c.get("alias"):
                    pend.append((c.get("name"), c.get("alias")))
                    continue
                ext = c.get("extnumber") or num
                if c.get("offset") is not None and ext:
                    v = 1000000000 + (int(ext) - 1) * 1000 + int(c.get("offset"))
                    vals[c.get("name")] = -v if c.get("dir") == "-" else v
                elif c.get("value"):
                    vals[c.get("name")] = int(c.get("value"), 0)
        for _ in range(4):
            for n, a in pend:
                if a in vals:
                    vals[n] = vals[a]
        self.stype_values = vals

    # ------------------------------------------------------------------ members
    def _decl(self, m):
        """(text before the name, text after the name), comments left out"""
        parts = [m.text or ""]
        pre = post = None
        for c in m:
            if c.tag == "name":
                pre = "".join(parts)
                parts = []
            elif c.tag != "comment":
                parts.append(c.text or "")
            parts.append(c.tail or "")
        return pre, "".join(parts)

    def _parse_member(self, m):
        x = Member()
        x.name = m.find("name").text
        x.type = m.find("type").text
        pre, post = self._decl(m)
        pre_t = pre.split(x.type, 1)
        before = pre_t[0]
        after = pre_t[1] if len(pre_t) > 1 else ""
        x.stars = after.count("*")
        x.base_const = "const" in before
        # constness of each pointer level, innermost (closest to the type) first
        lv = []
        cur = False
        for tok in re.findall(r"\*|const", after):
            if tok == "const":
                cur = True
            else:
                lv.append(None)
                if len(lv) > 1:
                    lv[-2] = cur
                cur = False
        x.ptr_const = lv  # constness of pointee at each level is not needed beyond `const_data`
        x.const_data = x.base_const  # the data the innermost pointer reaches is read-only
        dims = []
        for d in re.findall(r"\[(\w+)\]", post):
            dims.append(int(d) if d.isdigit() else self.consts[d])
        x.count = 1
        for d in dims:
            x.count *= d
        mb = re.search(r":(\d+)", post)
        x.bits = int(mb.group(1)) if mb else 0
        x.len = (m.get("altlen") or m.get("len") or "")
        x.len_raw = m.get("len") or ""
        x.optional = m.get("optional")
        x.selector = m.get("selector")
        x.values = m.get("values")
        x.api_ok = vulkan_api(m)
        return x

    def _parse_struct(self, name, t):
        s = Struct()
        s.name = name
        s.union = t.get("category") == "union"
        s.returnedonly = t.get("returnedonly") == "true"
        s.members = [self._parse_member(m) for m in t.findall("member") if vulkan_api(m)]
        s.extends = [e for e in (t.get("structextends") or "").split(",") if e]
        s.stype = None
        for m in s.members:
            if m.name == "sType" and m.values:
                s.stype = self.stype_values.get(m.values.split(",")[0])
        s.has_pnext = any(m.name == "pNext" and m.stars for m in s.members)
        s.unsupported = None
        return s

    # ------------------------------------------------------------------ layout
    def _kind(self, x):
        """pointer / struct / union / scalar / bits"""
        if x.stars:
            return "ptr"
        if x.bits:
            return "bits"
        c = self.cat(x.type)
        if c in ("struct", "union"):
            return c
        return "scalar"

    def _layout_all(self):
        self.lay = {}
        for n in self.structs:
            self._layout(n)

    def _msize(self, x, abi):
        """(size, align) of one element of member x for abi 'w' (Win32) or 'h' (host i386)"""
        k = self._kind(x)
        if k == "ptr":
            return 4, 4
        if k == "bits":
            return self.scalar_size(x.type) or 4, self.scalar_size(x.type) or 4
        if k in ("struct", "union"):
            l = self._layout(self.real(x.type))
            return l[abi + "size"], l[abi + "align"]
        s = self.scalar_size(x.type)
        if s is None:
            raise SystemExit("unknown size of type %s (member %s)" % (x.type, x.name))
        return s, (s if abi == "w" else min(s, 4))

    def _layout(self, n):
        n = self.real(n)
        if n in self.lay:
            return self.lay[n]
        s = self.structs[n]
        res = {}
        for abi in "wh":
            off = 0
            amax = 1
            offs = []
            bit_unit = None  # [type size, bits used, unit offset]
            for x in s.members:
                if x.bits:
                    sz, al = self._msize(x, abi)
                    if bit_unit and bit_unit[0] == sz and bit_unit[1] + x.bits <= sz * 8:
                        offs.append(bit_unit[2])
                        bit_unit[1] += x.bits
                        continue
                    off = (off + al - 1) // al * al
                    bit_unit = [sz, x.bits, off]
                    offs.append(off)
                    off += sz
                    amax = max(amax, al)
                    continue
                bit_unit = None
                sz, al = self._msize(x, abi)
                if s.union:
                    offs.append(0)
                    off = max(off, sz * x.count)
                else:
                    off = (off + al - 1) // al * al
                    offs.append(off)
                    off += sz * x.count
                amax = max(amax, al)
            size = (off + amax - 1) // amax * amax
            res[abi + "size"] = size
            res[abi + "align"] = amax
            res[abi + "offs"] = offs
        self.lay[n] = res
        # the member size (all elements) in both layouts, for the conversion descriptors
        return res

    # ------------------------------------------------------------------ what needs converting
    def ptr_pointee(self, x):
        """the struct a pointer member / parameter points to (single level), else None"""
        if x.stars == 1 and self.cat(x.type) in ("struct", "union"):
            return self.real(x.type)
        return None

    def _classify(self):
        self.layout_diff = {}
        self.D = {}
        self.W = {}
        self.bad = {}  # struct -> reason it is unsupported

        def ld(n):
            if n in self.layout_diff:
                return self.layout_diff[n]
            self.layout_diff[n] = False  # no by-value cycles exist
            l = self.lay[n]
            s = self.structs[n]
            d = l["wsize"] != l["hsize"]
            for i, x in enumerate(s.members):
                if l["woffs"][i] != l["hoffs"][i]:
                    d = True
                k = self._kind(x)
                if k in ("struct", "union") and ld(self.real(x.type)):
                    d = True
            self.layout_diff[n] = d
            return d

        for n in self.structs:
            ld(n)
        # D / W / unsupported: fixed point over pointer members (cycles through pointers are possible)
        # structures with callbacks (not VkAllocationCallbacks, which the commands take as a parameter)
        self.cb = set()
        for n, s in self.structs.items():
            if n != "VkAllocationCallbacks" and any(
                    self.cat(x.type) == "funcpointer" and not x.stars for x in s.members):
                self.cb.add(n)
        for n in self.structs:
            self.D[n] = self.layout_diff[n] or n in self.cb
            self.W[n] = self.D[n] or self.structs[n].has_pnext
        changed = True
        while changed:
            changed = False
            for n, s in self.structs.items():
                for x in s.members:
                    k = self._kind(x)
                    t = None
                    if k in ("struct", "union"):
                        t = self.real(x.type)
                    elif k == "ptr":
                        t = self.ptr_pointee(x)
                    if not t:
                        continue
                    if self.D[t] and not self.D[n]:
                        self.D[n] = changed = True
                    if (self.W[t] or self.D[t]) and not self.W[n]:
                        self.W[n] = changed = True
        # unions: members are overlaid, so a union whose members need conversion needs a selector
        # (not supported); a union of plain data is copied
        for n, s in self.structs.items():
            if s.union and (self.W[n] or self.D[n] and False):
                self.bad[n] = "union with members that need conversion"
        for n in self.cb - self.supported_callbacks:
            self.bad[n] = "callback not converted"
        # members this converter does not handle
        for n, s in self.structs.items():
            for x in s.members:
                x.lenidx = -1
                t = self.ptr_pointee(x)
                if t and (self.W[t] or self.D[t]) and x.name != "pNext":
                    l = x.len.split(",")[0].strip()
                    if l and l != "1":
                        j = [i for i, y in enumerate(s.members) if y.name == l]
                        if j and not s.members[j[0]].stars and s.members[j[0]].count == 1 and \
                                self.scalar_size(s.members[j[0]].type) == 4:
                            x.lenidx = j[0]
                        else:
                            self.bad.setdefault(n, "length %r of %s not understood" % (x.len, x.name))
                if self._kind(x) == "ptr" and x.stars >= 2:
                    t = self.real(x.type)
                    if self.cat(t) in ("struct", "union") and (self.W[t] or self.D[t]):
                        self.bad.setdefault(n, "pointer to pointers to %s" % t)
        changed = True
        while changed:
            changed = False
            for n, s in self.structs.items():
                if n in self.bad:
                    continue
                for x in s.members:
                    k = self._kind(x)
                    t = None
                    if k in ("struct", "union"):
                        t = self.real(x.type)
                    elif k == "ptr":
                        t = self.ptr_pointee(x)
                    if t and t in self.bad:
                        self.bad[n] = "member %s: %s" % (x.name, self.bad[t])
                        changed = True
                        break
        for n in self.structs:
            self.structs[n].unsupported = self.bad.get(n)


def parse_commands(model):
    """name -> (return type, [Member-like params]); aliases name -> target"""
    cmds, aliases = {}, {}
    for c in model.root.find("commands"):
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
            params.append(model._parse_member(p))
        cmds[name] = (ret, params)
    return cmds, aliases
