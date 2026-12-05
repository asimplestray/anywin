#!/bin/bash
# __RTDynamicCast / __RTCastToVoid / __RTtypeid against real MSVC RTTI, x64 and x86: tests/msvcp_rtti_probe.cpp
# is compiled by clang for the x86_64-pc-windows-msvc and i686-pc-windows-msvc targets (MSVC C++ ABI: complete object locators,
# class hierarchy / base class arrays, PMD entries, virtual bases) and linked with lld-link without a
# CRT; the runtime then supplies the three vcruntime functions. The probe returns the number of the
# first failing check, 0 when every cast is right.
# Needs clang (MSVC target), lld-link and llvm-dlltool: SKIP without them.
# Usage: tests/msvcp_rtti.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/msvcp_rtti

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "msvcp_rtti: run make first" >&2; exit 2; fi
for t in clang lld-link llvm-dlltool; do
    command -v $t >/dev/null 2>&1 || { echo "msvcp_rtti: SKIP (no $t)" >&2; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"

# run_arch <clang target> <lld machine> <dlltool machine> <runtime> <operator delete names...>
run_arch() {
    local tgt=$1 mach=$2 dt=$3 rtobj=$4 d=$work/$1
    shift 4
    mkdir -p "$d"
    clang --target=$tgt -fno-exceptions -O1 -c "$root/tests/msvcp_rtti_probe.cpp" -o "$d/probe.obj" \
        2>"$d/cc.log" || { cat "$d/cc.log"; echo "msvcp_rtti: $tgt compile failed"; return 1; }
    clang --target=$tgt -fno-exceptions -O1 -c "$root/tests/msvcp_rtti_support.cpp" -o "$d/support.obj" \
        2>>"$d/cc.log" || { cat "$d/cc.log"; echo "msvcp_rtti: $tgt compile failed"; return 1; }
    { printf 'LIBRARY vcruntime140.dll\nEXPORTS\n__RTDynamicCast\n__RTCastToVoid\n__RTtypeid\n'
      for n in "$@"; do echo "$n"; done; } >"$d/vcruntime140.def"
    llvm-dlltool -m $dt -d "$d/vcruntime140.def" -l "$d/vcruntime140.lib" \
        || { echo "msvcp_rtti: $tgt dlltool failed"; return 1; }
    lld-link /nodefaultlib /entry:entry /subsystem:console /machine:$mach /safeseh:no /out:"$d/probe.exe" \
        "$d/probe.obj" "$d/support.obj" "$d/vcruntime140.lib" >"$d/link.log" 2>&1 \
        || { cat "$d/link.log"; echo "msvcp_rtti: $tgt lld-link failed"; return 1; }
    "$bin" -r "$rtobj" "$d/probe.exe" -o "$d/probe" >"$d/relink.log" 2>&1 \
        || { cat "$d/relink.log"; echo "msvcp_rtti: $tgt relink failed"; return 1; }
    if grep -q 'not implemented' "$d/relink.log"; then
        grep 'not implemented' "$d/relink.log"
        echo "msvcp_rtti: $tgt unimplemented imports"
        return 1
    fi
    ANYWIN_STRICT=1 timeout 60 "$d/probe"
    local rc=$?
    if [ $rc -ne 0 ]; then
        echo "msvcp_rtti: $tgt FAILED (first failing check $rc)" >&2
        return 1
    fi
    echo "msvcp_rtti: $tgt ok"
}

st=0
run_arch x86_64-pc-windows-msvc x64 i386:x86-64 "$rt" '??3@YAXPEAX_K@Z' '??_V@YAXPEAX_K@Z' || st=1
if [ -f "$build/libanywin32.o" ]; then
    run_arch i686-pc-windows-msvc x86 i386 "$build/libanywin32.o" '??3@YAXPAXI@Z' '??_V@YAXPAXI@Z' || st=1
else
    echo "msvcp_rtti: x86 SKIP (no libanywin32.o)"
fi
[ $st -eq 0 ] || exit 1
echo "msvcp_rtti: ok (all casts)"
