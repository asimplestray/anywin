#!/bin/bash
# ncrypt key handles (NCryptOpenStorageProvider, NCryptImportKey, NCryptSignHash,
# NCryptVerifySignature, NCryptFreeObject) and CryptAcquireCertificatePrivateKey over a certificate
# context that carries key properties. Relinks tests/ncrypt_probe.c.
# Usage: tests/ncrypt.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
exe=$build/ncrypt_probe.exe
out=$build/ncrypt_probe
log=$build/ncrypt.log

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "ncrypt: run make first" >&2; exit 2; fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "ncrypt: SKIP (no mingw)" >&2; exit 77; }

x86_64-w64-mingw32-gcc -O1 -Wall -o "$exe" "$root/tests/ncrypt_probe.c" -lbcrypt -lncrypt -lcrypt32 -ladvapi32 -lkernel32 \
    || { echo "ncrypt: mingw compile failed"; exit 1; }
"$bin" "$exe" -o "$out" -r "$rt" >"$out.relink.log" 2>&1 \
    || { cat "$out.relink.log"; echo "ncrypt: relink failed"; exit 1; }
grep -q ', 0 unimplemented' "$out.relink.log" || { grep -i unimpl "$out.relink.log"; echo "ncrypt: unimplemented imports"; exit 1; }
ANYWIN_STRICT=1 timeout 60 "$out" >"$log" 2>&1
rc=$?
grep -v '^ok ' "$log"
if [ $rc -ne 0 ] || ! grep -q '^ncrypt_probe: ok' "$log"; then
    echo "ncrypt: FAILED (exit $rc, log $log)" >&2
    exit 1
fi
echo "ncrypt: ok ($(grep -c '^ok ' "$log") checks)"
