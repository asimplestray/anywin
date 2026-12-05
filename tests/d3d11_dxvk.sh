#!/bin/bash
# D3D11 through DXVK, for 64-bit (x86-64) and 32-bit (x86, PE32) programs: relinks tests/d3d11_dxvk_probe.c together
# with DXVK's unmodified d3d11.dll and dxgi.dll of the same bitness (bundled into the ELF like any DLL next to an exe)
# and runs it.  DXVK renders on the host's Vulkan driver through the runtime's vulkan-1.dll (on x86 through the
# structure conversion of runtime/vulkan_conv32.c) and presents into the anywin window.  The probe checks the
# rendered back buffer itself; this script also captures the X window while the probe keeps presenting and checks
# that the frame is on screen.
#   tests/d3d11_dxvk.sh [build-dir]                        x86-64: private Xvfb + lavapipe;  x86: private Xvfb + a
#                                                          32-bit hardware ICD (no presentation there: the
#                                                          rendering and read-back checks run, the window capture
#                                                          does not)
#   ANYWIN_VK_DISPLAY=:0 tests/d3d11_dxvk.sh [build-dir]   that X display, the host's default drivers (GPU): both
#                                                          architectures present and are captured
#   ANYWIN_VK_ARCH=x86-64|x86                               only that architecture
# DXVK: ANYWIN_DXVK_DIR=<DXVK release directory with x64/ and x32/>, or a directory holding d3d11.dll and dxgi.dll
# for x86-64 (ANYWIN_DXVK_DIR32 likewise for x86); else DXVK 3.2 is downloaded once (checksum verified) into
# <build-dir>/dxvk-3.2.  exit 0 PASS, 77 SKIP, 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
want=${ANYWIN_VK_ARCH:-}
DXVK_VER=3.2
DXVK_SHA256=17449ed21602377971289eb2984750699825ac1bac3bbfa2426b2bba0f355692

if [ ! -x "$bin" ]; then echo "d3d11_dxvk: run make BUILD=$(basename "$build") first" >&2; exit 2; fi
for t in xdotool import python3; do
    command -v $t >/dev/null 2>&1 || { echo "d3d11_dxvk: SKIP (no $t)"; exit 77; }
done
if ! ldconfig -p 2>/dev/null | grep -q 'libvulkan\.so\.1'; then echo "d3d11_dxvk: SKIP (no host libvulkan.so.1)"; exit 77; fi

# the 32-bit hardware ICD manifests (see tests/vulkan_1.sh)
icd32() {
    local f lib p list=""
    for f in /usr/share/vulkan/icd.d/*.json /etc/vulkan/icd.d/*.json /usr/local/share/vulkan/icd.d/*.json; do
        [ -f "$f" ] || continue
        lib=$(sed -n 's/.*"library_path"[^"]*"\([^"]*\)".*/\1/p' "$f" | head -1)
        [ -n "$lib" ] || continue
        case $lib in *lvp*|*nvidia*) continue ;; esac
        for p in /usr/lib32 /usr/lib/i386-linux-gnu /usr/lib/i686-linux-gnu /usr/lib; do
            if [ -f "$p/$lib" ] && file -L "$p/$lib" | grep -q 'ELF 32-bit'; then list=${list:+$list:}$f; break; fi
        done
    done
    [ -n "$list" ] && echo "$list"
}

# DXVK's DLLs of one bitness (x64 | x32): prints the directory
dxvk_dir() {
    local sub=$1 d=""
    if [ "$sub" = x64 ]; then d=${ANYWIN_DXVK_DIR:-}; else d=${ANYWIN_DXVK_DIR32:-}; fi
    if [ -n "$d" ]; then
        [ -f "$d/$sub/d3d11.dll" ] && d=$d/$sub
        [ -z "${ANYWIN_DXVK_DIR32:-}" ] && [ "$sub" = x32 ] && [ -n "${ANYWIN_DXVK_DIR:-}" ] && [ -f "$ANYWIN_DXVK_DIR/x32/d3d11.dll" ] && d=$ANYWIN_DXVK_DIR/x32
        echo "$d"
        return
    fi
    d=$build/dxvk-$DXVK_VER/$sub
    if [ ! -f "$d/d3d11.dll" ]; then
        command -v curl >/dev/null 2>&1 || return 1
        local tgz=$build/dxvk-$DXVK_VER.tar.gz
        if [ ! -f "$tgz" ]; then
            curl -sfL -o "$tgz" "https://github.com/doitsujin/dxvk/releases/download/v$DXVK_VER/dxvk-$DXVK_VER.tar.gz" \
                || { rm -f "$tgz"; return 1; }
        fi
        echo "$DXVK_SHA256  $tgz" | sha256sum -c --quiet - || { rm -f "$tgz"; echo "d3d11_dxvk: FAIL (DXVK checksum)" >&2; return 2; }
        tar xzf "$tgz" -C "$build" "dxvk-$DXVK_VER/x64/d3d11.dll" "dxvk-$DXVK_VER/x64/dxgi.dll" \
            "dxvk-$DXVK_VER/x32/d3d11.dll" "dxvk-$DXVK_VER/x32/dxgi.dll" || return 2
        rm -f "$tgz"
    fi
    echo "$d"
}

total_fail=0
total_run=0

# run_arch ARCH SUBDIR MINGW RUNTIME
run_arch() {
    local arch=$1 sub=$2 cc=$3 rt=$4
    local tag="d3d11_dxvk[$arch]"
    local dir=$build/d3d11_dxvk # x86-64: where it always was (tests/bench_d3d11.py reads it); x86: next to it
    [ "$arch" = x86 ] && dir=$build/d3d11_dxvk_x86
    local exe=$dir/d3d11_dxvk.exe out=$dir/d3d11_dxvk
    if [ ! -f "$rt" ]; then echo "$tag: SKIP (no $(basename "$rt"))"; return; fi
    command -v "$cc" >/dev/null 2>&1 || { echo "$tag: SKIP (no $cc)"; return; }
    local dxvk
    dxvk=$(dxvk_dir "$sub")
    case $? in
        1) echo "$tag: SKIP (no curl to fetch DXVK; set ANYWIN_DXVK_DIR)"; return ;;
        2) total_fail=1; return ;;
    esac
    { [ -f "$dxvk/d3d11.dll" ] && [ -f "$dxvk/dxgi.dll" ]; } || { echo "$tag: SKIP (no d3d11.dll / dxgi.dll in $dxvk)"; return; }
    local icd="" capture=1
    if [ -z "${ANYWIN_VK_DISPLAY:-}" ]; then
        command -v xvfb-run >/dev/null 2>&1 || { echo "$tag: SKIP (no xvfb-run)"; return; }
        if [ "$arch" = x86-64 ]; then
            icd=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json /etc/vulkan/icd.d/lvp_icd*.json 2>/dev/null | head -1)
            [ -n "$icd" ] || { echo "$tag: SKIP (no lavapipe ICD; set ANYWIN_VK_DISPLAY to use a real display)"; return; }
        else
            icd=$(icd32) || { echo "$tag: SKIP (no 32-bit Vulkan ICD: lavapipe is 64-bit only; set ANYWIN_VK_DISPLAY to use a real display)"; return; }
            capture=0 # no DRI3 on Xvfb: the 32-bit hardware drivers cannot present there
        fi
    elif [ "$arch" = x86 ] && ! [ -e /usr/lib32/libvulkan.so.1 -o -e /usr/lib/i386-linux-gnu/libvulkan.so.1 ]; then
        echo "$tag: SKIP (no 32-bit libvulkan.so.1)"
        return
    fi
    mkdir -p "$dir"
    total_run=$((total_run + 1))
    cp "$dxvk/d3d11.dll" "$dxvk/dxgi.dll" "$dir/"
    "$cc" -O1 -Wall -o "$exe" "$root/tests/d3d11_dxvk_probe.c" -ld3d11 -ldxgi -luser32 -lgdi32 \
        || { echo "$tag: mingw compile failed"; total_fail=1; return; }
    "$bin" "$exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 || { cat "$out.relink.log"; echo "$tag: relink failed"; total_fail=1; return; }
    cat "$out.relink.log"
    grep -q '2 dlls' "$out.relink.log" || { echo "$tag: FAIL (d3d11.dll / dxgi.dll not bundled)"; total_fail=1; return; }
    grep -q 'linking dynamically' "$out.relink.log" || { echo "$tag: FAIL (not linked dynamically)"; total_fail=1; return; }

    # runs the probe, waits until it presents, captures its window, lets it finish
    cat >"$dir/run.sh" <<'EOS'
#!/bin/bash
cd "$(dirname "$0")"
rm -f d3d11_stop capture.ppm
./d3d11_dxvk >probe.log 2>&1 &
pid=$!
for i in $(seq 600); do grep -q '^presenting' probe.log && break; kill -0 $pid 2>/dev/null || break; sleep 0.1; done
if [ "${D3D11_CAPTURE:-1}" = 1 ] && grep -q '^presenting' probe.log; then
    sleep 0.5
    w=$(xdotool search --name '^anywin d3d11 probe$' | head -1)
    [ -n "$w" ] && import -window "$w" capture.ppm
fi
touch d3d11_stop
wait $pid
EOS
    chmod +x "$dir/run.sh"
    local st
    if [ -n "${ANYWIN_VK_DISPLAY:-}" ]; then
        DISPLAY=$ANYWIN_VK_DISPLAY timeout 180 "$dir/run.sh"
        st=$?
    else
        D3D11_CAPTURE=$capture D3D11_PROBE_NO_PRESENT=$([ $capture = 1 ] || echo 1) VK_DRIVER_FILES=$icd VK_ICD_FILENAMES=$icd \
            timeout 180 xvfb-run -a -s "-screen 0 1280x720x24" "$dir/run.sh"
        st=$?
    fi
    cat "$dir/probe.log"
    grep -h -A1 '^info:  Creating device' "$dir/d3d11_dxvk_d3d11.log" 2>/dev/null | sed 's/^info:  /DXVK: /'
    if [ $st -ne 0 ]; then echo "$tag: FAIL (exit $st)"; total_fail=1; return; fi
    if grep -q '^FAIL' "$dir/probe.log"; then echo "$tag: FAIL"; total_fail=1; return; fi
    if ! grep -q '^d3d11_probe: .* 0 failures' "$dir/probe.log"; then echo "$tag: FAIL (no summary)"; total_fail=1; return; fi

    if [ $capture = 1 ]; then
        # the presented frame in the window: clear colour around a red / green / blue triangle with a mixed middle
        [ -s "$dir/capture.ppm" ] || { echo "$tag: FAIL (window not captured)"; total_fail=1; return; }
        python3 -I - "$dir/capture.ppm" <<'EOP' || { echo "$tag: FAIL (presented frame not in the window)"; total_fail=1; return; }
import re, sys
d = open(sys.argv[1], "rb").read()
m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+(\d+)\s", d)
w, h, mx = int(m.group(1)), int(m.group(2)), int(m.group(3))
px = d[m.end():]
bpp = 6 if mx > 255 else 3
def at(x, y):
    o = (y * w + x) * bpp
    return tuple(px[o + k * (bpp // 3)] for k in range(3))
near = lambda p, q, t=24: all(abs(a - b) <= t for a, b in zip(p, q))
n = w * h
clear = sum(1 for i in range(0, n, 7) if near(at(i % w, i // w), (0, 0, 64))) * 7
red = sum(1 for i in range(n) if (lambda p: p[0] > 200 and p[1] < 70 and p[2] < 70)(at(i % w, i // w)))
green = sum(1 for i in range(n) if (lambda p: p[1] > 200 and p[0] < 70 and p[2] < 70)(at(i % w, i // w)))
blue = sum(1 for i in range(n) if (lambda p: p[2] > 200 and p[0] < 70 and p[1] < 70)(at(i % w, i // w)))
mid = at(w // 2, h // 2)
print("window capture %dx%d: corner %s middle %s, clear %d%%, red %d, green %d, blue %d px" %
      (w, h, at(3, 3), mid, 100 * clear // n, red, green, blue))
ok = (w, h) == (400, 300) and near(at(3, 3), (0, 0, 64)) and clear > n // 3 and min(red, green, blue) > 20 \
     and min(mid) > 30
sys.exit(0 if ok else 1)
EOP
    else
        echo "$tag: window capture skipped (this display cannot present; ANYWIN_VK_DISPLAY runs it)"
    fi
    echo "$tag: PASS"
}

[ -z "$want" ] || [ "$want" = x86-64 ] && run_arch x86-64 x64 x86_64-w64-mingw32-gcc "$build/libanywin.o"
[ -z "$want" ] || [ "$want" = x86 ] && run_arch x86 x32 i686-w64-mingw32-gcc "$build/libanywin32.o"

if [ $total_run -eq 0 ]; then echo "d3d11_dxvk: SKIP"; exit 77; fi
if [ $total_fail -ne 0 ]; then echo "d3d11_dxvk: FAIL"; exit 1; fi
echo "d3d11_dxvk: PASS"
exit 0
