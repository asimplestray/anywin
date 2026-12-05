#!/bin/bash
# SuperTuxKart kernel-side imports probe (worker B): relinks tests/stk_kernel_probe.c (MinGW, no CRT)
# with tests/stk_kernel_probe.rc (RCDATA resources) and runs it under Xvfb with ANYWIN_STRICT=1.
# Covers files/dirs/attributes/SetFilePointer, two-handle LockFileEx conflicts, file mappings,
# SHGetFolderPathW, GetSystemInfo/GlobalMemoryStatusEx, VerifyVersionInfoW, heaps, resources,
# CryptoAPI MD5/SHA1/SHA256 known answers, UUIDs, GetAdaptersAddresses, WSASendTo/WSARecvFrom, DnsQuery_W.
# Usage: tests/stk_kernel.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
exe=$build/stk_kernel_probe.exe
out=$build/stk_kernel_probe
log=$build/stk_kernel.log
home=$build/stk_kernel_home

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "stk_kernel: run make first" >&2; exit 2; fi
for t in x86_64-w64-mingw32-gcc x86_64-w64-mingw32-windres xvfb-run; do
    command -v $t >/dev/null 2>&1 || { echo "stk_kernel: SKIP (no $t)" >&2; exit 77; }
done

x86_64-w64-mingw32-windres "$root/tests/stk_kernel_probe.rc" -O coff -o "$build/stk_kernel_probe_res.o" || exit 1
x86_64-w64-mingw32-gcc -O1 -Wall -ffreestanding -fno-builtin -nostdlib -e entry -o "$exe" \
    "$root/tests/stk_kernel_probe.c" "$build/stk_kernel_probe_res.o" \
    -lkernel32 -ladvapi32 -lshell32 -lws2_32 -liphlpapi -ldnsapi -lole32 -lrpcrt4 -lversion -luuid -lntdll \
    || { echo "stk_kernel: mingw compile failed"; exit 1; }
"$bin" -r "$rt" "$exe" -o "$out" >"$out.relink.log" 2>&1 || { cat "$out.relink.log"; echo "stk_kernel: relink failed"; exit 1; }
grep -q ', 0 unimplemented' "$out.relink.log" || { cat "$out.relink.log"; echo "stk_kernel: unimplemented imports"; exit 1; }
rm -rf "$home"; mkdir -p "$home"
HOME="$home" ANYWIN_STRICT=1 timeout 120 xvfb-run -a "$out" >"$log" 2>&1
rc=$?
grep -v '=ok$' "$log"
if [ $rc -ne 0 ] || ! grep -q '^failures=0$' "$log"; then echo "stk_kernel: FAILED (exit $rc, log $log)" >&2; exit 1; fi
echo "stk_kernel: ok ($(grep -c '=ok$' "$log") checks)"
