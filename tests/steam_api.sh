#!/bin/bash
# Steam client bridge (runtime/steamclient.c): the game keeps its own steam_api64.dll, and with
# --steam the runtime's steamclient64 forwards that DLL's interface calls to the native Linux client.
#   1. Without --steam the program stays static and Steam is "not running" for it, also when it is
#      dynamic for another reason and when the registry still names the client from an earlier run.
#   2. With --steam, a fake Valve-style steam_api64.dll (tests/steam_api_fake.c) finds the client
#      through the registry and loads it; the probe (tests/steam_api_probe.c) calls MSVC vtable slots
#      that must reach the right methods of a g++-built fake client (tests/steamclient_fake.cpp):
#      overloads, struct returns, CGameID, float arguments, interface versions, paths, callbacks
#      and call results in the other packing.
#   3. With --steam and Steam not running, the DLL is told so, as on Windows.
# Usage: tests/steam_api.sh [build-dir]
#   exit 0 PASS, 77 SKIP (no mingw/host c++), 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
rt=$build/libanywin.o
dir=$build/steam_api
fake=$dir/steamclient.so

fail() { echo "steam_api: FAILED ($*)" >&2; exit 1; }

if [ ! -x "$bin" ] || [ ! -f "$rt" ] || [ ! -f "$build/libanywin_steam.o" ]; then
    echo "steam_api: run make first" >&2
    exit 2
fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "steam_api: SKIP (no mingw)" >&2; exit 77; }
command -v c++ >/dev/null 2>&1 || { echo "steam_api: SKIP (no host c++)" >&2; exit 77; }

rm -rf "$dir"
mkdir -p "$dir/game" "$dir/home/.steam" "$dir/home2" "$dir/home3"

x86_64-w64-mingw32-gcc -O1 -Wall -shared -o "$dir/game/steam_api64.dll" "$root/tests/steam_api_fake.c" \
    || fail "mingw compile of the fake steam_api64.dll"
x86_64-w64-mingw32-gcc -O1 -Wall -o "$dir/game/probe.exe" "$root/tests/steam_api_probe.c" \
    "$dir/game/steam_api64.dll" || fail "mingw compile of the probe"
c++ -shared -fPIC -O2 -Wall -o "$fake" "$root/tests/steamclient_fake.cpp" || fail "fake steamclient compile"

# The registry and the Steam pid file live under $HOME: a private one per run. The pid is this
# shell's, a process that is alive while the probe runs.
echo $$ >"$dir/home/.steam/steam.pid"
run() { # run NAME HOME ELF ARGS...
    local name=$1 home=$2 elf=$3
    shift 3
    HOME=$home ANYWIN_STEAMCLIENT="$fake" ANYWIN_STRICT=1 "$elf" "$@" >"$dir/$name.log" 2>&1
    local rc=$?
    cat "$dir/$name.log"
    [ $rc -eq 0 ] || fail "$name (exit $rc)"
}

# 1. without --steam: static, the game's own steam_api64.dll embedded, no client
"$bin" "$dir/game/probe.exe" -o "$dir/probe_static" -r "$rt" >"$dir/static.relink.log" 2>&1 \
    || { cat "$dir/static.relink.log"; fail "static relink"; }
file "$dir/probe_static" | grep -q "statically linked" || fail "a steam_api64.dll import made the ELF dynamic"
run static "$dir/home2" "$dir/probe_static" nosteam

"$bin" --dynamic "$dir/game/probe.exe" -o "$dir/probe_dynamic" -r "$rt" >"$dir/dynamic.relink.log" 2>&1 \
    || { cat "$dir/dynamic.relink.log"; fail "dynamic relink"; }
run dynamic "$dir/home2" "$dir/probe_dynamic" nosteam

# 2. --steam: dynamic, every check through the fake client
"$bin" --steam "$dir/game/probe.exe" -o "$dir/probe_steam" -r "$rt" >"$dir/steam.relink.log" 2>&1 \
    || { cat "$dir/steam.relink.log"; fail "--steam relink"; }
file "$dir/probe_steam" | grep -q "dynamically linked" || fail "--steam did not link dynamically"
run steam "$dir/home" "$dir/probe_steam" steam
grep -q "steam ok" "$dir/steam.log" || fail "the --steam probe did not finish"

# the registry now names the client: a program without the bridge still cannot load it
run stale "$dir/home" "$dir/probe_static" nosteam

# 3. --steam with Steam not running (no pid file)
run notrunning "$dir/home3" "$dir/probe_steam" nosteam
grep -q "not running" "$dir/notrunning.log" || fail "Steam not running was not reported as such"

# --steam is refused where the game's DLL would not be embedded
"$bin" --steam --no-dlls "$dir/game/probe.exe" -o "$dir/probe_nodlls" -r "$rt" >/dev/null 2>&1 \
    && fail "--steam --no-dlls was accepted"

echo "steam_api: ok"
