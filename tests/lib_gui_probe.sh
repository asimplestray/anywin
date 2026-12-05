#!/bin/bash
# Shared driver for probe tests built as 64-bit and 32-bit programs. Sourced by a test script:
#   . "$root/tests/lib_gui_probe.sh"; gui_probe NAME BUILD_DIR [extra mingw arguments...]
# For each architecture (x86_64 always; i686 when i686-w64-mingw32-gcc and BUILD_DIR/libanywin32.o
# exist) it compiles tests/NAME_probe.c (with tests/NAME.rc when present) in BUILD_DIR/NAME.ARCH/,
# relinks it with the matching runtime (no import may be left unimplemented), runs it under
# xvfb-run from that directory and checks its output: no "FAIL" line and a last summary line
# "NAME: 0 failures". A test may define gui_probe_prebuild ARCH WORKDIR GCC WINDRES, called before
# the probe is compiled (to build DLLs it links with: arguments written to WORKDIR/link.args are
# added to the probe's compile command), and gui_probe_prepare ARCH WORKDIR GCC, called before the
# probe runs (to build files the probe expects next to it).
# Exit status of gui_probe: 0 PASS, 77 SKIP, 1 FAIL, 2 setup error.

gui_probe() {
    local name=$1 build=$2
    shift 2
    case $build in /*) ;; *) build=$PWD/$build ;; esac
    local root
    root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
    local bin=$build/anywin src=$root/tests/${name}_probe.c rc=$root/tests/$name.rc
    if [ ! -x "$bin" ] || [ ! -f "$build/libanywin.o" ]; then
        echo "$name: run make BUILD=$(basename "$build") first" >&2
        return 2
    fi
    command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "$name: SKIP (no mingw)"; return 77; }
    command -v xvfb-run >/dev/null 2>&1 || { echo "$name: SKIP (no xvfb-run)"; return 77; }
    local fails=0 ran=0 arch
    for arch in x86_64 i686; do
        local gcc=$arch-w64-mingw32-gcc windres=$arch-w64-mingw32-windres rt=$build/libanywin.o
        if [ $arch = i686 ]; then
            rt=$build/libanywin32.o
            if ! command -v $gcc >/dev/null 2>&1 || [ ! -f "$rt" ]; then
                echo "$name: i686 skipped (no i686-w64-mingw32-gcc or no libanywin32.o)"
                continue
            fi
        fi
        local work=$build/$name.$arch
        rm -rf "$work"
        mkdir -p "$work"
        local res=
        if [ -f "$rc" ]; then
            res=$work/$name.res.o
            (cd "$root/tests" && $windres -o "$res" "$rc") || { echo "$name: $arch windres failed"; fails=$((fails + 1)); continue; }
        fi
        if declare -F gui_probe_prebuild >/dev/null; then
            gui_probe_prebuild $arch "$work" $gcc $windres || { echo "$name: $arch prebuild failed"; fails=$((fails + 1)); continue; }
        fi
        local extra=
        [ -f "$work/link.args" ] && extra=$(cat "$work/link.args")
        $gcc -O1 -Wall -o "$work/$name.exe" "$src" $res "$@" $extra 2>"$work/cc.log" \
            || { cat "$work/cc.log"; echo "$name: $arch compile failed"; fails=$((fails + 1)); continue; }
        "$bin" "$work/$name.exe" -o "$work/$name" -r "$rt" >"$work/relink.log" 2>&1 \
            || { cat "$work/relink.log"; echo "$name: $arch relink failed"; fails=$((fails + 1)); continue; }
        if grep -q "not implemented" "$work/relink.log"; then
            grep "not implemented" "$work/relink.log"
            echo "$name: $arch FAIL (unimplemented imports)"
            fails=$((fails + 1))
            continue
        fi
        if declare -F gui_probe_prepare >/dev/null; then
            gui_probe_prepare $arch "$work" $gcc || { echo "$name: $arch prepare failed"; fails=$((fails + 1)); continue; }
        fi
        (cd "$work" && timeout 90 xvfb-run -a -s "-screen 0 1024x768x24" "./$name") >"$work/run.log" 2>&1
        local st=$?
        ran=$((ran + 1))
        sed "s/^/[$arch] /" "$work/run.log"
        if [ $st -ne 0 ] || grep -q '^FAIL' "$work/run.log" || ! tail -n 1 "$work/run.log" | grep -q "^$name: 0 failures"; then
            echo "$name: $arch FAIL (exit $st)"
            fails=$((fails + 1))
        else
            echo "$name: $arch ok ($(grep -c '^ok ' "$work/run.log") checks)"
        fi
    done
    if [ $fails -ne 0 ]; then echo "$name: FAIL"; return 1; fi
    [ $ran -gt 0 ] || { echo "$name: SKIP"; return 77; }
    echo "$name: PASS"
    return 0
}
