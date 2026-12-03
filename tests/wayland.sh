#!/bin/bash
# Wayland backend test (runtime/wayland.c): window creation, painting, input translation, clipboard.
#
# Usage: tests/wayland.sh [work-dir]           (default: build/tests/wayland)
# Exit 0 = PASS, 77 = SKIP (no wayland-server / wayland-scanner), otherwise FAIL.
#
# The test runs tests/mock_wayland.c, a small scripted compositor, so nothing about the result
# depends on the developer's desktop: the compositor reports a fixed 1024x768 output, configures
# windows at a known size, injects exact pointer/keyboard events, and records what the client
# committed.  X11 and any real Wayland session are never touched.
#
# Each check covers one behaviour a plausible implementation gets wrong, and several are driven by a
# small purpose-built client (tests/wayland_pending.c, wayland_probe.c, wayland_screen.c,
# wayland_seat.c) against its own compositor: a paint that arrives with every buffer held, backend
# selection when the compositor is broken, a rotated output, and an old wl_seat without the v3
# release requests.  tests/old_wayland_shim.c reproduces a libwayland older than 1.23, where
# wl_display_set_max_buffer_size does not exist.
set -u
# A check may kill the compositor on purpose, and the mock may exit while the script still writes a
# command to the fifo.  Writing to a fifo whose reader is gone raises SIGPIPE, which would kill this
# script before it prints its summary.  Ignore it: the write simply fails.
trap '' PIPE
root=$(cd "$(dirname "$0")/.." && pwd)
# tests/run.sh hands over the build directory; a developer may hand over a scratch directory instead.
# `build` is where the toolchain is (anywin + libanywin.o), `work` is scratch space.  They are kept
# apart on purpose: this script builds a mingw .exe for the OpenGL check, and dropping a .exe into
# build/ would add it to tests/dll_regress.sh's corpus of sample programs.
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
if [ -f "$build/libanywin.o" ]; then
    work=$build/tests/wayland
else
    work=$build
    case $work in
        */tests/wayland|*/tests/wayland_stress) build=$(dirname "$(dirname "$work")") ;;
    esac
    [ -f "$build/libanywin.o" ] || build=$root/build
fi
mkdir -p "$work" || exit 1
CF="-O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers \
-fno-pie -mcmodel=large -fno-stack-protector -fcf-protection=none -fno-strict-aliasing \
-D_FILE_OFFSET_BITS=64 -I$root/runtime"

fails=0
skips=0
pass() { printf '%-40s PASS\n' "$1"; }
bad()  { printf '%-40s FAIL (%s)\n' "$1" "$2"; fails=$((fails + 1)); }
skip() { printf '%-40s SKIP (no %s)\n' "$1" "$2"; exit 77; }
# a check that cannot run here (a missing optional tool) without invalidating the rest of the suite
nskip() { printf '%-40s SKIP (%s)\n' "$1" "$2"; skips=$((skips + 1)); }

command -v wayland-scanner >/dev/null 2>&1 || skip wayland wayland-scanner
pkg-config --exists wayland-server 2>/dev/null || skip wayland wayland-server

# libwayland puts its socket in XDG_RUNTIME_DIR and both sides (compositor and client) look there, so
# a CI container, which has no session and therefore no XDG_RUNTIME_DIR, fails before the first
# window.  Use a private directory of our own instead of depending on the environment; the socket
# name in WAYLAND_DISPLAY is what actually connects them.
wrt="$work/runtime"
rm -rf "$wrt"
mkdir -p "$wrt" && chmod 700 "$wrt" || exit 1
export XDG_RUNTIME_DIR="$wrt"

# ---- 1. build the scripted compositor ----
proto_dirs="/usr/share/qt6/wayland/protocols /usr/share/wayland-protocols"
find_xml() { # find XML by basename
    for d in $proto_dirs; do
        f=$(find "$d" -name "$1" -print -quit 2>/dev/null)
        [ -n "$f" ] && { echo "$f"; return 0; }
    done
    return 1
}
xs_xml=$(find_xml xdg-shell.xml) || skip wayland "xdg-shell.xml"
cs_xml=$(find_xml cursor-shape-v1.xml) || skip wayland "cursor-shape-v1.xml"
tb_xml=$(find_xml tablet-unstable-v2.xml) || skip wayland "tablet-unstable-v2.xml"

# pointer-constraints is not installed by every distro (and Arch's wayland-protocols does not ship
# the unstable copies), so the XML is vendored in tests/protocols/ and used from there.  This keeps the
# ClipCursor checks running everywhere instead of skipping on the machines that need them most.
pc_xml="$root/tests/protocols/pointer-constraints-unstable-v1.xml"

wayland-scanner server-header "$xs_xml" "$work/xdg_shell_server.h" &&
    wayland-scanner private-code "$xs_xml" "$work/xdg_shell_server.c" &&
    wayland-scanner server-header "$cs_xml" "$work/cursor_shape_server.h" &&
    wayland-scanner private-code "$cs_xml" "$work/cursor_shape_server.c" &&
    wayland-scanner private-code "$tb_xml" "$work/tablet_server.c" &&
    wayland-scanner server-header "$pc_xml" "$work/pointer_constraints_server.h" &&
    wayland-scanner private-code "$pc_xml" "$work/pointer_constraints_server.c" ||
    { bad "generate server protocol" "see wayland-scanner output"; exit 1; }

if ! cc $CF -D_GNU_SOURCE -I"$work" -o "$work/mock_wayland" \
        "$root/tests/mock_wayland.c" "$work/xdg_shell_server.c" \
        "$work/cursor_shape_server.c" "$work/tablet_server.c" \
        "$work/pointer_constraints_server.c" \
        $(pkg-config --cflags --libs wayland-server xkbcommon) 2>"$work/mock_build.log"; then
    bad "build mock compositor" "see $work/mock_build.log"
    exit 1
fi
pass "build mock compositor"

# ---- 2. build the harness (the backend, no user32) ----
if ! cc $CF -o "$work/wayland_check" "$root/tests/wayland_check.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/check_build.log"; then
    bad "build backend harness" "see $work/check_build.log"
    exit 1
fi
# The Wayland backend must not need the wayland dev package: runtime/wayland-util.h and
# runtime/wayland-client.h are vendored, and -Iruntime wins over the system include path.  Verify no
# translation unit reaches for <wayland-client.h> or <wayland-util.h> from outside runtime/, and that
# the generated protocol code compiles with the vendored copies.
if grep -rn '#include <wayland-\(client\|util\|server\)\.h>' "$root/runtime/" "$root/tests/wayland_check.c" \
        >"$work/inc_scan.log" 2>&1; then
    bad "vendored wayland headers" "system header included: $(head -1 "$work/inc_scan.log")"
elif ! cc $CF -E -o /dev/null "$root/runtime/wl_proto.c" 2>"$work/inc_build.log"; then
    bad "vendored wayland headers" "see $work/inc_build.log"
else
    pass "vendored wayland headers"
fi

# start_private_compositor FIFO OUT LOG: run a fresh mock compositor for one check and set
# PRIVATE_PID / PRIVATE_SOCK.  The shared compositor has served a full client lifecycle by the time the
# last checks run, and it stops reading its stdin once a client disconnects, so anything that needs an
# undisturbed compositor (or one it is going to kill) gets its own.
PRIVATE_PID=""
PRIVATE_SOCK=""
PRIVATE_FIFO=""
start_private_compositor() {
    local fifo=$1 out=$2 log=$3
    PRIVATE_PID=""
    PRIVATE_SOCK=""
    PRIVATE_FIFO=$fifo
    rm -f "$fifo" "$out"
    mkfifo "$fifo" || return 1
    "$work/mock_wayland" <"$fifo" >"$out" 2>"$log" &
    PRIVATE_PID=$!
    exec 8>"$fifo"
    local s=""
    for _ in $(seq 1 50); do
        s=$(head -1 "$out" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
        [ -n "$s" ] && break
        sleep 0.1
    done
    PRIVATE_SOCK=$s
    [ -n "$s" ] || return 1
    return 0
}

# stop_private_compositor: tear the one above down without ever blocking (see cleanup()).
stop_private_compositor() {
    echo quit >&8 2>/dev/null || true
    exec 8>&- 2>/dev/null || true
    if [ -n "$PRIVATE_PID" ]; then
        for _ in $(seq 1 20); do
            kill -0 "$PRIVATE_PID" 2>/dev/null || break
            sleep 0.05
        done
        kill -9 "$PRIVATE_PID" 2>/dev/null
        wait "$PRIVATE_PID" 2>/dev/null
    fi
    [ -n "$PRIVATE_FIFO" ] && rm -f "$PRIVATE_FIFO"
    PRIVATE_PID=""
    PRIVATE_SOCK=""
}

# ---- 3. start the compositor and drive the client ----
rm -f "$work/in" "$work/out"
mkfifo "$work/in" || exit 1
"$work/mock_wayland" <"$work/in" >"$work/out" 2>"$work/mock_err.log" &
mock_pid=$!
exec 9>"$work/in"

cleanup() {
    # The mock compositor stops reading its stdin once the last client disconnects (its dispatch loop
    # keeps returning without reaching the fd source), so "quit" may never be handled.  Ask politely,
    # give it a moment, then kill it: this is a test fixture, and the suite must never hang.
    echo quit >&9 2>/dev/null || true
    exec 9>&- 2>/dev/null
    for _ in $(seq 1 20); do
        kill -0 $mock_pid 2>/dev/null || break
        sleep 0.05
    done
    kill -9 $mock_pid 2>/dev/null
    wait $mock_pid 2>/dev/null
    rm -f "$work/in"
}
trap cleanup EXIT

# wait for the compositor's socket line
for _ in $(seq 1 50); do
    [ -s "$work/out" ] && break
    sleep 0.1
done
sock=$(head -1 "$work/out" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
[ -n "${sock:-}" ] || { bad "compositor startup" "no SOCKET line"; exit 1; }
pass "compositor startup"

# mock_reply CMD: send a command and return the compositor's reply to it.  The compositor answers
# every command with exactly one line, so wait until one more line has arrived than before: reading
# whatever happened to be last is racy (and was, before this wait was real).
#
# Some commands in this script are sent for their side effect only and their "OK" is never read, so the
# output file usually has unread replies at the end.  Wait for the file to stop growing first, otherwise
# the "new" line read here is a stale reply and every later query is off by one.
mock_reply() {
    local before after last prev
    prev=-1
    for _ in $(seq 1 40); do
        before=$(grep -c . "$work/out" 2>/dev/null || echo 0)
        [ "$before" = "$prev" ] && break
        prev=$before
        sleep 0.05
    done
    printf '%s\n' "$1" >&9
    for _ in $(seq 1 100); do
        after=$(grep -c . "$work/out" 2>/dev/null || echo 0)
        [ "$after" -gt "$before" ] && break
        sleep 0.05
    done
    tail -1 "$work/out"
}

WAYLAND_DISPLAY=$sock ANYWIN_BACKEND=wayland "$work/wayland_check" 20000 \
    >"$work/client.log" 2>"$work/client_err.log" &
client_pid=$!

# wait for READY (the window is configured and painted)
ready=""
for _ in $(seq 1 100); do
    ready=$(grep -m1 '^READY' "$work/client.log" 2>/dev/null)
    [ -n "$ready" ] && break
    sleep 0.1
done
if [ -z "$ready" ]; then
    bad "window up" "no READY line; see $work/client.log $work/client_err.log"
    kill $client_pid 2>/dev/null
    exit 1
fi
pass "window up"

# the backend must have picked Wayland, not fallen back to X11
if grep -qx 'BACKEND wayland' "$work/client.log"; then
    pass "backend is wayland"
else
    bad "backend is wayland" "$(grep -m1 '^BACKEND' "$work/client.log")"
fi

# ---- 4. scripted input ----
printf 'kbd-enter\n' >&9
printf 'pointer ENTER 40 50\n' >&9
printf 'pointer BUTTON 1 press\n' >&9
printf 'pointer BUTTON 1 release\n' >&9
printf 'pointer WHEEL -15\n' >&9
# Auto-repeat: tell the client 20 keys/s after 100 ms, then hold KEY_A for about a second.  A Wayland
# compositor never repeats a key itself, so the backend has to synthesize the repeats.
printf 'repeat-info 20 100\n' >&9
sleep 0.2
printf 'key 30 press\n' >&9     # KEY_A
sleep 1.0
printf 'key 30 release\n' >&9
printf 'key 1 press\n' >&9      # KEY_ESC
printf 'key 1 release\n' >&9
sleep 0.8

log="$work/client.log"
# --- events the harness reported ---
if grep -q '^EV KEYDOWN vk=0x41 scan=0x1e text=\[a\]' "$log"; then
    pass "key A: vk/scan/text"
else
    bad "key A: vk/scan/text" "$(grep -m1 'KEYDOWN' "$log" | head -c 120)"
fi
if grep -q '^EV KEYDOWN vk=0x1b scan=0x1 ' "$log"; then
    pass "key Escape: vk/scan"
else
    bad "key Escape: vk/scan" "$(grep 'vk=0x1b' "$log" | head -1)"
fi
if grep -q '^EV BUTTONDOWN button=1 ' "$log"; then
    pass "pointer button down"
else
    bad "pointer button down" "no BUTTONDOWN"
fi
# client coords are relative to the window, root coords add the window position the client asked for
# (60,60): a popup placed at root-relative coordinates depends on this being right
if grep -q '^EV BUTTONDOWN button=1 .*x=40 y=50 root=100,110' "$log"; then
    pass "pointer button coords"
else
    bad "pointer button coords" "$(grep -m1 'BUTTONDOWN' "$log")"
fi
if grep -q '^EV WHEEL delta=120 horizontal=0' "$log"; then
    pass "wheel up = +120"
else
    bad "wheel up = +120" "$(grep -m1 'WHEEL' "$log")"
fi

# ---- a second keyboard layout must produce its own characters ----
# xkb_state_update_mask() takes three modifier masks and then *three layout indices*.  A declaration
# with five arguments passes the active group in the slot that really holds depressed_layout, so the
# layout never changes and every key types as the first layout.  The mock's keymap has us,ru, where
# KEY_A is "a" in group 0 and a Cyrillic letter in group 1: only a correct call makes them differ.
printf 'mods 0 0 0 1\n' >&9
sleep 0.2
printf 'key 30 press\n' >&9
printf 'key 30 release\n' >&9
sleep 0.5
# the *last* KEY_A is the one typed after the group switch (the earlier ones were group 0)
ru=$(grep '^EV KEYDOWN vk=0x41 ' "$log" | tail -1 | sed -n 's/.*text=\[\(.*\)\].*/\1/p')
# The group-1 character depends on the keymap xkbcommon built from this machine's rules, so the check
# is that it is not the group-0 "a" (and not empty), which is what a wrong call produces.
printf 'mods 0 0 0 0\n' >&9
sleep 0.2
if [ -n "${ru:-}" ] && [ "$ru" != "a" ]; then
    pass "second layout types its own character"
else
    bad "second layout types its own character" "group 1 still types '$ru'"
fi

# --- what the compositor saw ---
title=$(mock_reply title)
[ "$title" = "anywin wayland test" ] && pass "toplevel title reached compositor" ||
    bad "toplevel title reached compositor" "got '$title'"

buf=$(mock_reply buffer)
case "$buf" in
    OK\ 300\ 200\ *)
        pass "committed buffer is the window size"
        ;;
    *)
        bad "committed buffer is the window size" "got '$buf'"
        ;;
    esac

# The pixels the harness drew must be in the buffer the compositor received, not a blank one.
# The harness paints a deterministic gradient with two squares; recompute the checksum here from the
# same formula so the two independent implementations have to agree.
sum=$(mock_reply buffer | awk '{print $4}')
if python3 -I - "$sum" <<'PY'
import sys
# The harness paints:
#   px[y*SW+x] = (x&0xff)<<16 | (y&0xff)<<8 | 0x80
# with a green square at [10,30)^2 and a red one at [110,130)^2, then the backend copies the window
# area (300x200) into the shm buffer.  The compositor hashes that buffer with sum = sum*31 + pixel.
got = sys.argv[1].lower()
W, H = 300, 200
s = 0
for y in range(H):
    for x in range(W):
        if 10 <= x < 30 and 10 <= y < 30:
            p = 0x0000FF00
        elif 110 <= x < 130 and 110 <= y < 130:
            p = 0x00FF0000
        else:
            p = ((x & 0xFF) << 16) | ((y & 0xFF) << 8) | 0x80
        s = (s * 31 + p) & 0xFFFFFFFF
sys.exit(0 if "%08x" % s == got else 1)
PY
then pass "committed pixels are the painted ones"
else bad "committed pixels are the painted ones" "checksum $sum"; fi

# A partial repaint (the only thing user32 asks for: aw_flush_all passes &surf->dirty) must still
# leave the whole window painted.  A wl_surface shows exactly the buffer that was attached, so filling
# only the dirty rectangle blanks everything else.  The compositor checksums the bottom-right quarter,
# which the dirty rectangle (20,20-60,50) never reaches; it must equal the painted gradient there.
pcorner=$(mock_reply buffer | awk '{print $5}')
if python3 -I - "$pcorner" <<'PYEOF'
import sys
got = sys.argv[1].lower()
W, H = 300, 200
s = 0
for y in range(H // 2, H):
    for x in range(W // 2, W):
        p = ((x & 0xFF) << 16) | ((y & 0xFF) << 8) | 0x80
        s = (s * 31 + p) & 0xFFFFFFFF
sys.exit(0 if "%08x" % s == got else 1)
PYEOF
then pass "partial repaint keeps the whole window painted"
else bad "partial repaint keeps the whole window painted" "corner checksum $pcorner"; fi

# the compositor can resize the window; the backend must follow and report the new size
printf 'resize 320 240\n' >&9
sleep 0.8
if grep -q '^EV CONFIGURE .* w=320 h=240' "$log"; then
    pass "follows a compositor resize"
else
    bad "follows a compositor resize" "$(grep '^EV CONFIGURE' "$log" | tail -1)"
fi

# after the resize the client repaints (as user32 does on WM_SIZE) and must commit a buffer of the new
# size, not the stale 300x200 one
sleep 0.5
rsz=$(mock_reply buffer)
case "$rsz" in
    OK\ 320\ 240\ *) pass "resized buffer committed at new size" ;;
    *)                 bad "resized buffer committed at new size" "got '$rsz'" ;;
esac

# the named cursor shape must reach the compositor.  The harness switches to IDC_HAND (32649) right
# after painting; that maps to WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER, protocol value 4.  Query it
# while the client is still running: after close, its queued requests race the compositor's shutdown.
shape=$(mock_reply cursor)
case "$shape" in
    "OK 4") pass "cursor shape reaches compositor" ;;
    *)      bad "cursor shape reaches compositor" "got '$shape'" ;;
esac

# a close request must turn into a PEV_CLOSE (WM_CLOSE for user32)
printf 'close\n' >&9
sleep 0.6
if grep -q '^EV CLOSE' "$log"; then
    pass "compositor close -> WM_CLOSE"
else
    bad "compositor close -> WM_CLOSE" "no CLOSE event"
fi

# The harness then creates a popup: wait until it exists, then dismiss it from the compositor side.
# popup_done must become a close for the popup window (what closes a menu).  Without the popup listener
# the client would already be dead here instead of printing POPUP_READY.
popup_ready=""
for _ in $(seq 1 60); do
    popup_ready=$(grep -m1 '^POPUP_READY' "$log" 2>/dev/null)
    [ -n "$popup_ready" ] && break
    sleep 0.1
done
if [ -z "$popup_ready" ]; then
    bad "popup dismissal -> close" "client never reached a live popup"
else
    mock_reply popup-configure >/dev/null
    sleep 0.2
    # Ask for the buffer statistics now, while the client is still inside its popup wait.  The
    # compositor stops processing commands once the last client disconnects (libwayland leaves the dead
    # socket readable), so anything queried after the client exits is never answered.
    mock_reply bufstats >/dev/null
    stats=$(grep -m1 '^BUFSTATS' "$work/out" 2>/dev/null)
    # plat_window_set_frame must reach the compositor: xdg_toplevel.set_fullscreen/unset_fullscreen is
    # how a Wayland client asks for fullscreen, and user32 calls this for a fullscreen window and the
    # frameless-window path.  The harness asked for fullscreen and then back, so both must have arrived.
    mock_reply frame >/dev/null
    frame=$(grep -m1 '^FRAME' "$work/out" 2>/dev/null)
    mock_reply popup-done >/dev/null
    sleep 0.8
fi

case "${frame:-}" in
    *'set=1'*'unset=1'*) pass "fullscreen reaches compositor" ;;
    *) bad "fullscreen reaches compositor" "compositor saw: ${frame:-no reply}" ;;
esac

# ---- 4b. remap, ownerless dialog, clipboard ownership ----
# The harness printed REMAP_READY after hiding and showing a window again.  A newly unmapped surface
# must repeat the initial commit + configure before a buffer goes on it; the mock records a buffer
# attached with no configure after an unmap, which must be 0.
remap_ready=""
for _ in $(seq 1 100); do
    remap_ready=$(grep -m1 '^REMAP_READY' "$log" 2>/dev/null)
    [ -n "$remap_ready" ] && break
    sleep 0.1
done
if [ -z "$remap_ready" ]; then
    bad "remap repeats the handshake" "client never reached the remap case"
else
    sleep 0.4
    mock_reply surfaces >/dev/null
    surf=$(grep '^SURFACES' "$work/out" 2>/dev/null | tail -1)
    rounds=$(echo "$surf" | awk '{print $3}')
    early=$(echo "$surf" | awk '{print $4}')
    if [ "${early:-1}" -ne 0 ]; then
        bad "remap repeats the handshake" "buffer attached with no configure after unmap ($surf)"
    elif [ "${rounds:-0}" -lt 2 ]; then
        bad "remap repeats the handshake" "only ${rounds:-0} handshake round(s): $surf"
    else
        pass "remap repeats the handshake"
    fi
fi

# An ownerless dialog must not be parented to an unrelated window.  The harness creates one while a
# single other window exists, destroys that window, then asks the dialog for its position: with a
# dangling parent that walks freed memory (a use-after-free under tests/wayland_asan.sh).
dlg_ready=""
for _ in $(seq 1 100); do
    dlg_ready=$(grep -m1 '^ORPHAN_DIALOG_READY' "$log" 2>/dev/null)
    [ -n "$dlg_ready" ] && break
    sleep 0.1
done
if [ -z "$dlg_ready" ]; then
    bad "ownerless dialog has no parent" "client never reached the dialog case"
else
    dpos=""
    for _ in $(seq 1 60); do
        dpos=$(grep -m1 '^DIALOG_POS' "$log" 2>/dev/null)
        [ -n "$dpos" ] && break
        sleep 0.1
    done
    # The dialog was asked for at (20,20) and has no owner, so its position is its own: a parented
    # dialog would have added the destroyed window's (10,10) and reported 30,30.
    case "$dpos" in
        'DIALOG_POS 20 20') pass "ownerless dialog has no parent" ;;
        '')                 bad "ownerless dialog has no parent" "no DIALOG_POS line" ;;
        *)                  bad "ownerless dialog has no parent" "got '$dpos', expected 'DIALOG_POS 20 20'" ;;
    esac
fi

# Two copies in a row must use two wl_data_source objects: the protocol forbids reusing one for a
# second set_selection, and the mock fails the connection with used_source if it happens.  So reaching
# CLIP_TWICE at all is the proof; the source count is the extra evidence.
clip_ready=""
for _ in $(seq 1 100); do
    clip_ready=$(grep -m1 '^CLIP_TWICE' "$log" 2>/dev/null)
    [ -n "$clip_ready" ] && break
    sleep 0.1
done
if [ -z "$clip_ready" ]; then
    bad "each copy uses a fresh data source" "client never reached the clipboard case"
else
    mock_reply sources >/dev/null
    srcs=$(grep '^SOURCES' "$work/out" 2>/dev/null | tail -1)
    ns=$(echo "$srcs" | awk '{print $2}')
    nsel=$(echo "$srcs" | awk '{print $3}')
    if [ "${ns:-0}" -lt 2 ]; then
        bad "each copy uses a fresh data source" "only ${ns:-0} source(s) for ${nsel:-0} selections: $srcs"
    else
        pass "each copy uses a fresh data source"
    fi
    case "$clip_ready" in
        'CLIP_TWICE [second copy]') pass "last copy wins" ;;
        *) bad "last copy wins" "got '$clip_ready'" ;;
    esac
fi

# Somebody else takes the clipboard: our source is cancelled, and a paste must return *their* text,
# not the text we used to own (the stale-selection bug).  The mock's offer advertises text/html first,
# so a backend that keeps one mime type globally asks for the wrong one and gets nothing.
fready=""
for _ in $(seq 1 100); do
    fready=$(grep -m1 '^CLIP_FOREIGN_READY' "$log" 2>/dev/null)
    [ -n "$fready" ] && break
    sleep 0.1
done
if [ -z "$fready" ]; then
    bad "foreign selection is pasted" "client never reached the foreign-selection case"
else
    mock_reply foreign >/dev/null
    foreign=""
    for _ in $(seq 1 100); do
        foreign=$(grep -m1 '^CLIP_FOREIGN ' "$log" 2>/dev/null)
        [ -n "$foreign" ] && break
        sleep 0.1
    done
    case "$foreign" in
        'CLIP_FOREIGN [foreign clipboard text]') pass "foreign selection is pasted" ;;
        *) bad "foreign selection is pasted" "got '$foreign'" ;;
    esac
    mock_reply sources >/dev/null
    srcs=$(grep '^SOURCES' "$work/out" 2>/dev/null | tail -1)
    html=$(echo "$srcs" | awk '{print $5}')
    if [ "${html:-1}" -ne 0 ]; then
        bad "asks for a type the owner offered" "asked for text/html: $srcs"
    else
        pass "asks for a type the owner offered"
    fi
fi

# ---- 4b2. a receiver that stops reading must not freeze the client ----
# wl_data_source.send is delivered inside display dispatch, i.e. while the backend holds its event-pump
# lock.  A blocking write to a peer that never drains its pipe fills the pipe buffer and waits for ever,
# so the window stops answering -- no input, no repaint, no way to quit.  The harness puts far more text
# on the selection than a pipe can hold and the compositor asks for it without reading.
#
# The evidence is a fact the compositor can see: it keeps a dup of the write end, which shares its open
# file description with the client's fd, so the O_NONBLOCK the backend sets is observable there.  A
# backend that skips it is caught whether or not the timing happens to hide the hang.
pr=""
for _ in $(seq 1 100); do
    pr=$(grep -m1 '^PASTE_READY' "$log" 2>/dev/null)
    [ -n "$pr" ] && break
    sleep 0.1
done
if [ -z "$pr" ]; then
    bad "paste transfer is non-blocking" "client never reached the paste case"
else
    printf 'paste\n' >&9
    drained=$(mock_reply paste-drain)
    got=$(echo "$drained" | awk '{print $2}')
    closed=$(echo "$drained" | awk '{print $3}')
    blocking=$(echo "$drained" | awk '{print $4}')
    case "${blocking:-1}" in
        0) pass "paste transfer is non-blocking" ;;
        *) bad "paste transfer is non-blocking" \
               "the fd was left in blocking mode: a stalled receiver would wedge dispatch" ;;
    esac
    # closed=1 means the client returned from the send and closed its end.  With a blocking write it
    # never returns, so this also covers the hang itself.
    if [ "${closed:-0}" -eq 1 ] && [ "${got:-0}" -gt 0 ]; then
        pass "selection text reaches the receiver"
    else
        bad "selection text reaches the receiver" \
            "arrived ${got:-0} byte(s), closed=${closed:-?} (a blocker would show closed=0)"
    fi
fi

# ---- 4g. ClipCursor becomes confine_pointer on the right window ----
# ClipCursor is how a fullscreen game keeps the cursor inside its window; there is no such request in
# Wayland, and the closest thing is zwp_pointer_constraints_v1.  It has two flavours and only one is
# usable here: lock_pointer stops wl_pointer.motion, and this backend has no wp_relative_pointer to read
# the movement from, so a locked pointer reports nothing.  confine_pointer keeps motion flowing inside a
# region, so that is what the backend must ask for -- on the surface of the window the caller named.
# The request also has to follow the caller to a second window, and a oneshot confinement the compositor
# drops has to be destroyed (it can never be reactivated, so keeping it would report success forever
# while the pointer is free).
#
# The compositor's counts are cumulative and monotonic, so the checks below do not race the client as it
# moves on to its next case: "<confines> <locks> <destroys> <bad targets> <confined events> <good
# targets> <object alive>".
con_field() { grep '^CONSTRAINT' "$work/out" 2>/dev/null | tail -1 | awk -v k="$1" '{print $k}'; }
cf=""
for _ in $(seq 1 100); do
    cf=$(grep -m1 '^CONFINE ' "$log" 2>/dev/null)
    [ -n "$cf" ] && break
    sleep 0.1
done
case "$cf" in
    'CONFINE 1') ;;
    'CONFINE 0')
        bad "confine uses confine_pointer" "backend reported no confinement while the compositor offers one" ;;
    *)
        bad "confine uses confine_pointer" "client never reached the confinement case ('${cf:-nothing}')"
        cf=""
        ;;
esac
if [ -n "$cf" ]; then
    mock_reply constraint >/dev/null
    nconf=$(con_field 2); nlock=$(con_field 3); surfbad=$(con_field 5)
    confev=$(con_field 6); nok=$(con_field 7)
    if [ "${nlock:-1}" -ne 0 ]; then
        bad "confine uses confine_pointer" "backend sent lock_pointer ${nlock} time(s)"
    elif [ "${nconf:-0}" -lt 1 ]; then
        bad "confine uses confine_pointer" "no confine_pointer request at all"
    elif [ "${surfbad:-1}" -ne 0 ]; then
        bad "confine uses confine_pointer" \
            "a request named a surface with no window role, or another client's pointer"
    else
        pass "confine uses confine_pointer"
    fi
    # A second window must move the confinement: a new request, and the old object released.  Asking
    # for a new window while one is confined and reporting success for the old one is the bug this
    # catches.  Wait for the client's marker so both requests have happened.
    moved=""
    for _ in $(seq 1 100); do
        moved=$(grep -m1 '^CONFINE_MOVED' "$log" 2>/dev/null)
        [ -n "$moved" ] && break
        sleep 0.1
    done
    mock_reply constraint >/dev/null
    nok2=$(con_field 7); ndst2=$(con_field 4); surfbad2=$(con_field 5)
    case "$moved" in
        'CONFINE_MOVED 1')
            if [ "${nok2:-0}" -lt 2 ] || [ "${ndst2:-0}" -lt 1 ] || [ "${surfbad2:-1}" -ne 0 ]; then
                bad "confinement follows the window" \
                    "expected a second good request and the first object destroyed (good=$nok2 destroyed=$ndst2 bad=$surfbad2)"
            else
                pass "confinement follows the window"
            fi ;;
        *) bad "confinement follows the window" "second request refused ('${moved:-nothing}')" ;;
    esac

    # The compositor activating the confinement must not crash the client: libwayland calls a listener
    # slot unconditionally, so a NULL one is a crash rather than a silent no-op.  The event was sent
    # with each request; the client having gone on to request a second confinement is what proves it
    # survived them (checking "is the process alive" here would race its exit at the end of the run).
    if [ "${confev:-0}" -ge 1 ] && [ "$moved" = 'CONFINE_MOVED 1' ]; then
        pass "confinement activation is handled"
    else
        bad "confinement activation is handled" \
            "confined events=$confev, client continued='${moved:-no}'"
    fi

    # A oneshot confinement the compositor drops must be destroyed and re-requested: keeping the
    # defunct proxy would report success for ever while the pointer is in fact free.
    drop=""
    for _ in $(seq 1 120); do
        drop=$(grep -m1 '^CONFINE_DROP_READY' "$log" 2>/dev/null)
        [ -n "$drop" ] && break
        sleep 0.1
    done
    if [ -z "$drop" ]; then
        bad "dropped confinement is re-requested" "client never reached the drop case"
    else
        printf 'unconfine\n' >&9
        again=""
        for _ in $(seq 1 120); do
            again=$(grep -m1 '^CONFINE_AGAIN' "$log" 2>/dev/null)
            [ -n "$again" ] && break
            sleep 0.1
        done
        mock_reply constraint >/dev/null
        nok3=$(con_field 7); ndst3=$(con_field 4)
        case "$again" in
            'CONFINE_AGAIN 1')
                if [ "${nok3:-0}" -lt 3 ] || [ "${ndst3:-0}" -lt 2 ]; then
                    bad "dropped confinement is re-requested" \
                        "no fresh request after unconfined (good=$nok3 destroyed=$ndst3)"
                else
                    pass "dropped confinement is re-requested"
                fi ;;
            *) bad "dropped confinement is re-requested" "got '${again:-nothing}'" ;;
        esac
    fi
fi

# ---- 4gl. OpenGL on a Wayland window is refused, not aimed at a bogus X id ----
# A GLX drawable is an X child window of an X parent, so the Win32 GL side hands Xlib `aw_win.xwin`.
# On Wayland that field is an opaque surface index (1, 2, ...), not an X id: XCreateWindow() would
# address whichever X resource owns that number, so a program asking for OpenGL on a Wayland session
# could draw into an unrelated window.  The GL path must refuse instead, the way plat_child_create()
# refuses Vulkan on Wayland; a program that needs GL runs with ANYWIN_BACKEND=x11.
#
# The probe is a normal Win32 program built with mingw and relinked by anywin, so it exercises the real
# entry points -- GetDC, ChoosePixelFormat, SetPixelFormat, wglCreateContext, wglMakeCurrent,
# SwapBuffers -- and reports what a program actually gets.
if ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
    nskip "OpenGL refused on a Wayland window" "no mingw to build the probe"
elif ! x86_64-w64-mingw32-gcc -O1 -Wall -o "$work/wayland_gl.exe" "$root/tests/wayland_gl.c" \
        -lopengl32 -lgdi32 -luser32 2>"$work/gl_cc.log"; then
    bad "OpenGL refused on a Wayland window" "probe did not compile: see $work/gl_cc.log"
elif ! ANYWIN_LDFLAGS=-Wl,--unresolved-symbols=ignore-all "$build/anywin" "$work/wayland_gl.exe" \
        -o "$work/wayland_gl" -r "$build/libanywin.o" >"$work/gl_relink.log" 2>&1; then
    bad "OpenGL refused on a Wayland window" "relink failed: see $work/gl_relink.log"
else
    start_private_compositor "$work/gin" "$work/gout" "$work/gl_mock.log"
    gsock=$PRIVATE_SOCK
    if [ -z "$gsock" ]; then
        bad "OpenGL refused on a Wayland window" "compositor did not start"
    else
        glout=$(WAYLAND_DISPLAY=$gsock ANYWIN_BACKEND=wayland timeout 60 "$work/wayland_gl" 2>"$work/gl_err.log" || true)
        case "$glout" in
            *GL_REFUSED_OK*) pass "OpenGL refused on a Wayland window" ;;
            *GL_REFUSED_FAIL*)
                bad "OpenGL refused on a Wayland window" \
                    "$(printf '%s\n' "$glout" | grep -m1 '^GLREF FAIL' || echo 'probe reported failure')" ;;
            *) bad "OpenGL refused on a Wayland window" \
                   "no result ('$(printf '%s' "$glout" | tail -1)'; see $work/gl_err.log)" ;;
        esac
    fi
    stop_private_compositor
fi

# ---- 4c. a broken Wayland setup must fall back to X11 ----
# A compositor that accepts the socket but has no xdg_wm_base cannot map a window.  Choosing it and
# then failing to start leaves the program dead with a working X server right there, so the probe has
# to reject it and let plat.c pick X11.  WAYLAND_DISPLAY is set and no ANYWIN_BACKEND is given, which
# is exactly the "session says Wayland but it is broken" case.
if ! cc $CF -o "$work/wayland_probe" "$root/tests/wayland_probe.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/probe_build.log"; then
    bad "broken compositor falls back to X11" "build failed: see $work/probe_build.log"
else
    start_private_compositor "$work/pin" "$work/pout" "$work/probe_mock.log"
    psock=$PRIVATE_SOCK
    if [ -z "$psock" ]; then
        bad "broken compositor falls back to X11" "second compositor did not start"
    else
        # restart that compositor with no xdg_wm_base; it still answers on the same socket name
        stop_private_compositor
        rm -f "$work/pin" "$work/pout"
        mkfifo "$work/pin"
        ANYWIN_MOCK_NO_WM_BASE=1 "$work/mock_wayland" <"$work/pin" >"$work/pout" \
            2>"$work/probe_mock.log" &
        PRIVATE_PID=$!
        exec 8>"$work/pin"
        psock=""
        for _ in $(seq 1 50); do
            psock=$(head -1 "$work/pout" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
            [ -n "$psock" ] && break
            sleep 0.1
        done
        if [ -z "$psock" ]; then
            bad "broken compositor falls back to X11" "compositor without xdg_wm_base did not start"
        else
            # DISPLAY points at nothing: the point is which backend was chosen, not whether X works
            chosen=$(WAYLAND_DISPLAY=$psock DISPLAY=:99 timeout 60 "$work/wayland_probe" 2>"$work/probe_err.log" || true)
            case "$chosen" in
                *x11*) pass "broken compositor falls back to X11" ;;
                *)     bad "broken compositor falls back to X11" "chose '$chosen'" ;;
            esac
        fi
        stop_private_compositor
    fi
fi

# ---- 4d. a rotated output must not transpose the desktop ----
# A compositor reports the hardware mode and the transform separately: 1024x768 rotated 90 degrees is
# presented as 768x1024.  A backend that ignores the transform (the old code did -- it cast it to
# void) reports the desktop as 1024x768, which is what a monitor in portrait mode then gets wrong.
if ! cc $CF -o "$work/wayland_screen" "$root/tests/wayland_screen.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/screen_build.log"; then
    bad "rotated output reports the logical size" "build failed: see $work/screen_build.log"
else
    rm -f "$work/rin" "$work/rout"
    mkfifo "$work/rin"
    ANYWIN_MOCK_TRANSFORM=1 "$work/mock_wayland" <"$work/rin" >"$work/rout" 2>"$work/rot_mock.log" &
    PRIVATE_PID=$!
    PRIVATE_FIFO="$work/rin"
    exec 8>"$work/rin"
    rsock=""
    for _ in $(seq 1 50); do
        rsock=$(head -1 "$work/rout" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
        [ -n "$rsock" ] && break
        sleep 0.1
    done
    if [ -z "$rsock" ]; then
        bad "rotated output reports the logical size" "rotated compositor did not start"
    else
        sz=$(WAYLAND_DISPLAY=$rsock ANYWIN_BACKEND=wayland timeout 60 "$work/wayland_screen" 2>"$work/screen_err.log" || true)
        if [ "$sz" = "SCREEN 768 1024" ]; then
            pass "rotated output reports the logical size"
        else
            bad "rotated output reports the logical size" "got '$sz', expected 'SCREEN 768 1024'"
        fi
    fi
    stop_private_compositor
fi

# ---- 4b3. a libwayland without wl_display_set_max_buffer_size still works ----
# That function was added in libwayland 1.23.  A host with 1.22 (Ubuntu 24.04, for one) has a working
# client library, so the symbol has to be optional: a backend that requires it refuses to start on those
# machines, and every Wayland program silently drops back to X11.  tests/old_wayland_shim.c forwards all
# the entry points to the real library except that one, which is then genuinely missing.
olshimdir="$work/oldlib"
rm -rf "$olshimdir" && mkdir -p "$olshimdir"
reallib=$(ldconfig -p 2>/dev/null | awk '/libwayland-client\.so\.0 /{print $NF; exit}')
if ! cc $CF -shared -fPIC -Wl,-soname,libwayland-client.so.0 -o "$olshimdir/libwayland-client.so.0" \
        "$root/tests/old_wayland_shim.c" -ldl 2>"$work/oldshim_build.log"; then
    bad "old libwayland (no set_max_buffer_size)" "shim build failed: see $work/oldshim_build.log"
elif [ -z "${reallib:-}" ]; then
    bad "old libwayland (no set_max_buffer_size)" "no libwayland-client.so.0 to forward to"
else
    # the shim must really be missing the symbol, or the check would prove nothing
    if nm -D "$olshimdir/libwayland-client.so.0" 2>/dev/null | grep -q ' T wl_display_set_max_buffer_size'; then
        bad "old libwayland (no set_max_buffer_size)" "the shim still defines the symbol"
    else
        rm -f "$work/olin" "$work/olout"
        mkfifo "$work/olin"
        "$work/mock_wayland" <"$work/olin" >"$work/olout" 2>"$work/ol_mock.log" &
        PRIVATE_PID=$!
        PRIVATE_FIFO="$work/olin"
        exec 8>"$work/olin"
        olsock=""
        for _ in $(seq 1 50); do
            olsock=$(head -1 "$work/olout" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
            [ -n "$olsock" ] && break
            sleep 0.1
        done
        if [ -z "$olsock" ]; then
            bad "old libwayland (no set_max_buffer_size)" "compositor did not start"
        else
            # screen size comes from the compositor, so a working answer proves the round trips ran
            sz_old=$(LD_LIBRARY_PATH="$olshimdir" ANYWIN_REAL_LIBWAYLAND="$reallib" \
                     WAYLAND_DISPLAY=$olsock ANYWIN_BACKEND=wayland timeout 60 \
                     "$work/wayland_screen" 2>"$work/oldlib_err.log" || true)
            if [ "$sz_old" = "SCREEN 1024 768" ]; then
                pass "old libwayland (no set_max_buffer_size)"
            else
                bad "old libwayland (no set_max_buffer_size)" \
                    "backend did not come up with the optional symbol missing: '${sz_old:-no output}'"
            fi
        fi
        stop_private_compositor
    fi
fi

# ---- 4e. a paint while every buffer is held must still arrive ----
# aw_flush_all() clears the dirty region as soon as plat_put() returns, so a backend that drops the
# frame because all its shm buffers are busy leaves the window showing the previous one for good.  The
# compositor starts in "hold" mode (ANYWIN_MOCK_HOLD=1), so from the first frame nothing is released
# and the pool fills up; the harness then paints ten white frames and the compositor is told to
# release.  The frame that reaches it must be white, which is only possible if the backend kept the
# frame it could not submit.
if ! cc $CF -o "$work/wayland_pending" "$root/tests/wayland_pending.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/pending_build.log"; then
    bad "paint survives a full buffer pool" "build failed: see $work/pending_build.log"
else
    rm -f "$work/hin" "$work/hout"
    mkfifo "$work/hin"
    ANYWIN_MOCK_HOLD=1 "$work/mock_wayland" <"$work/hin" >"$work/hout" 2>"$work/hold_mock.log" &
    PRIVATE_PID=$!
    PRIVATE_FIFO="$work/hin"
    exec 8>"$work/hin"
    hsock=""
    for _ in $(seq 1 50); do
        hsock=$(head -1 "$work/hout" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
        [ -n "$hsock" ] && break
        sleep 0.1
    done
    if [ -z "$hsock" ]; then
        bad "paint survives a full buffer pool" "holding compositor did not start"
    else
        WAYLAND_DISPLAY=$hsock ANYWIN_BACKEND=wayland timeout 90 "$work/wayland_pending" \
            >"$work/pending.log" 2>"$work/pending_err.log" &
        ppid=$!
        painted=""
        for _ in $(seq 1 100); do
            painted=$(grep -m1 '^PENDING_PAINTED' "$work/pending.log" 2>/dev/null)
            [ -n "$painted" ] && break
            sleep 0.1
        done
        # the release must reach the compositor before it is asked what it last saw
        printf 'release-all\n' >&8
        sleep 1.0
        printf 'white\n' >&8
        sleep 0.4
        wh=$(grep '^WHITE' "$work/hout" 2>/dev/null | tail -1)
        kill -9 $ppid 2>/dev/null
        wait $ppid 2>/dev/null
        case "${wh:-}" in
            'WHITE 1'*) pass "paint survives a full buffer pool" ;;
            *) bad "paint survives a full buffer pool" \
                   "compositor last saw '${wh:-nothing}' (painted='${painted:-no}')" ;;
        esac
    fi
    stop_private_compositor
fi

# ---- 4f. moving a popup must not read freed memory ----
# A popup that moves gets a new surface; the old pixels are copied into the new buffer afterwards.  If
# the old front slot is reused (which happens when the size changes too), the copy reads munmapped
# memory.  The harness moves and resizes one twice; under ASan this is a use-after-free, and here the
# check is that the client is still alive and the window still there.
pmoved=""
for _ in $(seq 1 100); do
    pmoved=$(grep -m1 '^POPUP_MOVED' "$log" 2>/dev/null)
    [ -n "$pmoved" ] && break
    sleep 0.1
done
case "$pmoved" in
    'POPUP_MOVED') pass "popup move+resize survives" ;;
    *)             bad "popup move+resize survives" "got '${pmoved:-nothing}'" ;;
esac

# ---- 4h. an old compositor: no wl_pointer.release / wl_keyboard.release ----
# Both requests were added in wl_seat version 3.  Sending one to a v2 seat is a protocol error and the
# compositor disconnects the client, so a backend that always calls release dies on old compositors the
# moment the pointer or keyboard goes away (which happens on alt-tab in some shells, and whenever the
# seat's capabilities change).  The mock advertises version 2 here and the test withdraws both
# capabilities; the client must survive and still be able to paint.
if ! cc $CF -o "$work/wayland_seat" "$root/tests/wayland_seat.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/seat_build.log"; then
    bad "old seat: devices destroyed, not released" "build failed: see $work/seat_build.log"
else
    rm -f "$work/sin" "$work/sout"
    mkfifo "$work/sin"
    ANYWIN_MOCK_SEAT_VERSION=2 "$work/mock_wayland" <"$work/sin" >"$work/sout" 2>"$work/seat_mock.log" &
    PRIVATE_PID=$!
    PRIVATE_FIFO="$work/sin"
    exec 8>"$work/sin"
    ssock=""
    for _ in $(seq 1 50); do
        ssock=$(head -1 "$work/sout" 2>/dev/null | awk '$1=="SOCKET"{print $2}')
        [ -n "$ssock" ] && break
        sleep 0.1
    done
    if [ -z "$ssock" ]; then
        bad "old seat: devices destroyed, not released" "v2-seat compositor did not start"
    else
        WAYLAND_DISPLAY=$ssock ANYWIN_BACKEND=wayland timeout 60 "$work/wayland_seat" \
            >"$work/seat.log" 2>"$work/seat_err.log" &
        spid=$!
        ready=""
        for _ in $(seq 1 100); do
            ready=$(grep -m1 '^SEAT_READY' "$work/seat.log" 2>/dev/null)
            [ -n "$ready" ] && break
            sleep 0.1
        done
        if [ -z "$ready" ]; then
            bad "old seat: devices destroyed, not released" "client never came up"
        else
            printf 'caps 0 0\n' >&8
            survived=""
            for _ in $(seq 1 100); do
                survived=$(grep -m1 '^SEAT_SURVIVED' "$work/seat.log" 2>/dev/null)
                [ -n "$survived" ] && break
                kill -0 $spid 2>/dev/null || break
                sleep 0.1
            done
            if [ -n "$survived" ]; then
                pass "old seat: devices destroyed, not released"
            else
                bad "old seat: devices destroyed, not released" \
                    "client died or stalled after the capabilities changed (see $work/seat_err.log)"
            fi
        fi
        kill -9 $spid 2>/dev/null
        wait $spid 2>/dev/null
    fi
    stop_private_compositor
fi

# ---- 5. summary checks ----
if grep -q '^EV EXPOSE' "$log"; then
    pass "window painted"
else
    bad "window painted" "no EXPOSE event"
fi

# A popup (menu / drop list) must not kill the connection.  xdg_popup has a listener of its own; with
# none, libwayland aborts the client the first time the compositor sends a popup event.
if grep -q '^POPUP_ALIVE' "$log"; then
    pass "popup window works"
else
    bad "popup window works" "$(grep -m1 '^POPUP' "$log" || echo 'client died at popup')"
fi

# Popup dismissal must reach user32 as a close (WM_SYSCOMMAND/SC_CLOSE closes a menu).
if grep -q '^POPUP_ALIVE closed=1' "$log"; then
    pass "popup dismissal -> close"
else
    bad "popup dismissal -> close" "$(grep -m1 '^POPUP_ALIVE' "$log")"
fi

# Window ids are never recycled: user32 looks a window up by the id stored in aw_win.xwin, so a reused
# number would make two live windows indistinguishable.
if grep -qx 'IDS unique=1 n=8' "$log"; then
    pass "window ids never recycled"
else
    bad "window ids never recycled" "$(grep -m1 '^IDS' "$log")"
fi

# Auto-repeat.  A Wayland compositor sends repeat_info and then never repeats the key; the backend must
# synthesize the repeats.  The scripted compositor sets 20 keys/s after a 100 ms delay and holds KEY_A
# for about a second; only the synthesized copies are marked repeat=1.
rep=$(grep -c '^EV KEYDOWN vk=0x41 .*repeat=1' "$log")
if [ "${rep:-0}" -ge 5 ]; then
    pass "key auto-repeat synthesized (${rep} repeats)"
else
    bad "key auto-repeat synthesized" "only ${rep:-0} repeat event(s)"
fi
# ... and it must stop when the key is released: the repeat events are all before the release.
if awk '/^EV KEYUP vk=0x41/{seen=1} /^EV KEYDOWN vk=0x41 .*repeat=1/ && seen{exit 1}' "$log"; then
    pass "auto-repeat stops on release"
else
    bad "auto-repeat stops on release" "repeat arrived after KEYUP"
fi

# ---- 6. the compositor goes away while the client is running ----
# A compositor that crashes or is killed leaves the client's socket at EOF.  libwayland keeps that dead
# socket readable, so a backend that only waits for POLLIN spins at 100% CPU forever and the program
# never exits -- it just freezes with no window.  x11.c exits with a message when its server dies, and
# this backend must do the same.
#
# This and the next check get their own compositor: the shared one has already served a full client
# lifecycle, and a client that connects after that one disconnects is not served reliably.
if ! cc $CF -o "$work/wayland_dead" "$root/tests/wayland_dead.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/dead_build.log"; then
    bad "dead compositor" "build failed: see $work/dead_build.log"
else
    dead_log="$work/dead.log"
    start_private_compositor "$work/din" "$work/dout" "$work/dead_mock.log"
    psock=$PRIVATE_SOCK
    if [ -z "$psock" ]; then
        bad "dead compositor" "second compositor did not start"
    else
        WAYLAND_DISPLAY=$psock ANYWIN_BACKEND=wayland "$work/wayland_dead" 15000 \
            >"$dead_log" 2>"$work/dead_err.log" &
        dead_pid=$!
        ready=""
        for _ in $(seq 1 100); do
            ready=$(grep -m1 '^READY' "$dead_log" 2>/dev/null)
            [ -n "$ready" ] && break
            sleep 0.1
        done
        if [ -z "$ready" ]; then
            bad "dead compositor" "client never started: $(head -1 "$work/dead_err.log")"
            kill $dead_pid 2>/dev/null
        else
            # kill the compositor, not the client: exactly a crashed/killed compositor
            kill -9 $PRIVATE_PID 2>/dev/null
            exited=0
            for _ in $(seq 1 80); do
                kill -0 $dead_pid 2>/dev/null || { exited=1; break; }
                sleep 0.1
            done
            if [ "$exited" = 1 ]; then
                wait $dead_pid 2>/dev/null
                rc=$?
                if grep -q 'Wayland connection failed' "$work/dead_err.log"; then
                    pass "dead compositor -> client exits (rc=$rc)"
                else
                    bad "dead compositor" "exited without reporting the lost connection"
                fi
            else
                # still running: it is spinning, which is the bug this check exists for
                cpu=$(ps -o time= -p $dead_pid 2>/dev/null | tr -d ' ')
                bad "dead compositor" "client still polling after the compositor died (cpu ${cpu:-?})"
                kill -9 $dead_pid 2>/dev/null
            fi
        fi
        stop_private_compositor
    fi
fi

# ---- 7. stupid arguments user32 can legitimately pass ----
# A GUI stack forwards user input unchecked: zero sizes, negative/huge coordinates, a popup with no
# owner, a surface bigger than its window, a repeated destroy, calls on an id that is already gone.
# None may crash, and none may make libwayland abort the connection -- that would kill the program for
# a stray call, while the X11 backend simply ignores a request for a window it does not know.
if ! cc $CF -o "$work/wayland_insane" "$root/tests/wayland_insane.c" \
        "$root/runtime/plat.c" "$root/runtime/keys.c" "$root/runtime/wayland.c" \
        "$root/runtime/wl_proto.c" "$root/runtime/xdg_shell_proto.c" \
        "$root/runtime/cursor_shape_proto.c" "$root/runtime/tablet_proto.c" \
        "$root/runtime/pointer_constraints_proto.c" "$root/runtime/x11.c" \
        -no-pie -ldl -lpthread 2>"$work/insane_build.log"; then
    bad "absurd arguments" "build failed: see $work/insane_build.log"
else
    insane_log="$work/insane.log"
    start_private_compositor "$work/iin" "$work/iout" "$work/insane_mock.log"
    psock=$PRIVATE_SOCK
    if [ -z "$psock" ]; then
        bad "absurd arguments" "compositor did not start"
    else
        WAYLAND_DISPLAY=$psock ANYWIN_BACKEND=wayland timeout 120 "$work/wayland_insane" \
            >"$insane_log" 2>"$work/insane_err.log"
        irc=$?
        if [ $irc -ne 0 ]; then
            bad "absurd arguments" "client exited rc=$irc: $(head -1 "$work/insane_err.log")"
        elif ! grep -q '^INSANE_OK' "$insane_log"; then
            bad "absurd arguments" "did not finish: $(tail -1 "$insane_log")"
        elif grep -qE 'Wayland connection failed|protocol error' "$work/insane_err.log"; then
            bad "absurd arguments" "connection broken: $(head -1 "$work/insane_err.log")"
        else
            pass "absurd arguments survive"
        fi
        # the zero-sized window must still be a usable window (clamped to at least 1x1), not id 0
        zw=$(grep -m1 '^ZERO ' "$insane_log" | awk '{print $2}')
        if [ "${zw:-0}" -ge 1 ]; then
            pass "zero-size window clamped"
        else
            bad "zero-size window clamped" "no window created"
        fi
        # a popup cannot exist without a parent: refusing is correct, creating it would be a protocol
        # error, so 0 is the right answer here
        op=$(grep -m1 '^ORPHAN_POPUP ' "$insane_log" | awk '{print $2}')
        if [ "${op:-1}" -eq 0 ]; then
            pass "orphan popup refused"
        else
            bad "orphan popup refused" "created popup ${op} with no parent"
        fi
        # ... and the clipboard answers an empty selection with nothing, not a crash or stale text
        if grep -qx 'CLIP_EMPTY \[\]' "$insane_log"; then
            pass "empty clipboard"
        else
            bad "empty clipboard" "$(grep -m1 '^CLIP_EMPTY' "$insane_log")"
        fi
        stop_private_compositor
    fi
fi

echo
if [ $fails -eq 0 ]; then
    if [ "${skips:-0}" -gt 0 ]; then
        echo "wayland: all checks passed (${skips} skipped)"
    else
        echo "wayland: all checks passed"
    fi
    exit 0
fi
echo "wayland: $fails check(s) failed"
exit 1
