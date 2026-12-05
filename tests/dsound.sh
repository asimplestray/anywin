#!/bin/bash
# DirectSound (dsound.dll): builds tests/dsound_probe.c with MinGW for x86-64 and for x86, relinks it and runs it
#   - x86-64, static ELF (no audio device: cursors and notifications still run, silently), imported by name
#   - x86-64, imported by ordinal (DirectSoundCreate8 is #11; an import library made from a .def has it that way)
#   - x86-64, dynamic ELF with the sound server unreachable (PULSE_SERVER at a socket that does not exist)
#   - x86-64, dynamic ELF with the sound server: the probe keeps a buffer playing and the script checks that the
#     server has the stream (skipped when there is no server)
#   - x86 (PE32, i386 ELF): static, by ordinal and by name; dynamic with no server (no 32-bit libpulse on a host
#     that only has the 64-bit one: the stream cannot open either way, which is the silent path)
# Every run must end with "done fails=0".
# Usage: tests/dsound.sh [build-dir]    exit 0 PASS, 77 SKIP (no MinGW), 1 FAIL, 2 setup error
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
bin=$build/anywin
work=$build/dsound
if [ ! -x "$bin" ] || [ ! -f "$build/libanywin.o" ]; then echo "dsound: run make first" >&2; exit 2; fi
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "dsound: SKIP (no x86_64-w64-mingw32-gcc)" >&2; exit 77; }
rm -rf "$work"
mkdir -p "$work"
fails=0
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fails=$((fails + 1)); }

# the import libraries that import DirectSoundCreate8 by ordinal 11 under the name DSOrd8
printf 'LIBRARY dsound.dll\nEXPORTS\nDSOrd8 @11 NONAME\n' >"$work/ord64.def"
printf 'LIBRARY dsound.dll\nEXPORTS\nDSOrd8@12 @11 NONAME\n' >"$work/ord32.def"
x86_64-w64-mingw32-dlltool -d "$work/ord64.def" -l "$work/libdsord64.a" || { echo "dsound: dlltool failed"; exit 2; }

x64=x86_64-w64-mingw32
x64_libs="-ldsound -ldxguid -lole32 -lwinmm -lm"
$x64-gcc -O1 -Wall -o "$work/p64.exe" "$root/tests/dsound_probe.c" $x64_libs || { echo "dsound: compile failed"; exit 1; }
$x64-gcc -O1 -Wall -DORD -o "$work/p64ord.exe" "$root/tests/dsound_probe.c" "$work/libdsord64.a" $x64_libs ||
    { echo "dsound: compile failed (ordinal)"; exit 1; }
# the ordinal probe really imports by ordinal
$x64-objdump -p "$work/p64ord.exe" | grep -A3 -i "DLL Name: dsound.dll" | grep -q '^\s*[0-9a-f]\+\s\+11\s' ||
    bad "the ordinal probe does not import DirectSoundCreate8 by ordinal"

# relink NAME EXE RUNTIME [flags]: no unimplemented import may be left
relink() {
    local name=$1 exe=$2 rt=$3
    shift 3
    "$bin" "$exe" -o "$work/$name" -r "$rt" "$@" >"$work/$name.relink.log" 2>&1 || { cat "$work/$name.relink.log"; return 1; }
    if grep -q "not implemented\|[1-9][0-9]* unimplemented" "$work/$name.relink.log"; then
        grep "not implemented\|unimplemented" "$work/$name.relink.log"
        return 1
    fi
}

# run NAME [env...] -- args: the probe must end with "done fails=0" and exit 0
run() {
    local name=$1
    shift
    local log=$work/$name.log
    (cd "$work" && timeout 90 env "$@") >"$log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ] || ! grep -q '^done fails=0$' "$log" || grep -q '^FAIL' "$log"; then
        bad "$name (exit $rc)"
        sed 's/^/      /' "$log" | tail -30
    else
        ok "$name ($(grep -c '^ok ' "$log") checks)"
    fi
}

# --- x86-64 -------------------------------------------------------------------------------------
if relink p64 "$work/p64.exe" "$build/libanywin.o"; then
    file "$work/p64" | grep -q "statically linked" && ok "x86-64 output is a static ELF" || bad "x86-64 output is not static"
    run p64 ./p64
else
    bad "x86-64 relink (by name)"
fi
relink p64ord "$work/p64ord.exe" "$build/libanywin.o" && run p64ord ./p64ord || bad "x86-64 relink (by ordinal)"
if relink p64dyn "$work/p64ord.exe" "$build/libanywin.o" --dynamic; then
    run p64dyn_no_server PULSE_SERVER=unix:/nonexistent/anywin-dsound-test ./p64dyn
    if command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1; then
        run p64dyn_server ./p64dyn
        # the stream is on the server while the probe holds a looping buffer
        log=$work/p64dyn_hold.log
        (cd "$work" && timeout 60 ./p64dyn hold) >"$log" 2>&1 &
        pid=$!
        for _ in $(seq 1 150); do grep -q '^playing' "$log" 2>/dev/null && break; kill -0 $pid 2>/dev/null || break; sleep 0.1; done
        sleep 0.5
        if pactl list sink-inputs 2>/dev/null | grep -q 'media.name = "DirectSound"'; then
            ok "the output stream is on the sound server"
        else
            bad "no DirectSound stream on the sound server"
        fi
        wait $pid
        grep -q '^done fails=0$' "$log" && ok "probe with the stream held" || bad "probe with the stream held"
    else
        echo "  skip the dynamic run with a sound server (no server)"
    fi
else
    bad "x86-64 relink (dynamic)"
fi

# --- x86 ----------------------------------------------------------------------------------------
if [ -f "$build/libanywin32.o" ] && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    x32=i686-w64-mingw32
    i686-w64-mingw32-dlltool -d "$work/ord32.def" -l "$work/libdsord32.a" || { echo "dsound: dlltool failed (x86)"; exit 2; }
    x32_libs="-ldsound -ldxguid -lole32 -lwinmm -lm"
    $x32-gcc -O1 -Wall -o "$work/p32.exe" "$root/tests/dsound_probe.c" $x32_libs || { echo "dsound: x86 compile failed"; exit 1; }
    $x32-gcc -O1 -Wall -DORD -o "$work/p32ord.exe" "$root/tests/dsound_probe.c" "$work/libdsord32.a" $x32_libs ||
        { echo "dsound: x86 compile failed (ordinal)"; exit 1; }
    relink p32 "$work/p32.exe" "$build/libanywin32.o" && run p32 ./p32 || bad "x86 relink (by name)"
    relink p32ord "$work/p32ord.exe" "$build/libanywin32.o" && run p32ord ./p32ord || bad "x86 relink (by ordinal)"
    if relink p32dyn "$work/p32ord.exe" "$build/libanywin32.o" --dynamic; then
        run p32dyn_no_server PULSE_SERVER=unix:/nonexistent/anywin-dsound-test ./p32dyn
    else
        echo "  skip the x86 dynamic run (no 32-bit libc.so to link against)"
    fi
else
    echo "  skip x86 (no libanywin32.o or no i686-w64-mingw32-gcc)"
fi

if [ $fails -ne 0 ]; then
    echo "dsound: FAILED ($fails)"
    exit 1
fi
echo "dsound: ok"
