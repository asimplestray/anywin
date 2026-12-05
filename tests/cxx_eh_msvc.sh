#!/bin/bash
# MSVC C++ exception handling (catch blocks, destructors, rethrow, nested catches, translators,
# std::terminate, std::exception_ptr, /EHa, bad_cast / bad_typeid from the RTTI functions) on x86-64 and x86: tests/cxx_eh_msvc_probe.cpp is compiled by clang for the MSVC
# targets (x86_64-pc-windows-msvc: __CxxFrameHandler3 tables and catch funclets; i686-pc-windows-msvc:
# fs:[0] registrations, __CxxFrameHandler3 thunks, catch blocks on the function's ebp), linked with
# lld-link without a CRT, relinked and run. Also: an exception leaving a noexcept function calls the
# terminate handler, and an uncaught exception ends the process with the exception reported.
# Needs clang, lld-link and llvm-dlltool: SKIP without them. x86 is SKIPped without libanywin32.o.
# Usage: tests/cxx_eh_msvc.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/cxx_eh_msvc

[ -x "$bin" ] && [ -f "$build/libanywin.o" ] || { echo "cxx_eh_msvc: run make first" >&2; exit 2; }
for t in clang lld-link llvm-dlltool; do
    command -v $t >/dev/null 2>&1 || { echo "cxx_eh_msvc: SKIP (no $t)"; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"

cat >"$work/k32.def" <<'EOF'
LIBRARY kernel32.dll
EXPORTS
GetStdHandle@4
WriteFile@20
ExitProcess@4
RaiseException@16
GetCommandLineA@0
CreateThread@24
WaitForSingleObject@8
EOF
cat >"$work/vcr.def" <<'EOF'
LIBRARY vcruntime140.dll
EXPORTS
_CxxThrowException@8
__CxxFrameHandler3
__std_terminate
__uncaught_exceptions
_set_se_translator
set_terminate
__RTDynamicCast
__RTtypeid
EOF

# exception_ptr: x64 and x86 decorated names
cat >"$work/msvcp_x86_64.def" <<'EOF'
LIBRARY msvcp140.dll
EXPORTS
?__ExceptionPtrCreate@@YAXPEAX@Z
?__ExceptionPtrDestroy@@YAXPEAX@Z
?__ExceptionPtrCopy@@YAXPEAXPEBX@Z
?__ExceptionPtrCurrentException@@YAXPEAX@Z
?__ExceptionPtrRethrow@@YAXPEBX@Z
?__ExceptionPtrToBool@@YA_NPEBX@Z
EOF
cat >"$work/msvcp_i686.def" <<'EOF'
LIBRARY msvcp140.dll
EXPORTS
?__ExceptionPtrCreate@@YAXPAX@Z
?__ExceptionPtrDestroy@@YAXPAX@Z
?__ExceptionPtrCopy@@YAXPAXPBX@Z
?__ExceptionPtrCurrentException@@YAXPAX@Z
?__ExceptionPtrRethrow@@YAXPBX@Z
?__ExceptionPtrToBool@@YA_NPBX@Z
EOF

fails=0
run_arch() { # arch: x86_64 | i686
    local a=$1 m rt d=$work/$1 dt
    if [ "$a" = i686 ]; then
        m=x86 rt=$build/libanywin32.o dt=i386
        [ -f "$rt" ] || { echo "cxx_eh_msvc: $a SKIP (no libanywin32.o)"; return 0; }
        cp "$work/k32.def" "$work/k32_$a.def"
        cp "$work/vcr.def" "$work/vcr_$a.def"
    else
        m=x64 rt=$build/libanywin.o dt=i386:x86-64
        sed 's/@[0-9]*$//' "$work/k32.def" >"$work/k32_$a.def"
        sed 's/@[0-9]*$//' "$work/vcr.def" >"$work/vcr_$a.def"
    fi
    mkdir -p "$d"
    llvm-dlltool -m $dt -k -d "$work/k32_$a.def" -l "$d/kernel32.lib" &&
        llvm-dlltool -m $dt -k -d "$work/vcr_$a.def" -l "$d/vcruntime140.lib" &&
        llvm-dlltool -m $dt -d "$work/msvcp_$a.def" -l "$d/msvcp140.lib" ||
        { echo "cxx_eh_msvc: $a dlltool failed"; fails=$((fails + 1)); return; }
    clang --target=$a-pc-windows-msvc -fexceptions -fcxx-exceptions -O1 -fno-builtin -fno-stack-protector \
        -c "$root/tests/cxx_eh_msvc_probe.cpp" -o "$d/probe.obj" 2>"$d/cc.log" ||
        { cat "$d/cc.log"; echo "cxx_eh_msvc: $a compile failed"; fails=$((fails + 1)); return; }
    lld-link /nodefaultlib /entry:entry /subsystem:console /machine:$m /safeseh:no /out:"$d/probe.exe" \
        "$d/probe.obj" "$d/kernel32.lib" "$d/vcruntime140.lib" "$d/msvcp140.lib" >"$d/link.log" 2>&1 ||
        { cat "$d/link.log"; echo "cxx_eh_msvc: $a link failed"; fails=$((fails + 1)); return; }
    "$bin" -r "$rt" "$d/probe.exe" -o "$d/probe" >"$d/relink.log" 2>&1 ||
        { cat "$d/relink.log"; echo "cxx_eh_msvc: $a relink failed"; fails=$((fails + 1)); return; }
    if grep -q 'not implemented' "$d/relink.log"; then
        grep 'not implemented' "$d/relink.log"
        echo "cxx_eh_msvc: $a unimplemented imports"
        fails=$((fails + 1))
        return
    fi
    ANYWIN_STRICT=1 timeout 60 "$d/probe" >"$d/run.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q ' 0 failures$' "$d/run.log"; then
        grep -v '^ok ' "$d/run.log" | head -20
        echo "cxx_eh_msvc: $a FAILED (exit $rc)"
        fails=$((fails + 1))
    else
        echo "cxx_eh_msvc: $a $(tail -1 "$d/run.log")"
    fi
    # /EHa: catch (...) takes hardware faults (x64: the catch leaves the signal stack)
    if clang --target=$a-pc-windows-msvc -fexceptions -fcxx-exceptions -fasync-exceptions -O1 -fno-builtin \
        -c "$root/tests/cxx_eh_eha_probe.cpp" -o "$d/eha.obj" 2>"$d/cc_eha.log"; then
        lld-link /nodefaultlib /entry:entry /subsystem:console /machine:$m /safeseh:no /out:"$d/eha.exe" \
            "$d/eha.obj" "$d/kernel32.lib" "$d/vcruntime140.lib" >"$d/link_eha.log" 2>&1 &&
            "$bin" -r "$rt" "$d/eha.exe" -o "$d/eha" >"$d/relink_eha.log" 2>&1
        timeout 30 "$d/eha" >"$d/eha.log" 2>&1
        rc=$?
        if [ $rc -ne 0 ] || ! grep -q 'eha: ok' "$d/eha.log"; then
            head -5 "$d/eha.log"
            echo "cxx_eh_msvc: $a /EHa FAILED (exit $rc)"
            fails=$((fails + 1))
        fi
    else
        echo "cxx_eh_msvc: $a /EHa SKIP (clang has no -fasync-exceptions)"
    fi
    # an exception leaving a noexcept function: the terminate handler (it exits 42)
    timeout 30 "$d/probe" noexcept >"$d/noexcept.log" 2>&1
    rc=$?
    if [ $rc -ne 42 ] || ! grep -q 'terminate handler' "$d/noexcept.log"; then
        head -5 "$d/noexcept.log"
        echo "cxx_eh_msvc: $a noexcept FAILED (exit $rc)"
        fails=$((fails + 1))
    fi
    # nothing catches: a reported unhandled exception, not a crash or a hang
    timeout 30 "$d/probe" uncaught >"$d/uncaught.log" 2>&1
    rc=$?
    if [ $rc -eq 0 ] || [ $rc -eq 124 ] || [ $rc -eq 139 ] || ! grep -qi 'e06d7363' "$d/uncaught.log"; then
        head -5 "$d/uncaught.log"
        echo "cxx_eh_msvc: $a uncaught FAILED (exit $rc)"
        fails=$((fails + 1))
    fi
}

run_arch x86_64
run_arch i686
[ $fails -eq 0 ] && { echo "cxx_eh_msvc: PASS"; exit 0; }
echo "cxx_eh_msvc: FAIL"
exit 1
