/* The static slice of libxkbcommon the Wayland backend needs (runtime/wayland_xkb.c): the keymap a
 * compositor sends is compiled into keysyms and text without any library.  The function set and
 * their semantics are the ones of the xkbcommon calls the backend used to resolve out of
 * libxkbcommon; the names are aw_-prefixed so nothing can accidentally link a real xkbcommon. */
#ifndef ANYWIN_WAYLAND_XKB_H
#define ANYWIN_WAYLAND_XKB_H

#include <stddef.h>
#include <stdint.h>

/* Modifier state component, the same values as xkbcommon's enum xkb_state_component. */
#define AW_XKB_STATE_MODS_DEPRESSED 1
#define AW_XKB_STATE_MODS_LATCHED 2
#define AW_XKB_STATE_MODS_LOCKED 4
#define AW_XKB_STATE_MODS_EFFECTIVE 8

void *aw_xkb_keymap_new_from_string(void *ctx, const char *text, int format, int flags);
void aw_xkb_keymap_unref(void *keymap);
void *aw_xkb_state_new(void *keymap);
void aw_xkb_state_unref(void *state);
uint32_t aw_xkb_state_update_mask(void *state, uint32_t deps, uint32_t latched, uint32_t locked,
                                  uint32_t deps_layout, uint32_t latched_layout, uint32_t locked_layout);
uint32_t aw_xkb_state_key_get_one_sym(void *state, uint32_t keycode);
int aw_xkb_state_key_get_utf8(void *state, uint32_t keycode, char *buf, size_t size);
int aw_xkb_state_mod_name_is_active(void *state, const char *name, int type);
uint32_t aw_xkb_keysym_to_utf32(uint32_t keysym);

#endif /* ANYWIN_WAYLAND_XKB_H */
