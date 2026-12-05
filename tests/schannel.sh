#!/bin/bash
# Schannel regression test: runtime/secur32.c must expose libcurl's SecurityFunctionTableW and keep
# the Schannel buffer contract. The probe is relinked with a stub OpenSSL (a 5-byte header, the
# plaintext, a 17-byte tag) so the token loop runs without crypto or a network, and the reported
# header/data/trailer lengths are observable. Guards the bug where EncryptMessage reported the
# ciphertext record length in the DATA buffer, so libcurl sent the wrong count and corrupted its
# header list.
# Usage: tests/schannel.sh [build-dir]     exit 0 PASS, 77 SKIP (no mingw), else FAIL
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "schannel: run make first" >&2; exit 2; fi
if ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
    echo "schannel: SKIP (no mingw)" >&2
    exit 77
fi

work=$build/schannel
rm -rf "$work"
mkdir -p "$work"

for lib in libssl-3-x64 libcrypto-3-x64; do
    x86_64-w64-mingw32-gcc -O1 -Wall -shared -o "$work/$lib.dll" "$root/tests/schannel_fake_openssl.c" \
        || { echo "schannel: mingw failed ($lib stub)"; exit 1; }
done
x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/schannel_probe.exe" "$root/tests/schannel_probe.c" -lsecur32 \
    || { echo "schannel: mingw failed (probe)"; exit 1; }

"$bin" "$work/schannel_probe.exe" -o "$work/schannel_probe" -r "$rt" \
    --bundle "$work/libssl-3-x64.dll" --bundle "$work/libcrypto-3-x64.dll" \
    >"$work/relink.log" 2>&1 || { echo "schannel: relink failed (log: $work/relink.log)"; exit 1; }

file -b "$work/schannel_probe" | grep -q "statically linked" \
    || { echo "schannel: the probe is not a static ELF"; exit 1; }
timeout 60 "$work/schannel_probe" >"$work/run.log" 2>&1
rc=$?
cat "$work/run.log"
if [ $rc -ne 0 ] || grep -q '^FAIL' "$work/run.log" || ! grep -q '^schannel_probe: ok$' "$work/run.log"; then
    echo "schannel: FAILED (exit $rc)" >&2
    exit 1
fi
echo "schannel: ok"