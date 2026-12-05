#!/usr/bin/env python3
"""Generates runtime/wayland_proto.[ch]: the Wayland wire protocol, written out as C.

The runtime speaks the protocol itself (runtime/wayland-client.[ch]); this generator is what turns
the protocol description into code at build time.  For every request it emits a wrapper that appends
each argument with the appender its declared type calls for -- the signature is walked once, here,
instead of on every message -- and for every interface an event dispatcher that reads each argument
with the matching getter and calls the listener.

Usage: tools/gen_wayland_proto.py [XML...]        (no arguments: the standard protocols)

Without arguments it generates the core protocol plus the extensions the backend uses (xdg-shell,
cursor-shape, pointer-constraints), looking the XMLs up where wayland-protocols installs them, with
tests/protocols/ as the fallback for the unstable ones some distributions do not ship.  The output is
checked in, so a build needs neither this script nor wayland-scanner: only a C compiler.
"""
import os
import sys
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT_H = os.path.join(ROOT, "runtime", "wayland_proto.h")
OUT_C = os.path.join(ROOT, "runtime", "wayland_proto.c")

# The protocols the backend needs, in the order they are searched for.  The names are the ones the
# generated types and enums are prefixed with, so they must match the XML's interface names.
PROTOCOLS = [
    ("wayland", "wayland/wayland.xml", "wayland.xml"),
    ("xdg-shell", "stable/xdg-shell/xdg-shell.xml", "xdg-shell.xml"),
    ("cursor-shape-v1", "staging/cursor-shape/cursor-shape-v1.xml", "cursor-shape-v1.xml"),
    ("pointer-constraints-unstable-v1", "unstable/pointer-constraints/pointer-constraints-unstable-v1.xml",
     "pointer-constraints-unstable-v1.xml"),
]
XTRA_DIRS = [
    "/usr/share/wayland-protocols",
    "/usr/local/share/wayland-protocols",
    "/usr/share/qt6/wayland/protocols",
    os.path.join(ROOT, "tests", "protocols"),
]

C_TYPES = {
    "int": "int32_t",
    "uint": "uint32_t",
    "fixed": "wl_fixed_t",
    "string": "const char *",
    "array": "struct wl_array *",
    "fd": "int32_t",
}


def find_xml(relpath, basename):
    for base in ("/usr/share", "/usr/local/share"):
        cand = os.path.join(base, relpath)
        if os.path.isfile(cand):
            return cand
    for d in XTRA_DIRS:
        cand = os.path.join(d, relpath)
        if os.path.isfile(cand):
            return cand
        for dirpath, _dirnames, filenames in os.walk(d):
            if basename in filenames:
                return os.path.join(dirpath, basename)
    return None


class Arg:
    def __init__(self, el):
        self.name = el.get("name")
        self.type = el.get("type")
        self.iface = el.get("interface")
        self.allow_null = el.get("allow-null") == "true"
        # wayland-scanner's enum arguments are plain uint32_t/int32_t in the signature


class Message:
    def __init__(self, el):
        self.name = el.get("name")
        self.args = [Arg(a) for a in el.findall("arg")]
        self.destructor = el.get("type") == "destructor"
        self.since = int(el.get("since") or 1)
        self.opcode = -1


class Iface:
    def __init__(self, el, protocol):
        self.name = el.get("name")
        self.version = int(el.get("version"))
        self.protocol = protocol
        self.requests = [Message(r) for r in el.findall("request")]
        self.events = [Message(e) for e in el.findall("event")]
        for i, r in enumerate(self.requests):
            r.opcode = i
        for i, e in enumerate(self.events):
            e.opcode = i
        self.enums = []
        for e in el.findall("enum"):
            entries = []
            for i, entry in enumerate(e.findall("entry")):
                entries.append((entry.get("name"), int(entry.get("value"), 0) if entry.get("value") is not None else i))
            self.enums.append((e.get("name"), entries))
        self.macros = lambda: None  # placeholder, keeps linters quiet about attribute-only classes


def c_type(arg):
    """The C type of an argument."""
    if arg.type in C_TYPES:
        return C_TYPES[arg.type]
    if arg.type in ("object", "new_id"):
        if arg.iface:
            return "struct %s *" % arg.iface
        return "void *"
    raise SystemExit("gen_wayland_proto: unknown argument type %r" % arg.type)


def is_newid(arg):
    return arg.type == "new_id"


def load(paths):
    ifaces = []
    by_name = {}
    for path in paths:
        protocol = os.path.splitext(os.path.basename(path))[0]
        tree = ET.parse(path)
        for iel in tree.getroot().findall("interface"):
            iface = Iface(iel, protocol)
            ifaces.append(iface)
            by_name[iface.name] = iface
    # A protocol may produce an object of an interface it does not define (cursor-shape hands out a
    # tablet tool cursor device, and the tablet protocol is not one the backend implements).  The
    # object type and its wire name are all that is needed to carry it: no events, no requests.
    extra = []
    for iface in ifaces:
        for msg in iface.requests + iface.events:
            for arg in msg.args:
                if arg.iface and arg.iface not in by_name:
                    extra.append(arg.iface)
    for name in sorted(set(extra)):
        ext = Iface.__new__(Iface)
        ext.name = name
        ext.version = 1
        ext.protocol = "external"
        ext.requests = []
        ext.events = []
        ext.enums = []
        ifaces.append(ext)
        by_name[name] = ext
    return ifaces, by_name


def wrapper_name(iface, msg):
    return "%s_%s" % (iface.name, msg.name)


def param_list(iface, msg, names_only=False):
    """(type, name) for each C parameter of a request wrapper."""
    out = [("struct %s *" % iface.name, "obj")]
    if iface.name == "wl_registry" and msg.name == "bind":
        out += [("uint32_t", "name"), ("const struct wl_interface *", "interface"), ("uint32_t", "version")]
        return out
    for i, arg in enumerate(msg.args):
        if is_newid(arg):
            continue  # created by the wrapper, not passed in
        name = arg.name or ("arg%d" % i)
        out.append((c_type(arg), name))
    return out


def emit_header(ifaces, out):
    w = out.write
    w("/* Generated by tools/gen_wayland_proto.py from the Wayland protocol XMLs.  Do not edit.\n"
      " *\n"
      " * One wrapper per request, one listener struct and one dispatcher per interface.  The\n"
      " * wrappers append each argument with the appender its declared type calls for, so a message is\n"
      " * encoded by ordinary code rather than by walking a signature string at run time; the\n"
      " * dispatchers decode events the same way.  runtime/wayland-client.[ch] is the connection and\n"
      " * the wire format underneath. */\n")
    w("#ifndef ANYWIN_WAYLAND_PROTO_H\n#define ANYWIN_WAYLAND_PROTO_H\n\n#include \"wayland-client.h\"\n\n"
      "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n")

    for iface in ifaces:
        w("struct %s;\n" % iface.name)
    w("\n")

    for iface in ifaces:
        w("extern const struct wl_interface %s_interface;\n" % iface.name)
    w("\n")

    for iface in ifaces:
        for enum_name, entries in iface.enums:
            const = "%s_%s_" % (iface.name.upper(), enum_name.upper())
            w("enum %s_%s {\n" % (iface.name, enum_name))
            for name, value in entries:
                w("\t%s%s = %d,\n" % (const, name.upper().replace("-", "_"), value))
            w("};\n\n")

    for iface in ifaces:
        for msg in iface.requests:
            w("#define %s_%s %d\n" % (iface.name.upper(), msg.name.upper(), msg.opcode))
        w("\n")

    for iface in ifaces:
        if not iface.events:
            continue
        w("struct %s_listener {\n" % iface.name)
        for msg in iface.events:
            params = ", ".join(["void *data", "struct %s *obj" % iface.name] +
                               ["%s %s" % (c_type(a), a.name or ("arg%d" % i))
                                for i, a in enumerate(msg.args)])
            w("\tvoid (*%s)(%s);\n" % (msg.name, params))
        w("};\n\n")

    for iface in ifaces:
        name = iface.name
        for msg in iface.requests:
            params = param_list(iface, msg)
            ret = "void"
            nret = None
            if name == "wl_registry" and msg.name == "bind":
                ret = "void *"
                nret = "void *"
            else:
                for arg in msg.args:
                    if is_newid(arg):
                        ret = "struct %s *" % arg.iface
                        nret = ret
                        break
            plist = ", ".join("%s%s" % (t, "" if t.endswith("*") else " ") + n for t, n in params)
            w("static inline %s\n%s(%s)\n{\n" % (ret, wrapper_name(iface, msg), plist))
            w("\tstruct aw_wl_msg m;\n")
            if nret:
                w("\t%s new_obj;\n" % ("void *" if nret == "void *" else "struct wl_proxy *"))
            w("\taw_wl_begin(&m, (struct wl_proxy *)obj, %d);\n" % msg.opcode)
            if name == "wl_registry" and msg.name == "bind":
                w("\taw_wl_put_uint(&m, name);\n")
                w("\taw_wl_put_string(&m, interface ? interface->name : NULL);\n")
                w("\taw_wl_put_uint(&m, version);\n")
                w("\tnew_obj = aw_wl_newid(&m, interface, version);\n")
            else:
                for i, arg in enumerate(msg.args):
                    pname = arg.name or ("arg%d" % i)
                    if is_newid(arg):
                        w("\tnew_obj = aw_wl_newid(&m, &%s_interface, "
                          "((struct wl_proxy *)obj)->version);\n" % arg.iface)
                    elif arg.type == "int":
                        w("\taw_wl_put_int(&m, %s);\n" % pname)
                    elif arg.type == "uint":
                        w("\taw_wl_put_uint(&m, %s);\n" % pname)
                    elif arg.type == "fixed":
                        w("\taw_wl_put_fixed(&m, %s);\n" % pname)
                    elif arg.type == "string":
                        w("\taw_wl_put_string(&m, %s);\n" % pname)
                    elif arg.type == "object":
                        w("\taw_wl_put_object(&m, %s);\n" % pname)
                    elif arg.type == "array":
                        w("\taw_wl_put_array(&m, %s);\n" % pname)
                    elif arg.type == "fd":
                        w("\taw_wl_put_fd(&m, %s);\n" % pname)
                    else:
                        raise SystemExit("gen_wayland_proto: %s.%s: unknown argument type %r"
                                         % (name, msg.name, arg.type))
            w("\taw_wl_end_destroy(&m);\n" if msg.destructor else "\taw_wl_end(&m);\n")
            if nret:
                w("\treturn (%s)new_obj;\n" % nret)
            w("}\n\n")

        # An interface with no `destroy` request of its own still needs a way to drop the client-side
        # object: wl_pointer's destructor is `release`, wl_callback has none at all (a
        # wl_display.sync callback has nothing to send back).
        if not any(m.name == "destroy" for m in iface.requests):
            w("static inline void\n%s_destroy(struct %s *obj)\n{\n"
              "\twl_proxy_destroy((struct wl_proxy *)obj);\n}\n\n" % (name, name))

        if iface.events:
            w("static inline int\n%s_add_listener(struct %s *obj,"
              " const struct %s_listener *listener, void *data)\n{\n"
              "\treturn wl_proxy_add_listener((struct wl_proxy *)obj,"
              " (void (**)(void))listener, data);\n}\n\n" % (name, name, name))
        w("static inline void\n%s_set_user_data(struct %s *obj, void *user_data)\n{\n"
          "\twl_proxy_set_user_data((struct wl_proxy *)obj, user_data);\n}\n\n" % (name, name))
        w("static inline void *\n%s_get_user_data(struct %s *obj)\n{\n"
          "\treturn wl_proxy_get_user_data((struct wl_proxy *)obj);\n}\n\n" % (name, name))
        w("static inline uint32_t\n%s_get_version(struct %s *obj)\n{\n"
          "\treturn wl_proxy_get_version((struct wl_proxy *)obj);\n}\n\n" % (name, name))

    w("#ifdef __cplusplus\n}\n#endif\n\n#endif /* ANYWIN_WAYLAND_PROTO_H */\n")


def emit_source(ifaces, by_name, out):
    w = out.write
    w("/* Generated by tools/gen_wayland_proto.py from the Wayland protocol XMLs.  Do not edit. */\n"
      "#include \"wayland_proto.h\"\n\n")

    for iface in ifaces:
        if not iface.events:
            continue
        w("static void aw_wl_dispatch_%s(struct wl_proxy *proxy, uint32_t opcode, struct aw_wl_rd *rd)\n{\n"
          % iface.name)
        w("\tconst struct %s_listener *l = (const struct %s_listener *)proxy->listener;\n"
          % (iface.name, iface.name))
        w("\tstruct %s *obj = (struct %s *)proxy;\n" % (iface.name, iface.name))
        w("\tvoid *data = proxy->user_data;\n\n\tswitch (opcode) {\n")
        for msg in iface.events:
            w("\tcase %d: { /* %s */\n" % (msg.opcode, msg.name))
            decl, call = [], []
            for i, arg in enumerate(msg.args):
                pname = arg.name or ("arg%d" % i)
                decl.append("%s a%d = %s;" % (c_type(arg), i, getter_for(arg)))
                call.append("a%d" % i)
            for d in decl:
                w("\t\t%s\n" % d)
            args = ", ".join(["data", "obj"] + call)
            w("\t\tif (l && l->%s) l->%s(%s);\n" % (msg.name, msg.name, args))
            w("\t\tbreak;\n\t}\n")
        w("\tdefault:\n\t\tbreak;\n\t}\n}\n\n")

    for iface in ifaces:
        dispatch = ("aw_wl_dispatch_%s" % iface.name) if iface.events else "NULL"
        w("const struct wl_interface %s_interface = { \"%s\", %d, %d, %s };\n"
          % (iface.name, iface.name, iface.version, len(iface.events), dispatch))
    w("\n")


def getter_for(arg):
    table = {
        "int": "aw_wl_get_int(rd)",
        "uint": "aw_wl_get_uint(rd)",
        "fixed": "aw_wl_get_fixed(rd)",
        "string": "aw_wl_get_string(rd)",
        "array": "aw_wl_get_array(rd)",
        "fd": "aw_wl_get_fd(rd)",
    }
    if arg.type in table:
        return table[arg.type]
    if arg.type == "object":
        return "aw_wl_get_object(rd)"
    if arg.type == "new_id":
        return "aw_wl_get_newid(rd, &%s_interface)" % arg.iface
    raise SystemExit("gen_wayland_proto: unknown argument type %r" % arg.type)


def main(argv):
    paths = argv[1:]
    if not paths:
        for label, relpath, basename in PROTOCOLS:
            path = find_xml(relpath, basename)
            if not path:
                raise SystemExit("gen_wayland_proto: %s not found (install wayland-protocols)" % label)
            paths.append(path)
    ifaces, by_name = load(paths)
    with open(OUT_H, "w") as f:
        emit_header(ifaces, f)
    with open(OUT_C, "w") as f:
        emit_source(ifaces, by_name, f)
    for path in paths:
        print("  %s" % os.path.relpath(path, ROOT) if path.startswith(ROOT) else "  %s" % path)
    print("gen_wayland_proto: wrote runtime/wayland_proto.[ch]")


if __name__ == "__main__":
    main(sys.argv)
