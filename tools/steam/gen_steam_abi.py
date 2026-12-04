#!/usr/bin/env python3
"""Generate runtime/steam_abi_gen.h: how a Windows game's calls into steamclient64.dll map onto the
native Linux steamclient.so.

Input: the Steamworks SDK headers, one directory per SDK release, named steamworks_sdk_<version>
(Proton keeps every public release in lsteamclient/: clone https://github.com/ValveSoftware/Proton
and pass its lsteamclient directory). Needs clang and the libclang Python bindings.

    python3 -I tools/steam/gen_steam_abi.py /path/to/Proton/lsteamclient > runtime/steam_abi_gen.h

For every interface version (ISteamUser "SteamUser023", ...) it records, per Windows vtable slot:
  - the native slot. MSVC groups overloaded virtual methods and lays each group out in reverse
    declaration order, GCC keeps declaration order, so the two differ wherever a name is overloaded
    (ISteamUserStats::GetStat/SetStat, ...). The Windows order is read from clang's own MSVC vtable
    dump, not re-derived.
  - the argument classes: integer, floating point (Windows passes it by position, SysV packs it), or
    an 8-byte class Windows passes by value and GCC by invisible reference (CGameID).
  - the return: MSVC returns every struct from an instance method through a hidden pointer after
    `this`; SysV returns small trivially copyable ones in registers.
  - struct arguments whose layout differs: Windows packs the callback structs to 8 bytes, Linux to 4,
    so a pointer to one has to be converted around the call.
  - methods that return another interface, and the methods that need hand-written handling
    (function pointers, objects the client calls back, paths).
It also records every callback struct (id, Windows and Linux size, conversion), for callbacks and
call results.
"""
import os
import re
import subprocess
import sys
import tempfile

from clang.cindex import CursorKind, Index, TypeKind

HEADERS = [
    "steam_api.h", "isteambilling.h", "isteamappticket.h", "isteamgameserver.h",
    "isteamgameserverstats.h", "isteamgamestats.h", "isteammasterserverupdater.h",
    "isteamgamecoordinator.h", "isteamparentalsettings.h", "isteamnetworkingmessages.h",
    "isteamnetworkingsockets.h", "isteamnetworkingsocketsserialized.h", "isteamnetworkingutils.h",
    "steamnetworkingfakeip.h", "isteamtimeline.h",
]

CLASSES = {
    "ISteamApps", "ISteamAppList", "ISteamClient", "ISteamController", "ISteamGameSearch",
    "ISteamFriends", "ISteamHTMLSurface", "ISteamHTTP", "ISteamInput", "ISteamInventory",
    "ISteamMatchmaking", "ISteamMatchmakingServers", "ISteamMusic", "ISteamMusicRemote",
    "ISteamNetworking", "ISteamParties", "ISteamRemotePlay", "ISteamRemoteStorage",
    "ISteamScreenshots", "ISteamUGC", "ISteamUnifiedMessages", "ISteamUser", "ISteamUserStats",
    "ISteamUtils", "ISteamVideo", "ISteamBilling", "ISteamAppTicket", "ISteamGameServer",
    "ISteamGameServerStats", "ISteamGameStats", "ISteamMasterServerUpdater",
    "ISteamGameCoordinator", "ISteamParentalSettings", "ISteamNetworkingMessages",
    "ISteamNetworkingSockets", "ISteamNetworkingSocketsSerialized", "ISteamNetworkingUtils",
    "ISteamNetworkingFakeUDPPort", "ISteamTimeline",
}

# Interface versions games ask for that never shipped in a public SDK but are binary compatible
# with a published one (the list Proton keeps).
VERSION_ALIASES = {
    "SteamUtils004": ["SteamUtils003"],
    "SteamUtils002": ["SteamUtils001"],
    "SteamGameServer008": ["SteamGameServer007", "SteamGameServer006"],
    "SteamNetworkingSocketsSerialized002": ["SteamNetworkingSocketsSerialized001"],
    "STEAMAPPS_INTERFACE_VERSION001": ["SteamApps001"],
    "SteamNetworkingSockets002": ["SteamNetworkingSockets003"],
}

# Methods the generic forwarding cannot express: the runtime has a handler for each (steamclient.c).
MANUAL = {
    "ISteamUtils_GetAPICallResult": "API_CALL_RESULT",
    "ISteamNetworkingUtils_SetConfigValue": "NET_CONFIG",
    # SteamMatchMakingServers001's response object predates the one the runtime wraps.
    "ISteamMatchmakingServers_ServerFriends": "UNSUPPORTED",
}

# Function pointers the game hands to the client, which calls them with the SysV convention: the
# runtime passes a wrapper of its own that calls the game's function. Keyed by the typedef name.
FN_TYPES = {
    "SteamAPIWarningMessageHook_t": "WARNING",
    "SteamAPI_CheckCallbackRegistered_t": "CHECK_CALLBACK",
    "SteamAPI_PostAPIResultInProcess_t": "POST_RESULT",
    "void (*)()": "VOID",
    "FSteamNetworkingSocketsDebugOutput": "NET_DEBUG",
    "SteamInputActionEventCallbackPointer": "INPUT_ACTION",
}

# Objects the game implements and the client calls back (ISteamMatchmakingServers queries).
RESPONSE_CLASSES = {
    "ISteamMatchmakingServerListResponse": 0,
    "ISteamMatchmakingPingResponse": 1,
    "ISteamMatchmakingPlayersResponse": 2,
    "ISteamMatchmakingRulesResponse": 3,
}

# Path arguments and results: the game sees Windows paths, the client Unix ones.
PATH_OUT = {  # method: (buffer parameter, length parameter)
    "ISteamApps_GetAppInstallDir": ("pchFolder", "cchFolderBufferSize"),
    "ISteamAppList_GetAppInstallDir": ("pchDirectory", "cchNameMax"),
    "ISteamUGC_GetItemInstallInfo": ("pchFolder", "cchFolderSize"),
    "ISteamUser_GetUserDataFolder": ("pchBuffer", "cubBuffer"),
}
PATH_IN = {  # method: parameters
    "ISteamApps_GetFileDetails": ["pszFileName"],
    "ISteamRemoteStorage_PublishWorkshopFile": ["pchFile", "pchPreviewFile"],
    "ISteamRemoteStorage_UpdatePublishedFileFile": ["pchFile"],
    "ISteamRemoteStorage_UpdatePublishedFilePreviewFile": ["pchPreviewFile"],
    "ISteamRemoteStorage_PublishVideo": ["pchPreviewFile"],
    "ISteamRemoteStorage_UGCDownloadToLocation": ["pchLocation"],
    "ISteamScreenshots_AddScreenshotToLibrary": ["pchFilename", "pchThumbnailFilename"],
    "ISteamScreenshots_AddVRScreenshotToLibrary": ["pchFilename", "pchVRFilename"],
    "ISteamUGC_SetItemContent": ["pszContentFolder"],
    "ISteamUGC_SetItemPreview": ["pszPreviewFile"],
    "ISteamUGC_AddItemPreviewFile": ["pszPreviewFile"],
    "ISteamUGC_UpdateItemPreviewFile": ["pszPreviewFile"],
    "ISteamUGC_BInitWorkshopForGameServer": ["pszFolder"],
    "ISteamUtils_CheckFileSignature": ["szFileName"],
    "ISteamController_Init": ["pchAbsolutePathToControllerConfigVDF"],
    "ISteamInput_SetInputActionManifestFilePath": ["pchInputActionManifestAbsolutePath"],
}
# Struct pointers that are arrays: method -> (array parameter, element count parameter).
ARRAY_COUNT = {
    "ISteamParties_GetAvailableBeaconLocations": ("pLocationList", "uMaxNumLocations"),
}

PATH_RET = {  # methods returning a path to a file the client owns (controller glyphs)
    "ISteamInput_GetGlyphForActionOrigin", "ISteamInput_GetGlyphPNGForActionOrigin",
    "ISteamInput_GetGlyphSVGForActionOrigin", "ISteamInput_GetGlyphForActionOrigin_Legacy",
    "ISteamInput_GetGlyphForXboxOrigin", "ISteamController_GetGlyphForActionOrigin",
    "ISteamController_GetGlyphForXboxOrigin",
}

DEFINE_VERSION = re.compile(r'^#define\s*(STEAM\w*_VERSION\w*)\s*"(.*)"')


def die(msg):
    sys.stderr.write(f"gen_steam_abi: {msg}\n")
    sys.exit(1)


def sdk_key(name):
    m = re.match(r"steamworks_sdk_(\d+)(\w*)$", name)
    return (int(m.group(1)), m.group(2)) if m else None


# ---------------------------------------------------------------- parsing

def parse(sdkdir, abi, resource):
    def used(h):
        path = os.path.join(sdkdir, h)
        if not os.path.exists(path):
            return False
        with open(path, errors="replace") as f:
            return "#error \"This file isn't used any more\"" not in f.read()
    src = "".join(f'#include "{sdkdir}/{h}"\n' for h in HEADERS if used(h))
    args = ["-x", "c++", "-m64", f"-I{resource}/include"]
    if abi == "w":
        args += ["-D_WIN32", "-U__linux__", "-fms-extensions", "-mms-bitfields",
                 "-Wno-ignored-attributes", "-Wno-incompatible-ms-struct"]
    else:
        args += ["-DGNUC"]
    tu = Index.create().parse("source.cpp", args=args, unsaved_files=[("source.cpp", src)])
    errs = [d for d in tu.diagnostics if d.severity >= 3]
    if errs:
        die(f"{sdkdir} ({abi}): " + "; ".join(str(d) for d in errs[:3]))
    return tu, src


def msvc_vtables(src, classes):
    """Slot of every virtual method, from clang's MSVC vtable dump: {class: {displayname: slot}}."""
    with tempfile.TemporaryDirectory() as tmp:
        inc = os.path.join(tmp, "inc")
        os.mkdir(inc)
        # The MSVC target has no C library headers here; the SDK needs only a few declarations.
        decls = ("#pragma once\n#include <stddef.h>\n#define assert(x) ((void)0)\nextern \"C\" {\n"
                 "void *memset(void*,int,size_t); void *memcpy(void*,const void*,size_t);\n"
                 "size_t strlen(const char*); int strcmp(const char*,const char*);\n"
                 "int strncmp(const char*,const char*,size_t); char *strncpy(char*,const char*,size_t);\n"
                 "int sprintf(char*,const char*,...); void free(void*); void *malloc(size_t);\n"
                 "int atoi(const char*); int snprintf(char*,size_t,const char*,...);\n"
                 "int _snprintf(char*,size_t,const char*,...); int sprintf_s(char*,size_t,const char*,...);\n"
                 "int vsnprintf(char*,size_t,const char*,__builtin_va_list); char *strcpy(char*,const char*);\n"
                 "char *strchr(const char*,int); char *strstr(const char*,const char*); int memcmp(const void*,const void*,size_t);\n"
                 "char *strncat(char*,const char*,size_t); int _stricmp(const char*,const char*);\n"
                 "int strcasecmp(const char*,const char*); unsigned long strtoul(const char*,char**,int);\n"
                 "long long _strtoui64(const char*,char**,int); unsigned long long strtoull(const char*,char**,int);\n"
                 "char *_strdup(const char*); void *memmove(void*,const void*,size_t);\n}\n")
        for h in ("string.h", "stdio.h", "stdlib.h", "assert.h", "limits.h", "wchar.h"):
            with open(os.path.join(inc, h), "w") as f:
                f.write(decls)
        path = os.path.join(tmp, "vt.cpp")
        with open(path, "w") as f:
            f.write(src)
            # Emitting a derived class's constructor builds its vftable, which dumps the slot of
            # every method it inherits.
            for c in classes:
                f.write(f"struct __impl_{c} : public {c} {{ __impl_{c}(); }};\n"
                        f"__impl_{c}::__impl_{c}() {{}}\n")
        out = subprocess.run(
            ["clang++", "-target", "x86_64-pc-windows-msvc", "-ffreestanding", "-fms-extensions",
             "-D_WIN32", "-U__linux__", "-Wno-everything", f"-I{inc}", "-Xclang",
             "-fdump-vtable-layouts", "-S", "-emit-llvm", "-o", os.devnull, path],
            capture_output=True, text=True)
        text = out.stdout + out.stderr
        if "VFTable indices" not in text:
            die("MSVC vtable dump failed: " + "\n".join(l for l in text.splitlines() if "error" in l)[:2000])
    slots = {}
    cur = None
    for line in text.splitlines():
        m = re.match(r"VFTable indices for '(\w+)' \((\d+) entr(?:y|ies)\)\.", line)
        if m:
            cur = slots.setdefault(m.group(1), {})
            continue
        m = re.match(r"\s+(\d+) \| (.*)$", line)
        if m and cur is not None:
            sig = re.sub(r" \[(pure|scalar deleting|vector deleting)\]$", "", m.group(2))
            # "bool ISteamUserStats::GetStat(const char *, float *)" -> "GetStat(const char *, float *)"
            cur[sig[sig.find("::") + 2:]] = int(m.group(1))
            continue
        if not line.strip():
            cur = None
    return slots


# ---------------------------------------------------------------- types

FLOATS = (TypeKind.FLOAT, TypeKind.DOUBLE)


def canon(t):
    return t.get_canonical()


def is_record(t):
    return canon(t).kind == TypeKind.RECORD


def nontrivial_for_calls(t):
    """GCC passes and returns a class with a user-declared copy constructor or destructor by invisible
    reference (CGameID)."""
    decl = canon(t).get_declaration()
    for c in decl.get_children():
        if c.kind == CursorKind.DESTRUCTOR:
            return True
        if c.kind == CursorKind.CONSTRUCTOR and (c.is_copy_constructor() or c.is_move_constructor()):
            return True
    return False


def leaves(t, base=0):
    """Scalar leaves of a type: (offset, size, kind) with kind 'f' float/double, 'i' anything else.
    Unions and bitfield runs are opaque blocks."""
    t = canon(t)
    if t.kind == TypeKind.RECORD:
        decl = t.get_declaration()
        if decl.kind == CursorKind.UNION_DECL:
            return [(base, t.get_size(), "i")]
        out = []
        for f in t.get_fields():
            off = f.get_field_offsetof()
            if f.is_bitfield():
                return [(base, t.get_size(), "i")]
            out += leaves(f.type, base + off // 8)
        return out
    if t.kind == TypeKind.CONSTANTARRAY:
        el = canon(t.get_array_element_type())
        n = t.get_array_size()
        es = el.get_size()
        if el.kind == TypeKind.RECORD:
            out = []
            for i in range(n):
                out += leaves(el, base + i * es)
            return out
        return [(base, es * n, "f" if el.kind in FLOATS else "i", es)]
    return [(base, t.get_size(), "f" if t.kind in FLOATS else "i")]


def sysv_class(t):
    """'M' when SysV returns/passes it in memory, else one letter per eightbyte: I integer, S SSE."""
    if nontrivial_for_calls(t):
        return "M"
    size = canon(t).get_size()
    if size > 16:
        return "M"
    ls = leaves(t)
    for leaf in ls:
        align = leaf[3] if len(leaf) > 3 else leaf[1]
        if align and leaf[0] % min(align, 8):
            return "M"
    cls = ""
    for eb in range((size + 7) // 8):
        lo, hi = eb * 8, eb * 8 + 8
        kinds = [k for (o, s, k, *_) in ls if o < hi and o + s > lo]
        cls += "S" if kinds and all(k == "f" for k in kinds) else "I"
    return cls


def copy_ops(wt, ut):
    """None when the two layouts are the same, else [(woff, uoff, len)]."""
    wl, ul = leaves(wt), leaves(ut)
    wsize, usize = canon(wt).get_size(), canon(ut).get_size()
    if len(wl) != len(ul) or any(a[1] != b[1] for a, b in zip(wl, ul)):
        die(f"{canon(wt).spelling}: Windows and Linux layouts have different members")
    if wsize == usize and all(a[0] == b[0] for a, b in zip(wl, ul)):
        return None
    ops = []
    for (wo, s, *_), (uo, *_) in zip(wl, ul):
        if ops and ops[-1][0] + ops[-1][2] == wo and ops[-1][1] + ops[-1][2] == uo:
            ops[-1] = (ops[-1][0], ops[-1][1], ops[-1][2] + s)
        else:
            ops.append((wo, uo, s))
    return ops


def fn_pointer(t):
    t = canon(t)
    return t.kind == TypeKind.POINTER and canon(t.get_pointee()).kind in (
        TypeKind.FUNCTIONPROTO, TypeKind.FUNCTIONNOPROTO)


def pointee_class(t):
    t = canon(t)
    if t.kind not in (TypeKind.POINTER, TypeKind.LVALUEREFERENCE):
        return None
    p = canon(t.get_pointee())
    if p.kind != TypeKind.RECORD:
        return None
    return p


# ---------------------------------------------------------------- model

class Gen:
    def __init__(self):
        self.ifaces = {}        # version -> (sdk, class, [method entries]); the newest SDK wins
        self.callbacks = {}     # (id, wsize, usize, conv) -> struct name
        self.structs = []       # (wsize, usize, ops)
        self.struct_ids = {}
        self.strings = {}       # string -> offset in steam_strings
        self.pool = []
        self.consts = {}        # name -> value, from the newest SDK that has it
        self.unhandled = set()

    def struct_id(self, ops, wsize, usize):
        key = (wsize, usize, tuple(ops))
        if key not in self.struct_ids:
            self.struct_ids[key] = len(self.structs) + 1
            self.structs.append(key)
        return self.struct_ids[key]

    def conv_for(self, wtype, utype, force=False):
        """Index of the conversion between the Windows and Linux layouts, 0 when they agree."""
        ops = copy_ops(wtype, utype)
        if ops is None:
            if not force:
                return 0
            ops = [(0, 0, canon(utype).get_size())]
        return self.struct_id(ops, canon(wtype).get_size(), canon(utype).get_size())

    def string(self, s):
        if s not in self.strings:
            self.strings[s] = sum(len(x) + 1 for x in self.pool)
            self.pool.append(s)
        return self.strings[s]

    def const(self, name, value):
        self.consts.setdefault(name, value)

    def sdk(self, sdkdir, resource):
        name = os.path.basename(sdkdir)
        versions = {}
        for fn in os.listdir(sdkdir):
            with open(os.path.join(sdkdir, fn), errors="replace") as f:
                for line in f:
                    m = DEFINE_VERSION.match(line)
                    if m:
                        key = m.group(1).replace("_INTERFACE_VERSION", "").replace("_VERSION", "")
                        versions[key] = m.group(2)
        wtu, src = parse(sdkdir, "w", resource)
        utu, _ = parse(sdkdir, "u", resource)

        def records(tu):
            out = {}
            for c in tu.cursor.get_children():
                if c.kind in (CursorKind.STRUCT_DECL, CursorKind.CLASS_DECL) and c.is_definition():
                    out.setdefault(c.spelling, c)
            return out

        wrec, urec = records(wtu), records(utu)
        self.wrec, self.urec = wrec, urec

        for nm, uc in urec.items():
            cid = None
            for ch in uc.get_children():
                if ch.kind == CursorKind.ENUM_DECL:
                    for e in ch.get_children():
                        if e.spelling == "k_iCallback":
                            cid = e.enum_value
            if cid is None or nm not in wrec:
                continue
            conv = self.conv_for(wrec[nm].type, uc.type)
            self.callbacks[(cid, wrec[nm].type.get_size(), uc.type.get_size(), conv)] = nm

        # Structs the hand-written parts of the runtime convert, from the newest SDK.
        for nm, cname in (("gameserveritem_t", "GAMESERVERITEM"),
                          ("SteamInputActionEvent_t", "INPUT_ACTION_EVENT")):
            if nm in urec and nm in wrec:
                self.const(f"STEAM_CONV_{cname}", self.conv_for(wrec[nm].type, urec[nm].type))

        classes = [c for c in CLASSES if c in urec and c[1:].upper() in versions]
        wslots = msvc_vtables(src, classes)
        for cname in classes:
            version = versions[cname[1:].upper()]
            if version in self.ifaces:
                continue  # a newer SDK already defined it
            if cname not in wslots:
                die(f"{name}: no MSVC vtable dump for {cname}")
            self.ifaces[version] = (name, cname, self.klass(name, cname, urec[cname], wrec[cname],
                                                             wslots[cname], versions))

    def klass(self, sdk, cname, ucur, wcur, wslot, versions):
        umethods = [c for c in ucur.get_children()
                    if c.kind in (CursorKind.CXX_METHOD, CursorKind.DESTRUCTOR)
                    and c.is_virtual_method()]
        wmethods = {c.displayname: c for c in wcur.get_children()
                    if c.kind == CursorKind.CXX_METHOD and c.is_virtual_method()}
        if len(wslot) != len(umethods):
            die(f"{sdk} {cname}: {len(wslot)} MSVC slots for {len(umethods)} methods")
        table = [None] * len(umethods)
        native = 0
        for m in umethods:
            if m.displayname not in wslot:
                die(f"{sdk} {cname}: {m.displayname} missing from the MSVC dump")
            if m.kind == CursorKind.DESTRUCTOR:
                # One MSVC slot (deleting), two GCC ones (complete, deleting). The game does not
                # own the interface and never calls it; the slot is only skipped.
                table[wslot[m.displayname]] = dict(native=native, sig="", params=[], ret="INT",
                                                   retinfo=0, retsize=0, retconv=0, manual="DTOR")
                native += 2
                continue
            table[wslot[m.displayname]] = self.method(sdk, cname, m, wmethods[m.displayname],
                                                      native, versions)
            native += 1
        return table

    def netmsg_offsets(self, t, key):
        """Offsets of m_pfnFreeData and m_pfnRelease in SteamNetworkingMessage_t, which the runtime
        rewrites: the game calls Release() with the Windows convention, the client calls both
        with SysV."""
        rec = canon(t)
        name = rec.get_declaration().spelling
        wt = self.wrec[name].type
        if copy_ops(wt, rec) is not None:
            die(f"{key}: {name} has different Windows and Linux layouts")
        offs = {f.spelling: f.get_field_offsetof() // 8 for f in rec.get_fields()}
        return offs["m_pfnFreeData"], offs["m_pfnRelease"]

    def method(self, sdk, cname, m, wm, native, versions):
        key = f"{cname}_{m.spelling}"
        args = list(m.get_arguments())
        wargs = list(wm.get_arguments())
        names = [a.spelling for a in args]
        sig = ""
        params = []  # (index, kind, data, data2)
        manual = MANUAL.get(key)
        for i, (a, wa) in enumerate(zip(args, wargs)):
            t = canon(a.type)
            if t.kind in FLOATS:
                sig += "f"
            elif t.kind == TypeKind.RECORD:
                size = t.get_size()
                wsize = canon(wa.type).get_size()
                if wsize not in (1, 2, 4, 8):
                    # MSVC passes it by reference to a copy; GCC copies it into the stack arguments
                    # when it is in memory class (SteamPartyBeaconLocation_t: unaligned uint64).
                    if sysv_class(t) != "M":
                        die(f"{sdk} {key}: {size}-byte struct argument {a.spelling} in registers")
                    sig += "m"
                    params.append((i, "BYVAL_MEM", self.conv_for(wa.type, a.type, force=True), 0))
                elif nontrivial_for_calls(t):
                    sig += "g"  # CGameID: by value on Windows, by invisible reference with GCC
                elif sysv_class(t) == "I" * ((size + 7) // 8):
                    sig += "i"
                else:
                    die(f"{sdk} {key}: struct argument {a.spelling} in SSE registers")
            elif t.kind == TypeKind.LONGDOUBLE:
                die(f"{sdk} {key}: long double")
            else:
                sig += "i"
            if manual:
                continue
            if fn_pointer(a.type):
                spelled = a.type.spelling
                kind = FN_TYPES.get(spelled) or FN_TYPES.get(canon(a.type).spelling)
                if kind:
                    params.append((i, "FN", f"STEAM_FN_{kind}", 0))
                else:
                    self.unhandled.add(f"{key} ({a.spelling}: function pointer {spelled})")
                continue
            if t.kind == TypeKind.POINTER and canon(t.get_pointee()).kind == TypeKind.POINTER:
                inner = canon(canon(t.get_pointee()).get_pointee())
                if inner.kind == TypeKind.RECORD and \
                        inner.get_declaration().spelling == "SteamNetworkingMessage_t":
                    fd, rel = self.netmsg_offsets(inner, key)
                    outer_const = canon(t.get_pointee()).is_const_qualified()
                    if outer_const:  # SendMessages(n, SteamNetworkingMessage_t *const *, ...)
                        params.append((i, "NETMSG_IN", f"{names.index('nMessages')} | {fd} << 8", rel))
                    else:            # Receive*(..., SteamNetworkingMessage_t **, int max)
                        params.append((i, "NETMSG_OUT", fd, rel))
                    continue
            pc = pointee_class(a.type)
            if pc is not None:
                decl = pc.get_declaration()
                if decl.spelling in RESPONSE_CLASSES:
                    params.append((i, "RESPONSE", RESPONSE_CLASSES[decl.spelling], 0))
                    continue
                if decl.spelling in CLASSES or any(
                        c.kind == CursorKind.CXX_METHOD and c.is_virtual_method()
                        for c in decl.get_children()):
                    self.unhandled.add(f"{key} ({a.spelling}: object with a vtable)")
                    continue
                conv = self.conv_for(pointee_class(wa.type), pc)
                if conv:
                    const = canon(a.type).get_pointee().is_const_qualified()
                    count = 0  # 0: one element, else the element count parameter + 1
                    arr = ARRAY_COUNT.get(key)
                    if arr and arr[0] == a.spelling:
                        count = names.index(arr[1]) + 1
                    params.append((i, "SIN" if const else "SINOUT", conv, count))
        if not manual:
            for pname in PATH_IN.get(key, []):
                if pname in names:  # absent from older versions (ISteamController::Init())
                    params.append((names.index(pname), "PATH_IN", 0, 0))
            if key in PATH_OUT:
                bname, lname = PATH_OUT[key]
                if bname in names and lname in names:
                    # GetAppInstallDir returns the length it wrote: the converted path's length.
                    retlen = 1 if m.spelling == "GetAppInstallDir" else 0
                    params.append((names.index(bname), "PATH_OUT", names.index(lname), retlen))
                else:
                    self.unhandled.add(f"{key} (path buffer not found)")

        rt = canon(m.result_type)
        ret, retinfo, retsize, retconv = "INT", 0, 0, 0
        if rt.kind in FLOATS:
            ret = "FP"
        elif rt.kind == TypeKind.RECORD:
            cls = sysv_class(rt)
            retsize = canon(wm.result_type).get_size()
            retconv = self.conv_for(wm.result_type, m.result_type)
            if cls == "M":
                ret = "MEM"
            else:
                ret = "REG"
                # bit i: eightbyte i is SSE; bits 4-5: number of eightbytes
                retinfo = sum((1 << i) for i, c in enumerate(cls) if c == "S") | (len(cls) << 4)
        elif rt.kind == TypeKind.POINTER and canon(rt.get_pointee()).kind == TypeKind.RECORD:
            pdecl = canon(rt.get_pointee()).get_declaration()
            if pdecl.spelling in CLASSES:
                ret = "IFACE"
                vparam = next((i for i, n in enumerate(names) if n.lower().endswith("version")), None)
                if vparam is not None:
                    retinfo = vparam + 1
                else:
                    dv = versions.get(pdecl.spelling[1:].upper())
                    if dv is None:
                        die(f"{sdk} {key}: no version for returned {pdecl.spelling}")
                    retsize = self.string(dv)
            elif pdecl.spelling == "SteamNetworkingMessage_t":
                ret = "NETMSG"
                retsize, retconv = self.netmsg_offsets(rt.get_pointee(), key)
            else:
                conv = self.conv_for(canon(wm.result_type).get_pointee(), rt.get_pointee())
                if conv:
                    ret, retconv = "CONVPTR", conv  # GetServerDetails: gameserveritem_t *
        if key in PATH_RET:
            ret = "PATH"
        if m.spelling == "GetISteamGenericInterface":
            ret = "IFACE"
            retinfo = names.index("pchVersion") + 1
        return dict(native=native, sig=sig, params=params, ret=ret, retinfo=retinfo,
                    retsize=retsize, retconv=retconv, manual=manual)


def c_string(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def emit(g, sdks):
    out = []
    w = out.append
    w("/* Generated by tools/steam/gen_steam_abi.py from the Steamworks SDK headers "
      f"{sdks[-1]} to {sdks[0]}. Do not edit. */\n")
    w("/* clang-format off */\n")
    manual_names = sorted(set(MANUAL.values()) | {"DTOR"})
    w("enum {\n    STEAM_MANUAL_NONE,\n")
    for n in manual_names:
        w(f"    STEAM_MANUAL_{n},\n")
    w("};\n\n")
    for k, v in sorted(g.consts.items()):
        w(f"#define {k} {v}\n")
    w("\n")

    copies = []
    struct_rows = []
    for (wsize, usize, ops) in g.structs:
        struct_rows.append((wsize, usize, len(copies), len(ops)))
        copies += ops
    w("static const struct steam_copy steam_copies[] = {\n")
    for (wo, uo, n) in copies:
        w(f"    {{{wo}, {uo}, {n}}},\n")
    w("};\n\n")
    w("/* Windows size, Linux size, first copy, number of copies; 0 is \"same layout\" */\n")
    w("static const struct steam_struct steam_structs[] = {\n    {0, 0, 0, 0},\n")
    for r in struct_rows:
        w(f"    {{{r[0]}, {r[1]}, {r[2]}, {r[3]}}},\n")
    w("};\n\n")

    w("/* callback id, Windows size, Linux size, conversion; sorted */\n")
    w("static const struct steam_callback steam_callbacks[] = {\n")
    for (cid, wsize, usize, conv), nm in sorted(g.callbacks.items()):
        w(f"    {{{cid}, {wsize}, {usize}, {conv}}}, /* {nm} */\n")
    w("};\n\n")

    params = [(0, "END", 0, 0)]
    methods = []
    rows = []
    for version in sorted(g.ifaces):
        sdk, cname, table = g.ifaces[version]
        rows.append((version, len(methods), len(table), f"{cname}, {sdk}"))
        for m in table:
            first = 0
            if m["params"]:
                first = len(params)
                params += m["params"]
                params.append((0, "END", 0, 0))
            methods.append((m, first))
    for target, aliases in VERSION_ALIASES.items():
        for a in aliases:
            if a not in g.ifaces and target in g.ifaces:
                r = next(r for r in rows if r[0] == target)
                rows.append((a, r[1], r[2], f"alias of {target}"))
    rows.sort()

    w("/* argument index, kind, data, data2; a method's list ends with STEAM_PARAM_END */\n")
    w("static const struct steam_param steam_params[] = {\n")
    for (i, kind, data, data2) in params:
        w(f"    {{{i}, STEAM_PARAM_{kind}, {data}, {data2}}},\n")
    w("};\n\n")

    for m, _ in methods:
        g.string(m["sig"])
    w("/* argument classes (i integer, f float/double, g CGameID, m struct in memory), then the\n"
      " * default versions of returned interfaces */\n")
    w("static const char steam_strings[] =\n")
    for s in g.pool:
        w(f"    {c_string(s)} \"\\0\"\n")
    w("    ;\n\n")

    w("/* native slot, argument classes, parameters, return kind, return info, return size,\n"
      " * return conversion, manual handler; one row per Windows vtable slot */\n")
    w("static const struct steam_method steam_methods[] = {\n")
    for m, first in methods:
        w(f"    {{{m['native']}, {g.strings[m['sig']]}, {first}, STEAM_RET_{m['ret']}, {m['retinfo']}, "
          f"{m['retsize']}, {m['retconv']}, STEAM_MANUAL_{m['manual'] or 'NONE'}}},\n")
    w("};\n\n")

    w("/* sorted by version for bsearch */\n")
    w("static const struct steam_iface_abi steam_ifaces[] = {\n")
    for (version, first, n, note) in rows:
        w(f"    {{{c_string(version)}, {first}, {n}}}, /* {note} */\n")
    w("};\n")
    w(f"#define STEAM_MAX_SLOTS {max(r[2] for r in rows)}\n")
    return "".join(out)


def main():
    if len(sys.argv) != 2:
        die("usage: gen_steam_abi.py <directory holding steamworks_sdk_*>")
    root = os.path.abspath(sys.argv[1])
    resource = subprocess.run(["clang", "-print-resource-dir"], capture_output=True,
                              text=True).stdout.strip()
    sdks = sorted((d for d in os.listdir(root) if sdk_key(d)), key=sdk_key, reverse=True)
    if not sdks:
        die(f"no steamworks_sdk_* directories in {root}")
    g = Gen()
    for i, d in enumerate(sdks):
        sys.stderr.write(f"\r{d} ({i + 1}/{len(sdks)})   ")
        g.sdk(os.path.join(root, d), resource)
    sys.stderr.write("\n")
    for u in sorted(g.unhandled):
        sys.stderr.write(f"note: not forwarded faithfully: {u}\n")
    sys.stdout.write(emit(g, [s.replace("steamworks_sdk_", "") for s in sdks]))


if __name__ == "__main__":
    main()
