#!/bin/bash
# Image bases of DLLs without relocations, and .NET assemblies in the exe's folder.
#  (a) a DLL with no .reloc directory whose preferred base is taken (here: the exe's own base, as
#      resource-only DLLs such as a runtime's message tables have) and whose COFF header does not
#      say IMAGE_FILE_RELOCS_STRIPPED is rebased without fixups, as the Windows loader does, and
#      the relinked program calls into it;
#  (b) the same DLL with IMAGE_FILE_RELOCS_STRIPPED set cannot be moved: the relink stops with a
#      message naming it;
#  (c) .NET assemblies (a CLR header with COMIMAGE_FLAGS_ILONLY, or the IL_LIBRARY flag that
#      ReadyToRun images carry) named by the exe are left on disk for the CLR, never embedded,
#      even when their base is the exe's and they have no .reloc; --bundle-all skips them and
#      --bundle refuses them. The DLLs a managed assembly names (P/Invoke targets: ASCII names in
#      its metadata, UTF-16 ones in its user strings) are embedded without --bundle.
# Usage: tests/dll_rebase_noreloc.sh [build-dir]     exit 0 PASS, 77 SKIP (no mingw), else FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
status=0

if ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
    echo "dll_rebase_noreloc: SKIP (no mingw)" >&2
    exit 77
fi
if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "dll_rebase_noreloc: run make first" >&2; exit 2; fi

work=$build/dll_rebase_noreloc
rm -rf "$work"
mkdir -p "$work/ok" "$work/stripped" "$work/clr"

check() { # name, status (0 = pass)
    if [ "$2" = 0 ]; then echo "PASS $1"; else echo "FAIL $1"; status=1; fi
}

# A DLL without CRT and without absolute addresses: moving it needs no fixups. cor20 is a CLR
# header (cb = 72, runtime 2.5, a marker where the metadata directory goes, Flags) that the
# patcher below can point data directory 14 at.
cat >"$work/nr.c" <<'EOF'
int __stdcall DllMainCRTStartup(void *h, unsigned r, void *p) { (void)h; (void)r; (void)p; return 1; }
__declspec(dllexport) int nr_value(void) { return 7; }
__declspec(dllexport) const unsigned cor20[18] = {72, 0x00050002u, 0xC0FFEE01u, 0xC0FFEE02u, 0};
__declspec(dllexport) const char pinv_ref[] = "[pinv]";            /* a DllImport name in #Strings */
__declspec(dllexport) const unsigned short pinvw_ref[] = u"[pinvw.dll]"; /* a name in #US */
EOF
x86_64-w64-mingw32-gcc -O1 -shared -nostdlib -Wl,--image-base=0x140000000 -o "$work/nr.dll" "$work/nr.c" || exit 2
cat >"$work/app.c" <<'EOF'
#include <windows.h>
int nr_value(void);
int main(int argc, char **argv)
{
    if (argc > 5) /* never: the names are only for the relinker to find */
        LoadLibraryA("ilonly.dll"), LoadLibraryA("r2r.dll");
    return nr_value() == 7 ? 0 : 1;
}
EOF
x86_64-w64-mingw32-gcc -O1 -o "$work/app.exe" "$work/app.c" "$work/nr.dll" || exit 2

# patch.py IN OUT [stripped|ilonly|r2r]: drop the .reloc directory and IMAGE_FILE_RELOCS_STRIPPED;
# then set that flag again, or make the image a .NET assembly with the given CLR flags
cat >"$work/patch.py" <<'EOF'
import struct, sys
src, dst, mode = sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else ""
d = bytearray(open(src, "rb").read())
pe = struct.unpack_from("<I", d, 0x3c)[0]
coff, opt = pe + 4, pe + 24
nsects, optsize = struct.unpack_from("<H", d, coff + 2)[0], struct.unpack_from("<H", d, coff + 16)[0]
dirs = opt + 112
struct.pack_into("<II", d, dirs + 5 * 8, 0, 0)
chars = struct.unpack_from("<H", d, coff + 18)[0] & ~1
if mode == "stripped":
    chars |= 1
struct.pack_into("<H", d, coff + 18, chars)
if mode in ("ilonly", "r2r"):
    off = d.find(struct.pack("<IIII", 72, 0x00050002, 0xC0FFEE01, 0xC0FFEE02))
    assert off > 0, "no cor20 marker"
    rva = None
    for i in range(nsects):
        sh = opt + optsize + 40 * i
        vs, va, rs, ro = struct.unpack_from("<IIII", d, sh + 8)
        if ro <= off < ro + rs:
            rva = va + off - ro
    assert rva is not None
    struct.pack_into("<I", d, off + 16, 1 if mode == "ilonly" else 4)
    struct.pack_into("<II", d, dirs + 14 * 8, rva, 72)
open(dst, "wb").write(d)
EOF
py() { python3 -I "$@"; }
cp "$work/app.exe" "$work/ok/app.exe"
cp "$work/app.exe" "$work/stripped/app.exe"
cp "$work/app.exe" "$work/clr/app.exe"
py "$work/patch.py" "$work/nr.dll" "$work/ok/nr.dll" || exit 2
py "$work/patch.py" "$work/nr.dll" "$work/stripped/nr.dll" stripped || exit 2
py "$work/patch.py" "$work/nr.dll" "$work/clr/nr.dll" || exit 2
py "$work/patch.py" "$work/nr.dll" "$work/clr/ilonly.dll" ilonly || exit 2
py "$work/patch.py" "$work/nr.dll" "$work/clr/r2r.dll" r2r || exit 2
py "$work/patch.py" "$work/nr.dll" "$work/clr/pinv.dll" || exit 2
py "$work/patch.py" "$work/nr.dll" "$work/clr/pinvw.dll" || exit 2

# (a) rebased without fixups, and it runs
"$bin" -v -r "$rt" "$work/ok/app.exe" -o "$work/app_ok" >"$work/a.log" 2>&1
rc=$?
check "a: relink succeeds with a DLL at the exe's base and no .reloc" $([ $rc = 0 ]; echo $?)
check "a: the DLL is rebased" $(grep -q "nr.dll rebased 0x140000000 -> " "$work/a.log"; echo $?)
if [ $rc = 0 ]; then
    "$work/app_ok" >/dev/null 2>&1
    check "a: the relinked program calls into the rebased DLL" $([ $? = 0 ]; echo $?)
fi

# (b) stripped relocations: refused
"$bin" -r "$rt" "$work/stripped/app.exe" -o "$work/app_stripped" >"$work/b.log" 2>&1
rc=$?
check "b: relink stops for a DLL whose relocations were stripped" $([ $rc != 0 ]; echo $?)
check "b: the message names the DLL" $(grep -q "nr.dll: preferred image base 0x140000000 is taken and the module's relocations were stripped" "$work/b.log"; echo $?)

# (c) .NET assemblies stay on disk
"$bin" -v -r "$rt" "$work/clr/app.exe" -o "$work/app_clr" >"$work/c.log" 2>&1
rc=$?
check "c: relink succeeds with .NET assemblies named by the exe" $([ $rc = 0 ]; echo $?)
check "c: the IL-only assembly is not embedded" $(grep -q "^anywin: module ilonly.dll" "$work/c.log"; [ $? != 0 ]; echo $?)
check "c: the ReadyToRun assembly is not embedded" $(grep -q "^anywin: module r2r.dll" "$work/c.log"; [ $? != 0 ]; echo $?)
check "c: a DLL named in an assembly's metadata is embedded" \
    $(grep -q "^anywin: module pinv.dll" "$work/c.log"; echo $?)
check "c: a DLL named in an assembly's user strings is embedded" \
    $(grep -q "^anywin: module pinvw.dll" "$work/c.log"; echo $?)
check "c: both are noted as left for the CLR" \
    $([ "$(grep -c "a .NET assembly, left on disk for the CLR" "$work/c.log")" = 2 ]; echo $?)
if [ $rc = 0 ]; then
    "$work/app_clr" >/dev/null 2>&1
    check "c: the relinked program runs" $([ $? = 0 ]; echo $?)
fi
"$bin" --list --bundle-all -r "$rt" "$work/clr/app.exe" >"$work/c2.out" 2>"$work/c2.err"
rc=$?
check "c: --bundle-all succeeds and skips the assemblies" \
    $([ $rc = 0 ] && ! grep -qE "ilonly.dll|r2r.dll" "$work/c2.out"; echo $?)
"$bin" --list --bundle ilonly.dll -r "$rt" "$work/clr/app.exe" >/dev/null 2>"$work/c3.err"
rc=$?
check "c: --bundle refuses a .NET assembly" \
    $([ $rc != 0 ] && grep -q "a .NET assembly, which the program's CLR loads from disk" "$work/c3.err"; echo $?)

[ $status = 0 ] && echo "dll_rebase_noreloc: PASS"
exit $status
