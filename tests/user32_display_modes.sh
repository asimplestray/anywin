#!/bin/bash
# Display modes and the virtual display mode on a 1920x1080 Xvfb screen (tests/user32_display_modes_probe.c),
# on x86-64 and x86. Besides the probe's own checks, this script checks the X side: in the 800x600 mode the
# probe's frameless 800x600 window is an X window over the whole screen, SetCursorPos(400, 300) puts the X
# pointer at the screen's centre, and the X position (240, 0) (the left edge of the 1440x1080 image) is (0, 0)
# for the program; back in the screen's own mode the X window is 800x600 again.
# Usage: tests/user32_display_modes.sh [build-dir]    exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
[ -x "$bin" ] || { echo "user32_display_modes: run make first" >&2; exit 2; }
for t in xvfb-run xdotool; do
    command -v $t >/dev/null 2>&1 || { echo "user32_display_modes: SKIP (no $t)"; exit 77; }
done
ran=0
fail=0
for arch in x86_64 i686; do
    cc=$arch-w64-mingw32-gcc
    rt=$build/libanywin.o
    [ $arch = i686 ] && rt=$build/libanywin32.o
    if ! command -v $cc >/dev/null 2>&1 || [ ! -f "$rt" ]; then
        echo "user32_display_modes[$arch]: skipped (no $cc or $(basename "$rt"))"
        continue
    fi
    work=$build/user32_display_modes_$arch
    rm -rf "$work"
    mkdir -p "$work"
    $cc -O1 -Wall -mwindows -o "$work/probe.exe" "$root/tests/user32_display_modes_probe.c" || { fail=1; continue; }
    "$bin" "$work/probe.exe" -o "$work/probe" -r "$rt" >"$work/relink.log" 2>&1 || { cat "$work/relink.log"; fail=1; continue; }
    cat >"$work/run.sh" <<'EOS'
#!/bin/bash
cd "$(dirname "$0")"
rm -f step2 step4
./probe >probe.log 2>&1 &
pid=$!
waitfor() { for i in $(seq 300); do grep -q "^$1" probe.log && return 0; kill -0 $pid 2>/dev/null || return 1; sleep 0.05; done; return 1; }
geom() { # x y w h of the probe's X window
    local w; w=$(xdotool search --name '^anywin modes probe$' | head -1)
    [ -n "$w" ] && xdotool getwindowgeometry --shell "$w" | awk -F= '/^[XYWH]=|^WIDTH|^HEIGHT/{printf "%s ", $2}'
}
if waitfor ready1; then
    echo "X1 $(geom)" >x.log
    eval "$(xdotool getmouselocation --shell)"
    echo "P1 $X $Y" >>x.log
    xdotool mousemove 240 0
    sleep 0.2
    touch step2
fi
if waitfor ready3; then
    sleep 0.3
    echo "X3 $(geom)" >>x.log
    touch step4
fi
wait $pid
EOS
    chmod +x "$work/run.sh"
    ran=$((ran + 1))
    timeout 120 xvfb-run -a -s "-screen 0 1920x1080x24" "$work/run.sh"
    rc=$?
    x1=$(awk '/^X1/{print $2, $3, $4, $5}' "$work/x.log" 2>/dev/null)
    p1=$(awk '/^P1/{print $2, $3}' "$work/x.log" 2>/dev/null)
    x3=$(awk '/^X3/{print $4, $5}' "$work/x.log" 2>/dev/null)
    xs=ok
    [ "$x1" = "0 0 1920 1080" ] || { echo "  FAIL X window in 800x600 mode: '$x1' (want 0 0 1920 1080)"; xs=fail; }
    [ "$p1" = "960 540" ] || { echo "  FAIL X pointer after SetCursorPos(400, 300): '$p1' (want 960 540)"; xs=fail; }
    [ "$x3" = "800 600" ] || { echo "  FAIL X window size back in 1920x1080: '$x3' (want 800 600)"; xs=fail; }
    if [ $rc -ne 0 ] || [ $xs != ok ] || ! grep -q '^done fails=0$' "$work/probe.log" || grep -q '^FAIL' "$work/probe.log"; then
        echo "user32_display_modes[$arch]: FAILED (exit $rc)"
        grep -v '^ok ' "$work/probe.log" | sed 's/^/  /' | tail -30
        fail=1
    else
        echo "user32_display_modes[$arch]: ok ($(grep -c '^ok ' "$work/probe.log") checks + 3 X checks)"
    fi
done
[ $fail -ne 0 ] && exit 1
[ $ran -eq 0 ] && { echo "user32_display_modes: SKIP (no MinGW toolchain or runtime)"; exit 77; }
exit 0
