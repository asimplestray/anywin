#!/bin/bash
# Concurrency Runtime entry points of msvcr110 (runtime/msvcrt_concrt.c): critical_section and its
# scoped_lock, the PPL locks, _SpinLock / _SpinWait, event, _Condition_variable, lightweight tasks,
# _TaskCollection / _AsyncTaskCollection with chores (inline and pooled execution, cancellation, chore
# lifetime, the collection references the PPL takes), cancellation token states and the exception
# classes. tests/msvcrt_concrt_probe.cpp declares the classes like <concrt.h>, so clang's MSVC mangling
# produces the imported names; it is built for x86-64 and x86 (when libanywin32.o exists), relinked
# and run under ANYWIN_STRICT=1.
# Needs clang, lld-link and llvm-dlltool: SKIP without them.
# Usage: tests/msvcrt_concrt.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/msvcrt_concrt

[ -x "$bin" ] && [ -f "$build/libanywin.o" ] || { echo "msvcrt_concrt: run make first" >&2; exit 2; }
for t in clang lld-link llvm-dlltool llvm-nm; do
    command -v $t >/dev/null 2>&1 || { echo "msvcrt_concrt: SKIP (no $t)"; exit 77; }
done
rm -rf "$work"
mkdir -p "$work"

cat >"$work/k32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
GetStdHandle@4
WriteFile@20
ExitProcess@4
CreateThread@24
WaitForSingleObject@8
CloseHandle@4
Sleep@4
GetTickCount@0
GetCurrentThreadId@0
DEF
cat >"$work/vcr.def" <<'DEF'
LIBRARY vcruntime140.dll
EXPORTS
_CxxThrowException@8
__CxxFrameHandler3
__std_terminate
DEF

fails=0
run_arch() { # arch: x86_64 | i686
    local a=$1 m rt d=$work/$1 dt
    if [ "$a" = i686 ]; then
        m=x86 rt=$build/libanywin32.o dt=i386
        [ -f "$rt" ] || { echo "msvcrt_concrt: $a SKIP (no libanywin32.o)"; return 0; }
        cp "$work/k32.def" "$work/k32_$a.def"
        cp "$work/vcr.def" "$work/vcr_$a.def"
    else
        m=x64 rt=$build/libanywin.o dt=i386:x86-64
        sed 's/@[0-9]*$//' "$work/k32.def" >"$work/k32_$a.def"
        sed 's/@[0-9]*$//' "$work/vcr.def" >"$work/vcr_$a.def"
    fi
    mkdir -p "$d"
    clang --target=$a-pc-windows-msvc -fexceptions -fcxx-exceptions -O1 -fno-builtin -fno-stack-protector \
        -Wno-dynamic-class-memaccess -c "$root/tests/msvcrt_concrt_probe.cpp" -o "$d/probe.obj" 2>"$d/cc.log" ||
        { cat "$d/cc.log"; echo "msvcrt_concrt: $a compile failed"; fails=$((fails + 1)); return; }
    # the msvcr110 import library: every decorated name the probe imports
    { echo "LIBRARY msvcr110.dll"; echo "EXPORTS"
      llvm-nm -u "$d/probe.obj" | sed -n 's/^ *U __imp_\(?.*\)$/\1/p' | sort -u; } >"$d/msvcr110.def"
    llvm-dlltool -m $dt -k -d "$work/k32_$a.def" -l "$d/kernel32.lib" &&
        llvm-dlltool -m $dt -k -d "$work/vcr_$a.def" -l "$d/vcruntime140.lib" &&
        llvm-dlltool -m $dt -d "$d/msvcr110.def" -l "$d/msvcr110.lib" ||
        { echo "msvcrt_concrt: $a dlltool failed"; fails=$((fails + 1)); return; }
    lld-link /nodefaultlib /entry:entry /subsystem:console /machine:$m /safeseh:no /out:"$d/probe.exe" \
        "$d/probe.obj" "$d/kernel32.lib" "$d/vcruntime140.lib" "$d/msvcr110.lib" >"$d/link.log" 2>&1 ||
        { cat "$d/link.log"; echo "msvcrt_concrt: $a link failed"; fails=$((fails + 1)); return; }
    "$bin" -r "$rt" "$d/probe.exe" -o "$d/probe" >"$d/relink.log" 2>&1 ||
        { cat "$d/relink.log"; echo "msvcrt_concrt: $a relink failed"; fails=$((fails + 1)); return; }
    if grep -q 'not implemented' "$d/relink.log"; then
        grep 'not implemented' "$d/relink.log"
        echo "msvcrt_concrt: $a unimplemented imports"
        fails=$((fails + 1))
        return
    fi
    ANYWIN_STRICT=1 timeout 60 "$d/probe" >"$d/run.log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q ' 0 failures$' "$d/run.log"; then
        grep -v '^ok ' "$d/run.log" | head -20
        echo "msvcrt_concrt: $a FAILED (exit $rc, log $d/run.log)"
        fails=$((fails + 1))
    else
        echo "msvcrt_concrt: $a $(tail -1 "$d/run.log")"
    fi
}
run_arch x86_64
run_arch i686
[ $fails -eq 0 ] || exit 1
