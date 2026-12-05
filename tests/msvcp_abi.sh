#!/bin/bash
# msvcp140 (MSVC C++ standard library) against the Microsoft C++ ABI of the target, x86 and x64:
# compiles tests/msvcp_abi_probe.cpp with clang for i686-pc-windows-msvc / x86_64-pc-windows-msvc, so the
# compiler decides the decorated names, the calling conventions (thiscall on x86, hidden return pointers,
# the hidden most-derived flag of constructors with virtual bases), the object layouts and the vftable
# order, relinks it with the runtime of that architecture and runs it under ANYWIN_STRICT=1. The import
# library is made from the probe's own undefined symbols, so a name the runtime does not export (or exports
# with another convention) fails at relink / run time. Covers the C threading layer, narrow iostreams driven
# by a program-side basic_streambuf subclass, formatting and extraction, seekg/tellg, the wide stream
# members, the codecvt facet, std::_Fiopen, and the library's C++ exceptions caught through SEH with their
# ThrowInfo / catchable types / copy constructor / destructor / what() / locator checked in the layout of
# the target, and that every call leaves the stack pointer where it found it.
# Needs clang, lld-link and MinGW-w64 (import libraries, dlltool): SKIP without them.
# Usage: tests/msvcp_abi.sh [build-dir] [x86|x64|both]     (default: both)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
which=${2:-both}
bin=$build/anywin
work=$build/msvcp_abi
rm -rf "$work"
mkdir -p "$work"
[ -x "$bin" ] || { echo "msvcp_abi: run make first" >&2; exit 2; }
for t in clang lld-link llvm-nm; do
    command -v $t >/dev/null 2>&1 || { echo "msvcp_abi: SKIP (no $t)" >&2; exit 77; }
done

rc=0
ran=0
run_arch() { # run_arch ARCH
    local arch=$1 triple prefix rt libdir
    if [ "$arch" = x86 ]; then
        triple=i686-pc-windows-msvc prefix=i686-w64-mingw32 rt=$build/libanywin32.o
        [ -f "$rt" ] || { echo "msvcp_abi[x86]: SKIP (no libanywin32.o)"; return 0; }
    else
        triple=x86_64-pc-windows-msvc prefix=x86_64-w64-mingw32 rt=$build/libanywin.o
    fi
    command -v $prefix-dlltool >/dev/null 2>&1 || { echo "msvcp_abi[$arch]: SKIP (no $prefix-dlltool)"; return 0; }
    libdir=/usr/$prefix/lib
    [ -f "$libdir/libkernel32.a" ] || { echo "msvcp_abi[$arch]: SKIP (no $libdir/libkernel32.a)"; return 0; }
    local w=$work/$arch
    mkdir -p "$w"
    # x64 SEH needs the unwind tables C++ exceptions imply (the probe never throws one); x86 SEH is the
    # fs:[0] chain, and -fno-exceptions keeps the object free of __CxxFrameHandler3
    local exc=""
    [ "$arch" = x86 ] && exc="-fno-exceptions"
    clang --target=$triple -x c++ -std=c++17 -fms-extensions -O0 -ffreestanding -fno-builtin $exc \
        -fno-rtti -fno-stack-protector -mno-stack-arg-probe -Wall -Wno-unused-function -Wno-unused-variable \
        -c "$root/tests/msvcp_abi_probe.cpp" -o "$w/probe.o" 2>"$w/cc.log" \
        || { cat "$w/cc.log"; echo "msvcp_abi[$arch]: clang compile failed"; rc=1; return 0; }

    # the import libraries: every symbol the probe leaves undefined that msvcp140.dll or vcruntime140.dll
    # exports (a decorated C++ name, or a cdecl C function: its DLL export is the symbol without the leading
    # underscore of x86)
    local u=""
    [ "$arch" = x86 ] && u=_
    {
        echo "LIBRARY msvcp140.dll"
        echo "EXPORTS"
        llvm-nm -u "$w/probe.o" | awk '{print $2}' | sed 's/^__imp_//' | sort -u | while read -r s; do
            case $s in
            \?\?[23]@* | \?\?_[UV]@* | \?terminate@@* | *exception@@* | *type_info@@*) ;; # vcruntime140.dll
            \?*) echo "$s" ;;
            ${u}_Cnd_*@*) ;; # a __stdcall function: its export is the decorated symbol, see below
            ${u}_Mtx_* | ${u}_Cnd_* | ${u}_Thrd_* | ${u}_Xtime_* | ${u}_Query_perf_*) echo "${s#$u}" ;;
            esac
        done
    } >"$w/msvcp140.def"
    {
        echo "LIBRARY vcruntime140.dll"
        echo "EXPORTS"
        llvm-nm -u "$w/probe.o" | awk '{print $2}' | sed 's/^__imp_//' | sort -u | while read -r s; do
            case $s in
            \?\?[23]@* | \?\?_[UV]@* | \?terminate@@* | *exception@@* | *type_info@@*) echo "$s" ;;
            ${u}__std_type_info_*) echo "${s#$u}" ;;
            esac
        done
    } >"$w/vcruntime140.def"
    $prefix-dlltool -d "$w/msvcp140.def" -l "$w/libmsvcp140.a" -D msvcp140.dll \
        || { echo "msvcp_abi[$arch]: dlltool failed"; rc=1; return 0; }
    $prefix-dlltool -d "$w/vcruntime140.def" -l "$w/libvcruntime140.a" -D vcruntime140.dll \
        || { echo "msvcp_abi[$arch]: dlltool failed"; rc=1; return 0; }
    # __stdcall exports (x86 only): the DLL exports and the import library names the decorated symbol as is
    local std
    std=$(llvm-nm -u "$w/probe.o" | awk '{print $2}' | sed -n 's/^__imp_//p' | grep -E '^__(Cnd|Mtx|Thrd)_.*@[0-9]+$' | sort -u)
    local extra=""
    if [ -n "$std" ]; then
        { echo "LIBRARY msvcp140.dll"; echo "EXPORTS"; echo "$std"; } >"$w/msvcp140_std.def"
        $prefix-dlltool --no-leading-underscore -d "$w/msvcp140_std.def" -l "$w/libmsvcp140_std.a" -D msvcp140.dll \
            || { echo "msvcp_abi[$arch]: dlltool (stdcall) failed"; rc=1; return 0; }
        extra=$w/libmsvcp140_std.a
    fi
    local safeseh=""
    [ "$arch" = x86 ] && safeseh="-safeseh:no"
    lld-link $safeseh -entry:entry -subsystem:console -nodefaultlib -out:"$w/probe.exe" "$w/probe.o" \
        "$w/libmsvcp140.a" "$w/libvcruntime140.a" $extra "$libdir/libkernel32.a" "$libdir/libmsvcrt-os.a" >"$w/link.log" 2>&1 \
        || { cat "$w/link.log"; echo "msvcp_abi[$arch]: link failed"; rc=1; return 0; }
    "$bin" -r "$rt" "$w/probe.exe" -o "$w/probe" >"$w/relink.log" 2>&1 \
        || { cat "$w/relink.log"; echo "msvcp_abi[$arch]: relink failed"; rc=1; return 0; }
    if grep -q 'not implemented' "$w/relink.log"; then
        grep 'not implemented' "$w/relink.log"
        echo "msvcp_abi[$arch]: unimplemented imports"
        rc=1
        return 0
    fi
    ANYWIN_STRICT=1 timeout 120 "$w/probe" >"$w/run.log" 2>&1
    local r=$?
    grep -v '=ok$' "$w/run.log"
    if [ $r -ne 0 ] || ! grep -q '^failures=0$' "$w/run.log"; then
        echo "msvcp_abi[$arch]: FAILED (exit $r, log $w/run.log)" >&2
        rc=1
        return 0
    fi
    echo "msvcp_abi[$arch]: ok ($(grep -c '=ok$' "$w/run.log") checks)"
    ran=$((ran + 1))
    # the dynamic -no-pie link (OpenGL / Vulkan programs): the throwing stubs reach their TLS flag by initial-exec
    if [ "$arch" = x86 ] && "$bin" --dynamic -r "$rt" "$w/probe.exe" -o "$w/probe_dyn" >"$w/relink_dyn.log" 2>&1; then
        ANYWIN_STRICT=1 timeout 120 "$w/probe_dyn" >"$w/run_dyn.log" 2>&1
        if [ $? -ne 0 ] || ! grep -q '^failures=0$' "$w/run_dyn.log"; then
            grep -v '=ok$' "$w/run_dyn.log"
            echo "msvcp_abi[$arch]: FAILED in the dynamic link (log $w/run_dyn.log)" >&2
            rc=1
            return 0
        fi
        echo "msvcp_abi[$arch]: ok, dynamic -no-pie link too"
    fi
}

case $which in
x86) run_arch x86 ;;
x64) run_arch x64 ;;
*) run_arch x86; run_arch x64 ;;
esac
[ $rc -ne 0 ] && exit 1
[ $ran -eq 0 ] && exit 77
exit 0
