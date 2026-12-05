#!/bin/bash
# tools/preflight, the game checker: its unit tests, then its text report on two programs.
#   todo.exe              every import implemented, nothing to set up: "ready", exit status 0
#   preflight_probe.c     Direct3D 9 import, steam_api64.dll and xinput1_4.dll loaded by name: asks for
#                         DXVK's d3d9.dll and --steam (exit status 1), puts --steam in the command,
#                         notes controllers; the d3d9 import does not count as a missing function
# Usage: tests/preflight.sh [build-dir]
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
bin=$build/anywin
manifest=$root/tools/preflight/Cargo.toml

if [ ! -x "$bin" ] || [ ! -f "$build/libanywin.o" ]; then echo "preflight: run make first" >&2; exit 2; fi
if ! command -v cargo >/dev/null 2>&1; then echo "preflight: SKIP (no cargo)" >&2; exit 77; fi

cargo test --release --quiet --manifest-path "$manifest" || { echo "preflight: unit tests failed"; exit 1; }
cargo build --release --quiet --manifest-path "$manifest" || { echo "preflight: build failed"; exit 1; }
pf() { cargo run --release --quiet --manifest-path "$manifest" -- --report --anywin "$bin" "$@" 2>/dev/null; }

fail=0
expect() { # expect LABEL TEXT REPORT
    if ! grep -qF -- "$2" <<<"$3"; then echo "preflight: $1: missing \"$2\""; fail=1; fi
}

work=$(mktemp -d "${TMPDIR:-/tmp}/preflight.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

# 1. ready
cp "$root/todo.exe" "$work/"
out=$(pf "$work/todo.exe"); st=$?
[ $st -eq 0 ] || { echo "preflight: todo: exit status $st, want 0"; fail=1; }
expect todo "READY TO RELINK" "$out"
expect todo "Every imported function is available" "$out"
echo "$out" >"$build/preflight.todo.txt"

# 2. Direct3D 9 + Steam + XInput
if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
    mkdir -p "$work/game"
    x86_64-w64-mingw32-gcc -O1 -o "$work/game/probe.exe" "$root/tests/preflight_probe.c" -ld3d9 ||
        { echo "preflight: mingw compile failed"; exit 1; }
    out=$(pf "$work/game"); st=$?
    echo "$out" >"$build/preflight.probe.txt"
    [ $st -eq 1 ] || { echo "preflight: probe: exit status $st, want 1"; fail=1; }
    expect probe "NEEDS SETUP BEFORE RELINKING" "$out"
    expect probe "Needs DXVK for Direct3D 9" "$out"
    expect probe "d3d9.dll: not in the game folder" "$out"
    expect probe "Relink with --steam" "$out"
    expect probe "Game controllers are not supported yet" "$out"
    expect probe "anywin --steam probe.exe" "$out"
    expect probe "Every other imported function is available" "$out"
else
    echo "preflight: no mingw, the Direct3D/Steam case is skipped"
fi

[ $fail -eq 0 ] && echo "preflight: ok"
exit $fail
