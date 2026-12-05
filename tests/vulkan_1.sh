#!/bin/bash
# vulkan-1.dll on the host's libvulkan, for 64-bit (x86-64) and 32-bit (x86, PE32) programs.  Per architecture it
# relinks two probes (dynamic ELFs: they refer to vulkan-1.dll) and runs them with the host's Vulkan loader:
#   tests/vulkan_1_probe.c     loader behaviour, extensions, instance / device, transfer commands, Win32 surface and
#                              swap chain, calling convention (registers, stack), allocation callbacks;
#                              also relinked with --static, where Vulkan must fail cleanly
#   tests/vulkan_conv_probe.c  the structure layout differences of x86 (64-bit members aligned to 8 by Win32, to 4 by
#                              the host's i386 libvulkan): memory properties, pNext chains in both directions,
#                              timeline semaphores, buffer / image / descriptor structures, a compute dispatch with
#                              descriptor sets and templates, debug callbacks, allocation callbacks (the same
#                              program must pass in 64-bit builds, where nothing is converted)
#   tests/vulkan_1.sh [build-dir]                        x86-64: Xvfb + lavapipe;  x86: Xvfb + the first 32-bit ICD
#   ANYWIN_VK_DISPLAY=:0 tests/vulkan_1.sh [build-dir]   that X display, the host's default Vulkan drivers (GPU)
#   ANYWIN_VK_ARCH=x86-64|x86                             only that architecture
# lavapipe has no 32-bit build: the x86 run on a private Xvfb uses a 32-bit hardware ICD (Mesa ANV ...) without
# presentation (Xvfb has no DRI3), so its swap chain checks are skipped; a real display runs them.
# exit 0 PASS, 77 SKIP (nothing could run), 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
want=${ANYWIN_VK_ARCH:-}

if [ ! -x "$bin" ]; then echo "vulkan_1: run make BUILD=$(basename "$build") first" >&2; exit 2; fi
if ! ldconfig -p 2>/dev/null | grep -q 'libvulkan\.so\.1'; then echo "vulkan_1: SKIP (no host libvulkan.so.1)"; exit 77; fi

# the 32-bit hardware ICD manifests (colon separated): their library exists as an i386 ELF.  Not lavapipe (there is
# no 32-bit build) and not NVIDIA's (it needs the NVIDIA X driver, which a private Xvfb does not have)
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

total_fail=0
total_run=0

# run_arch ARCH MINGW RUNTIME
run_arch() {
    local arch=$1 cc=$2 rt=$3
    local dir=$build/vulkan_1 # x86-64: where it always was (the coverage corpus reads it); x86: next to it
    [ "$arch" = x86 ] && dir=$build/vulkan_1_x86
    local tag="vulkan_1[$arch]"
    if [ ! -f "$rt" ]; then echo "$tag: SKIP (no $(basename "$rt"))"; return; fi
    if ! command -v "$cc" >/dev/null 2>&1; then echo "$tag: SKIP (no $cc)"; return; fi
    local icd=""
    if [ -z "${ANYWIN_VK_DISPLAY:-}" ]; then
        command -v xvfb-run >/dev/null 2>&1 || { echo "$tag: SKIP (no xvfb-run)"; return; }
        if [ "$arch" = x86-64 ]; then
            icd=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json /etc/vulkan/icd.d/lvp_icd*.json 2>/dev/null | head -1)
            [ -n "$icd" ] || { echo "$tag: SKIP (no lavapipe ICD; set ANYWIN_VK_DISPLAY to use a real display)"; return; }
        else
            icd=$(icd32) || { echo "$tag: SKIP (no 32-bit Vulkan ICD: lavapipe is 64-bit only; set ANYWIN_VK_DISPLAY to use a real display)"; return; }
        fi
    elif [ "$arch" = x86 ] && ! [ -e /usr/lib32/libvulkan.so.1 -o -e /usr/lib/i386-linux-gnu/libvulkan.so.1 ]; then
        echo "$tag: SKIP (no 32-bit libvulkan.so.1)"
        return
    fi
    mkdir -p "$dir"
    total_run=$((total_run + 1))
    local probe name exe out st
    for probe in vulkan_1 vulkan_conv; do
        name=${probe}_probe
        exe=$dir/$probe.exe
        out=$dir/$probe
        "$cc" -O1 -Wall -o "$exe" "$root/tests/$name.c" -luser32 -lgdi32 || { echo "$tag: mingw compile of $name failed"; total_fail=1; return; }
        "$bin" "$exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 || { cat "$out.relink.log"; echo "$tag: relink of $probe failed"; total_fail=1; return; }
        grep -q 'linking dynamically' "$out.relink.log" || { cat "$out.relink.log"; echo "$tag: FAIL (not linked dynamically)"; total_fail=1; return; }
    done

    "$bin" --static "$dir/vulkan_1.exe" -o "$dir/vulkan_1-static" -r "$rt" >"$dir/vulkan_1-static.relink.log" 2>&1 \
        || { cat "$dir/vulkan_1-static.relink.log"; echo "$tag: static relink failed"; total_fail=1; return; }
    echo "== $tag static ELF (no host Vulkan: clean failure)"
    (cd "$dir" && timeout 30 "./vulkan_1-static" static) >"$dir/static.log" 2>&1
    st=$?
    cat "$dir/static.log"
    if [ $st -ne 0 ] || ! grep -q '^vulkan_probe: .* 0 failures' "$dir/static.log"; then echo "$tag: FAIL (static)"; total_fail=1; return; fi

    for probe in vulkan_1 vulkan_conv; do
        echo "== $tag $probe"
        local summary='^vulkan_probe: .* 0 failures'
        [ $probe = vulkan_conv ] && summary='^vulkan_conv_probe: .* 0 failures'
        if [ -n "${ANYWIN_VK_DISPLAY:-}" ]; then
            (cd "$dir" && DISPLAY=$ANYWIN_VK_DISPLAY ANYWIN_VK_NEED_PRESENT=1 timeout 120 "./$probe") >"$dir/$probe.log" 2>&1
            st=$?
        else
            local need=1
            [ "$arch" = x86 ] && need=0
            (cd "$dir" && VK_DRIVER_FILES=$icd VK_ICD_FILENAMES=$icd ANYWIN_STRICT=1 ANYWIN_VK_NEED_PRESENT=$need timeout 120 \
                xvfb-run -a -s "-screen 0 1280x720x24" "./$probe") >"$dir/$probe.log" 2>&1
            st=$?
        fi
        cat "$dir/$probe.log"
        if [ $st -ne 0 ] || grep -q '^FAIL' "$dir/$probe.log" || ! grep -q "$summary" "$dir/$probe.log"; then
            echo "$tag: FAIL ($probe, exit $st)"
            total_fail=1
            return
        fi
    done
    echo "$tag: PASS"
}

[ -z "$want" ] || [ "$want" = x86-64 ] && run_arch x86-64 x86_64-w64-mingw32-gcc "$build/libanywin.o"
[ -z "$want" ] || [ "$want" = x86 ] && run_arch x86 i686-w64-mingw32-gcc "$build/libanywin32.o"

if [ $total_run -eq 0 ]; then echo "vulkan_1: SKIP"; exit 77; fi
if [ $total_fail -ne 0 ]; then echo "vulkan_1: FAIL"; exit 1; fi
echo "vulkan_1: PASS"
exit 0
