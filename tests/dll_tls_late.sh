#!/bin/bash
# Implicit TLS of a DLL loaded after other threads exist (runtime/modules.c, tls_attach_all): the
# DLL tlslate.dll (tests/dll_tls_late_mod.c) has an initialised __declspec(thread) variable (1234).
# The exe starts a worker that is alive when LoadLibrary runs; then every thread must read 1234:
# the worker, the main thread and a thread created after the load. Writes stay per thread, and
# each thread has its own block. Built for x86-64 and, when libanywin32.o and an i686 mingw exist,
# x86. Native TLS needs clang (-fms-extensions emits a .tls section; MinGW gcc's __thread is
# emulated), so the script skips (77) without clang or without a .tls section in its output.
# Usage: tests/dll_tls_late.sh [build-dir]     exit 0 PASS, 77 SKIP, else FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
status=0

if ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then echo "dll_tls_late: SKIP (no mingw)" >&2; exit 77; fi
if ! command -v clang >/dev/null 2>&1; then echo "dll_tls_late: SKIP (no clang: native .tls needs clang -fms-extensions)" >&2; exit 77; fi
if [ ! -x "$bin" ] || [ ! -f "$build/libanywin.o" ]; then echo "dll_tls_late: run make first" >&2; exit 2; fi

work=$build/dll_tls_late
rm -rf "$work"
mkdir -p "$work"
src=$root/tests

cat >"$work/want" <<'EOT'
main thread reads the initialised value after a late load: ok
main thread writes and reads back: ok
worker started before the load reads 1234: ok
worker started before the load: its own write reads back: ok
main thread unaffected by the worker's write: ok
worker and main have distinct TLS blocks: ok
thread created after the load reads 1234: ok
thread created after the load has its own block: ok
done fails=0
EOT

check() { # name, status (0 = pass)
    if [ "$2" = 0 ]; then echo "PASS $1"; else echo "FAIL $1"; status=1; fi
}

# one arch: ARCH (x86_64 | i686) RUNTIME CLANG_TARGET
run_arch() {
    local arch=$1 rt=$2 target=$3 d=$work/$1
    mkdir -p "$d"
    if ! clang --target="$target" -fms-extensions -O1 -c "$src/dll_tls_late_mod.c" -o "$d/tlslate.o" 2>"$d/clang.log"; then
        check "$arch: clang builds the DLL" 1
        return
    fi
    $arch-w64-mingw32-gcc -shared -o "$d/tlslate.dll" "$d/tlslate.o" 2>"$d/link.log" || { check "$arch: DLL links" 1; return; }
    if ! ${arch}-w64-mingw32-objdump -h "$d/tlslate.dll" 2>/dev/null | grep -q '\.tls'; then
        echo "dll_tls_late: SKIP (clang did not emit a native .tls section for $arch)" >&2
        exit 77
    fi
    $arch-w64-mingw32-gcc -O1 -o "$d/late.exe" "$src/dll_tls_late_exe.c" || { check "$arch: exe builds" 1; return; }
    "$bin" -r "$rt" "$d/late.exe" -o "$d/app" >"$d/relink.log" 2>&1
    local rc=$?
    check "$arch: relink (DLL beside the exe, not imported)" "$rc"
    [ $rc = 0 ] || { sed 's/^/  /' "$d/relink.log"; return; }
    (cd "$d" && timeout 60 ./app) >"$d/run.out" 2>"$d/run.err"
    rc=$?
    diff -u "$work/want" "$d/run.out" >"$d/run.diff" 2>&1
    check "$arch: every thread sees 1234 (late load), writes stay per thread" "$([ $rc = 0 ] && [ ! -s "$d/run.diff" ]; echo $?)"
    [ -s "$d/run.diff" ] && sed 's/^/  /' "$d/run.diff"
    [ -s "$d/run.err" ] && sed 's/^/  stderr: /' "$d/run.err"
    check "$arch: exit code 0" "$([ $rc = 0 ]; echo $?)"
}

run_arch x86_64 "$build/libanywin.o" x86_64-w64-mingw32
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    run_arch i686 "$build/libanywin32.o" i686-w64-mingw32
else
    echo "dll_tls_late: i686 SKIP (no libanywin32.o or no i686 mingw)"
fi

[ $status = 0 ] && echo "dll_tls_late: PASS"
exit $status
