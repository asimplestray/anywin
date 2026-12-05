#!/bin/bash
# The generated Vulkan thunks (runtime/vulkan_thunks.c, from tools/gen_vk_thunks.py and the Khronos registry):
#   - they are up to date: regenerating from the registry gives the committed file;
#   - the structure layouts that the x86 conversion is built on (tools/vk_model.py) match what real compilers
#     lay out, for the Win32 x86 ABI (i686 MinGW: 64-bit members 8-aligned) and the host's i386 ABI (gcc -m32: 4).
# The registry: ANYWIN_VK_XML=<vk.xml>, else Vulkan-Headers v1.4.363's (the version the committed file was
# generated from) is downloaded once, checksum verified, into <build-dir>.
#   tests/vulkan_thunks.sh [build-dir]       exit 0 PASS, 77 SKIP, 1 FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
VK_SHA256=55ec60950cfb18c3575dcf5fd52741b2bb70eb1e466408f803a91049973ee6fb
command -v python3 >/dev/null 2>&1 || { echo "vulkan_thunks: SKIP (no python3)"; exit 77; }
xml=${ANYWIN_VK_XML:-}
if [ -z "$xml" ]; then
    xml=$build/vk-1.4.363.xml
    if [ ! -f "$xml" ]; then
        command -v curl >/dev/null 2>&1 || { echo "vulkan_thunks: SKIP (no curl to fetch the registry; set ANYWIN_VK_XML)"; exit 77; }
        mkdir -p "$build"
        host=raw.github
        curl -sfL -m 120 -o "$xml" "https://${host}usercontent.com/KhronosGroup/Vulkan-Headers/v1.4.363/registry/vk.xml" \
            || { rm -f "$xml"; echo "vulkan_thunks: SKIP (cannot download the registry; set ANYWIN_VK_XML)"; exit 77; }
        echo "$VK_SHA256  $xml" | sha256sum -c --quiet - || { rm -f "$xml"; echo "vulkan_thunks: FAIL (registry checksum)"; exit 1; }
    fi
fi
[ -f "$xml" ] || { echo "vulkan_thunks: SKIP (no registry at $xml)"; exit 77; }
work=$(mktemp -d "${TMPDIR:-/tmp}/vulkan_thunks.XXXXXX") || exit 2
trap 'rm -rf "$work"' EXIT

python3 -I "$root/tools/gen_vk_thunks.py" "$xml" "$work/vulkan_thunks.c" >/dev/null || { echo "vulkan_thunks: FAIL (generator)"; exit 1; }
if ! cmp -s "$work/vulkan_thunks.c" "$root/runtime/vulkan_thunks.c"; then
    echo "vulkan_thunks: FAIL (runtime/vulkan_thunks.c is not what tools/gen_vk_thunks.py generates from this registry)"
    exit 1
fi
echo "ok   runtime/vulkan_thunks.c is up to date"

python3 -I "$root/tools/vk_layout_check.py" "$xml" "$work"
st=$?
if [ $st -eq 77 ]; then echo "vulkan_thunks: SKIP (no -m32 gcc or i686 MinGW to check the layouts)"; exit 77; fi
[ $st -eq 0 ] || exit 1
echo "vulkan_thunks: PASS"
