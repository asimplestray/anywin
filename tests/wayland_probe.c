/* Which backend does plat.c choose, and does it come up?  Used by tests/wayland.sh to check the
 * fallback: a compositor that accepts the socket but has no xdg_wm_base cannot map a window, so the
 * backend must not be chosen.  Prints the chosen backend on stdout, one word. */
#include <stdio.h>
#include "gui.h"

int aw_debug;
void aw_log(const char *fmt, ...) { (void)fmt; }

int main(void) {
    int ok = plat_init();
    printf("%s%s\n", plat_backend_name(), ok ? "" : " (init failed)");
    return ok ? 0 : 1;
}
