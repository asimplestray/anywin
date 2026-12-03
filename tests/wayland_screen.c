/* Prints plat_screen_size as "SCREEN <w> <h>".  tests/wayland.sh runs it against a compositor whose
 * only output is rotated, where the hardware mode and the presented size differ: the desktop must be
 * reported in the orientation the compositor presents, not the panel's own. */
#include <stdio.h>
#include "gui.h"

int aw_debug;
void aw_log(const char *fmt, ...) { (void)fmt; }

int main(void) {
    if (!plat_init()) {
        printf("SCREEN 0 0\n");
        return 1;
    }
    int w = 0, h = 0;
    plat_screen_size(&w, &h);
    printf("SCREEN %d %d\n", w, h);
    return 0;
}
