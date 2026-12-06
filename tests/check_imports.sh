#!/bin/bash
# Report imports of a PE that the runtime still does not implement: its own imports and the P/Invokes
# of the managed assemblies next to it (both are MISS lines of anywin --list).
# Usage: tests/check_imports.sh [build-dir] [exe...]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
shift 2>/dev/null || true
bin=$build/anywin
rt=$build/libanywin.o
if [ ! -x "$bin" ]; then
    echo "check_imports: $bin missing (run make)" >&2
    exit 2
fi
if [ $# -eq 0 ]; then
    set -- "$root/todo.exe"
fi
rc=0
for exe in "$@"; do
    echo "== $exe"
    out=$("$bin" --list -r "$rt" "$exe" 2>&1)
    echo "$out" | grep -E '^(MISS|pinv MISS)' || true
    n=$(echo "$out" | grep -cE '^(MISS|pinv MISS)')
    echo "-- $n missing"
    [ "$n" -eq 0 ] || rc=1
done
exit $rc
