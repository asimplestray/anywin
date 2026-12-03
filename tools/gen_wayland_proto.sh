#!/bin/sh
# Regenerate the Wayland protocol bindings used by runtime/wayland.c.
#
# The Wayland backend speaks the core protocol plus a few standard protocol extensions, all generated
# by wayland-scanner from the XML descriptions.  The generated files are checked in
# (runtime/wl_proto.*, xdg_shell_proto.*, cursor_shape_proto.*, tablet_proto.*,
# pointer_constraints_proto.*) so a build only needs a C compiler: this script is for refreshing them
# after a protocol XML changes.
#
# Usage: tools/gen_wayland_proto.sh [output-dir]      (default: runtime)
# Needs: wayland-scanner plus the protocol XMLs.  wayland-protocols ships them under
# /usr/share/wayland-protocols (stable/..., unstable/..., staging/...); some distributions (and the
# Qt packages) instead put each protocol in its own folder under /usr/share/qt6/wayland/protocols.
set -eu
out=${1:-runtime}
sc=wayland-scanner
command -v "$sc" >/dev/null || { echo "gen_wayland_proto: wayland-scanner not found" >&2; exit 1; }

# find_xml RELPATH BASENAME: prefer the canonical wayland-protocols layout, then search by name
find_xml() {
    for d in /usr/share/wayland-protocols /usr/local/share/wayland-protocols; do
        [ -f "$d/$1" ] && { echo "$d/$1"; return 0; }
    done
    for d in /usr/share/qt6/wayland/protocols /usr/share/wayland-protocols /usr/local/share/wayland-protocols; do
        hit=$(find "$d" -name "$2" -print -quit 2>/dev/null || true)
        [ -n "$hit" ] && { echo "$hit"; return 0; }
    done
    return 1
}

gen() { # gen PREFIX RELPATH BASENAME REQUIRED
    prefix=$1
    if ! xml=$(find_xml "$2" "$3"); then
        if [ "${4:-required}" = required ]; then
            echo "gen_wayland_proto: $2 not found (install wayland-protocols)" >&2
            exit 1
        fi
        echo "gen_wayland_proto: skipping $prefix ($2 not available)" >&2
        return 0
    fi
    "$sc" client-header "$xml" "$out/$prefix.h"
    "$sc" private-code "$xml" "$out/$prefix.c"
    echo "  $prefix  <- $xml"
}

# The core protocol and xdg-shell are mandatory; the rest are optional extensions whose absence only
# disables a feature (named cursors, pointer confinement, tablet cursors).
gen wl_proto wayland/wayland.xml wayland.xml required
gen xdg_shell_proto stable/xdg-shell/xdg-shell.xml xdg-shell.xml required
gen cursor_shape_proto staging/cursor-shape/cursor-shape-v1.xml cursor-shape-v1.xml optional
gen tablet_proto unstable/tablet/tablet-unstable-v2.xml tablet-unstable-v2.xml optional
gen pointer_constraints_proto \
    unstable/pointer-constraints/pointer-constraints-unstable-v1.xml \
    pointer-constraints-unstable-v1.xml optional

echo "gen_wayland_proto: wrote protocol bindings to $out/"
