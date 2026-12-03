/* Client-side Wayland ABI, vendored (see wayland-util.h for why this is not the system header).
 *
 * The generated protocol headers only need the proxy marshalling primitives plus the type
 * definitions in wayland-util.h: the wl_display / wl_seat / ... request wrappers they emit are
 * generated into wl_proto.h itself.  libwayland-client is dlopen'd, so the connection entry points
 * are not declared here; wayland.c resolves them into its own pointers.
 */
#ifndef ANYWIN_WAYLAND_CLIENT_H
#define ANYWIN_WAYLAND_CLIENT_H

#include "wayland-util.h"

#endif /* ANYWIN_WAYLAND_CLIENT_H */
