/* Key translation shared by the platform backends (x11.c, wayland.c).
 *
 * Both X11 and Wayland report keys as evdev keycodes plus a keysym; Windows wants a virtual-key
 * code, a PC set-1 scancode and the text the key produces.  Everything here is X11 keysym based
 * (Wayland's xkbcommon speaks the same keysyms), so the tables live in one place and a program
 * sees the same VK_* / scancodes / WM_CHAR text on either backend.  No X or Wayland types. */
#ifndef AW_KEYS_H
#define AW_KEYS_H
#include "aw.h"

/* Linux evdev keycode <-> X keycode offset (X = evdev + 8 on every Linux server / compositor). */
#define AW_EVDEV_X_OFFSET 8

int  aw_vk_of_keysym(uint32_t keysym, int *ext);            /* Windows VK_*, *ext: extended key */
int  aw_scancode_of_evdev(unsigned evdev);                  /* PC set-1 scancode, 0x100 = E0 prefix */
int  aw_oem_vk_of_scancode(int scancode);                   /* VK_OEM_* for a key position, 0 if none */
/* UTF-8 text a keypress produces (control characters included), "" if none.  ctrl folds the
 * character into an ASCII control code, as Windows does for Ctrl+letter. */
void aw_key_text(uint32_t keysym, int ctrl, char out[8]);
/* Character of a keysym with no control folding (WM_CHAR payload for a committed text event). */
size_t aw_utf8_encode(uint32_t codepoint, char *out);

/* Windows virtual-key code of an evdev keycode at the unshifted level, when the keysym is unknown. */
int  aw_vk_from_evdev(unsigned evdev);

#endif
