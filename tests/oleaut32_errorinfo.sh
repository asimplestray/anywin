#!/bin/bash
# oleaut32 error info objects: CreateErrorInfo / SetErrorInfo / GetErrorInfo, by name and by
# ordinal (202 / 201 / 200). Relinks tests/oleaut32_errorinfo_probe.c twice.
# Usage: tests/oleaut32_errorinfo.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
work=$build/oleaut32_errorinfo_work

if [ ! -x "$bin" ] || [ ! -f "$rt" ]; then echo "oleaut32_errorinfo: run make first" >&2; exit 2; fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "oleaut32_errorinfo: SKIP (no mingw)" >&2; exit 77; }
rm -rf "$work"; mkdir -p "$work"

x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/name.exe" "$root/tests/oleaut32_errorinfo_probe.c" \
    -loleaut32 -lole32 -luuid -lkernel32 || { echo "oleaut32_errorinfo: mingw compile failed"; exit 1; }
cat >"$work/oleaut32.def" <<'DEF'
LIBRARY oleaut32.dll
EXPORTS
ord200 @200 NONAME
ord201 @201 NONAME
ord202 @202 NONAME
DEF
x86_64-w64-mingw32-dlltool -d "$work/oleaut32.def" -l "$work/libord.a" -D oleaut32.dll \
    || { echo "oleaut32_errorinfo: dlltool failed"; exit 1; }
x86_64-w64-mingw32-gcc -O1 -Wall -DUSE_ORD -o "$work/ord.exe" "$root/tests/oleaut32_errorinfo_probe.c" \
    "$work/libord.a" -lole32 -luuid -lkernel32 -loleaut32 || { echo "oleaut32_errorinfo: ordinal compile failed"; exit 1; }

fail=0
for p in name ord; do
    "$bin" "$work/$p.exe" -o "$work/$p" -r "$rt" >"$work/$p.relink.log" 2>&1 \
        || { cat "$work/$p.relink.log"; echo "oleaut32_errorinfo: relink of $p failed"; exit 1; }
    grep -q ', 0 unimplemented' "$work/$p.relink.log" \
        || { grep -i unimpl "$work/$p.relink.log"; echo "oleaut32_errorinfo: unimplemented imports in $p"; fail=1; }
    ANYWIN_STRICT=1 timeout 60 "$work/$p" >"$work/$p.log" 2>&1
    rc=$?
    grep -v '^ok ' "$work/$p.log"
    if [ $rc -ne 0 ] || ! grep -q '^errorinfo_probe: ok' "$work/$p.log"; then
        echo "oleaut32_errorinfo: $p FAILED (exit $rc, log $work/$p.log)" >&2
        fail=1
    fi
done
[ $fail -eq 0 ] || exit 1
echo "oleaut32_errorinfo: ok ($(cat "$work"/name.log "$work"/ord.log | grep -c '^ok ') checks)"
