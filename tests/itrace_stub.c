/* Shared by the wayland test programs: they link the backend sources without start.c, which owns
 * itrace; these two definitions satisfy the ITRACE() calls in x11.c and wayland.c, disabled. */
int aw_itrace_on;
void aw_itrace(const char *fmt, ...) {
    (void)fmt;
}
