#!/bin/bash
# Shared runner of the GDI probes (tests/gdi_stretch.sh, gdi_shapes.sh, gdi_objects.sh).
# Builds tests/NAME_probe.c with MinGW for x86_64 and, when i686-w64-mingw32-gcc and the x86
# runtime (libanywin32.o) exist, for i686; relinks each (no import may be left unimplemented)
# and runs it under xvfb-run.  The probe prints "ok/FAIL <check>" lines and "done fails=N".
# Environment: PROBE_RC   a .rc file to compile into the probe (windres, run in its directory)
#              PROBE_ARGS arguments passed to the probe
# Usage: tests/gdi_probe_run.sh NAME [build-dir]   exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
name=$1
root=$(cd "$(dirname "$0")/.." && pwd)
build=${2:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/$name
[ -x "$bin" ] && [ -f "$build/libanywin.o" ] || { echo "$name: run make first" >&2; exit 2; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "$name: SKIP (no x86_64-w64-mingw32-gcc)"; exit 77; }
command -v xvfb-run >/dev/null 2>&1 || { echo "$name: SKIP (no xvfb-run)"; exit 77; }
mkdir -p "$work"
fails=0
ran=0

one() { # one ARCH CC WINDRES RUNTIME
    local arch=$1 cc=$2 windres=$3 rt=$4 res=
    local exe=$work/${name}_$arch.exe out=$work/${name}_$arch log=$work/${name}_$arch.log
    if [ -n "${PROBE_RC:-}" ]; then
        res=$work/${name}_$arch.res.o
        (cd "$(dirname "$PROBE_RC")" && "$windres" -O coff -o "$res" "$(basename "$PROBE_RC")") ||
            { echo "$name: $arch windres failed"; fails=$((fails + 1)); return; }
    fi
    "$cc" -O1 -Wall -Wno-unused -o "$exe" "$root/tests/${name}_probe.c" $res -lgdi32 -luser32 ||
        { echo "$name: $arch compile failed"; fails=$((fails + 1)); return; }
    "$bin" "$exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 ||
        { cat "$out.relink.log"; echo "$name: $arch relink failed"; fails=$((fails + 1)); return; }
    if grep "not implemented" "$out.relink.log"; then
        echo "$name: $arch has unimplemented imports"
        fails=$((fails + 1))
        return
    fi
    # shellcheck disable=SC2086
    (cd "$work" && timeout 120 xvfb-run -a "$out" ${PROBE_ARGS:-}) >"$log" 2>&1 </dev/null
    local rc=$?
    ran=$((ran + 1))
    if [ $rc -ne 0 ] || grep -q '^FAIL' "$log" || ! grep -q '^done fails=0$' "$log"; then
        echo "$name: $arch FAILED (exit $rc, log $log)"
        grep '^FAIL' "$log" | sed 's/^/  /'
        tail -3 "$log" | sed 's/^/  /'
        fails=$((fails + 1))
    else
        echo "$name: $arch ok ($(grep -c '^ok ' "$log") checks)"
    fi
}

one x86_64 x86_64-w64-mingw32-gcc x86_64-w64-mingw32-windres "$build/libanywin.o"
if command -v i686-w64-mingw32-gcc >/dev/null 2>&1 && [ -f "$build/libanywin32.o" ]; then
    one i686 i686-w64-mingw32-gcc i686-w64-mingw32-windres "$build/libanywin32.o"
else
    echo "$name: i686 SKIP (no i686-w64-mingw32-gcc or libanywin32.o)"
fi
[ $fails -eq 0 ] || { echo "$name: FAILED"; exit 1; }
echo "$name: ok ($ran runs)"
