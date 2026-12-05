#!/usr/bin/env python3
"""Checks the structure layouts that tools/vk_model.py computes against real compilers.

Usage: tools/vk_layout_check.py path/to/vk.xml [workdir]

Declares every Vulkan structure from the registry (members by size, pointers as void *, bitfields as in the
registry) and asserts the computed size and member offsets with the host's -m32 compiler (the i386 SysV
layout, 64-bit members 4-aligned) and, when installed, i686-w64-mingw32-gcc (the Win32 layout, 8-aligned).
Exit status 0 when both agree with the model, 77 when no compiler is available.
"""
import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vk_model

if len(sys.argv) < 2:
    sys.exit(__doc__)
m = vk_model.Model(sys.argv[1])


def decl_type(x):
    if x.stars:
        return "void *"
    c = m.cat(x.type)
    if c in ("struct", "union"):
        return "struct %s" % m.real(x.type)
    sz = m.scalar_size(x.type)
    if x.type in ("float", "double"):
        return x.type
    return {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}[sz]


def source(abi):
    out = ["#include <stdint.h>", "#include <stddef.h>"]
    done = set()

    def emit(n):
        if n in done:
            return
        done.add(n)
        s = m.structs[n]
        for x in s.members:
            if not x.stars and m.cat(x.type) in ("struct", "union"):
                emit(m.real(x.type))
        out.append("%s %s {" % ("union" if s.union else "struct", n))
        for x in s.members:
            arr = ("[%d]" % x.count) if x.count > 1 else ""
            bits = (":%d" % x.bits) if x.bits else ""
            t = decl_type(x)
            if t.startswith("struct ") and m.cat(x.type) == "union":
                t = "union " + t[7:]
            out.append("    %s %s%s%s;" % (t, x.name, arr, bits))
        out.append("};")

    for n in m.structs:
        emit(n)
    for n, s in m.structs.items():
        kw = "union" if s.union else "struct"
        L = m.lay[n]
        out.append("_Static_assert(sizeof(%s %s) == %d, \"%s size\");" % (kw, n, L[abi + "size"], n))
        out.append("_Static_assert(_Alignof(%s %s) == %d, \"%s align\");" % (kw, n, L[abi + "align"], n))
        for i, x in enumerate(s.members):
            if x.bits:
                continue
            out.append("_Static_assert(offsetof(%s %s, %s) == %d, \"%s.%s\");" %
                       (kw, n, x.name, L[abi + "offs"][i], n, x.name))
    return "\n".join(out) + "\n"


work = sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="vklayout")
os.makedirs(work, exist_ok=True)
status = 77
for abi, cc, flags in (("h", "gcc", ["-m32"]), ("w", "i686-w64-mingw32-gcc", [])):
    if not shutil.which(cc):
        print("vk_layout_check: no %s, %s layout not checked" % (cc, "host" if abi == "h" else "Win32"))
        continue
    path = os.path.join(work, "layout_%s.c" % abi)
    with open(path, "w") as f:
        f.write(source(abi))
    r = subprocess.run([cc] + flags + ["-std=gnu11", "-fsyntax-only", "-fmax-errors=20", path],
                       stderr=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    if r.returncode:
        print(r.stderr[:4000])
        print("vk_layout_check: FAIL (%s layout)" % ("host i386" if abi == "h" else "Win32"))
        sys.exit(1)
    print("vk_layout_check: %d structures: the %s layout matches the model" %
          (len(m.structs), "host i386" if abi == "h" else "Win32 x86"))
    status = 0
sys.exit(status)
