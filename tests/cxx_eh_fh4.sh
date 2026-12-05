#!/bin/bash
# __CxxFrameHandler4 (Visual C++ 2019+ compressed EH tables) against code built by Visual C++:
# tests/cxx_eh_fh4_probe.cpp drives Microsoft's x64 msvcp140.dll (loaded as an ordinary DLL under a
# private name), whose basic_ostream::flush catches an exception thrown by the stream buffer's sync()
# in an FH4 catch funclet, and rethrows it when badbit is in the exception mask.
# clang cannot emit FH4 tables, and Microsoft's DLL is not redistributed here, so the DLL is given:
#   ANYWIN_MSVCP140_DLL=/path/to/msvcp140.dll tests/cxx_eh_fh4.sh [build-dir]
# (any x64 msvcp140.dll from the Visual C++ 2019+ redistributable; it may have another file name).
# exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/cxx_eh_fh4

[ -x "$bin" ] && [ -f "$rt" ] || { echo "cxx_eh_fh4: run make first" >&2; exit 2; }
for t in clang lld-link llvm-dlltool llvm-nm; do
    command -v $t >/dev/null 2>&1 || { echo "cxx_eh_fh4: SKIP (no $t)"; exit 77; }
done
src=${ANYWIN_MSVCP140_DLL:-}
[ -n "$src" ] && [ -f "$src" ] || { echo "cxx_eh_fh4: SKIP (set ANYWIN_MSVCP140_DLL to an x64 msvcp140.dll of Visual C++ 2019+)"; exit 77; }
grep -qa '__CxxFrameHandler4' "$src" || { echo "cxx_eh_fh4: SKIP ($src does not use __CxxFrameHandler4)"; exit 77; }
rm -rf "$work"
mkdir -p "$work"
dll=msvcp140_fh4.dll
cp "$src" "$work/$dll"

clang --target=x86_64-pc-windows-msvc -fexceptions -fcxx-exceptions -O1 -fno-builtin -c \
    "$root/tests/cxx_eh_fh4_probe.cpp" -o "$work/probe.obj" 2>"$work/cc.log" ||
    { cat "$work/cc.log"; echo "cxx_eh_fh4: compile failed"; exit 1; }
{
    echo "LIBRARY $dll"
    echo "EXPORTS"
    llvm-nm "$work/probe.obj" | sed -n 's/^ *U __imp_\(?.*\)$/\1/p'
} >"$work/msvcp.def"
printf 'LIBRARY kernel32.dll\nEXPORTS\nGetStdHandle\nWriteFile\nExitProcess\n' >"$work/k32.def"
printf 'LIBRARY vcruntime140.dll\nEXPORTS\n_CxxThrowException\n__CxxFrameHandler3\n' >"$work/vcr.def"
for l in msvcp k32 vcr; do
    llvm-dlltool -m i386:x86-64 -d "$work/$l.def" -l "$work/$l.lib" || { echo "cxx_eh_fh4: dlltool failed"; exit 1; }
done
lld-link /nodefaultlib /entry:entry /subsystem:console /machine:x64 /out:"$work/probe.exe" "$work/probe.obj" \
    "$work/msvcp.lib" "$work/k32.lib" "$work/vcr.lib" >"$work/link.log" 2>&1 ||
    { cat "$work/link.log"; echo "cxx_eh_fh4: link failed"; exit 1; }
"$bin" -r "$rt" "$work/probe.exe" -o "$work/probe" >"$work/relink.log" 2>&1 ||
    { cat "$work/relink.log"; echo "cxx_eh_fh4: relink failed"; exit 1; }
grep -q '1 dlls' "$work/relink.log" || { cat "$work/relink.log"; echo "cxx_eh_fh4: FAIL (the DLL is not bundled)"; exit 1; }
ANYWIN_STRICT=1 timeout 60 "$work/probe" >"$work/run.log" 2>&1
rc=$?
if [ $rc -ne 0 ] || ! grep -q ' 0 failures$' "$work/run.log"; then
    grep -v '^ok ' "$work/run.log" | head -20
    echo "cxx_eh_fh4: FAIL (exit $rc)"
    exit 1
fi
echo "cxx_eh_fh4: PASS ($(tail -1 "$work/run.log"))"
