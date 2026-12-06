/* Differential test: the static keymap parser (runtime/wayland_xkb.c) against libxkbcommon.
 *
 * For each layout named on the command line this compiles the keymap twice -- once with the host's
 * libxkbcommon (which is what a compositor would send, via xkb_keymap_get_as_string) and once with
 * the runtime's own parser -- and then, for every keycode and every modifier combination that
 * matters (none, Shift, Lock, Shift+Lock, Control, NumLock, Mod4, AltGr/Mod5, Shift+Mod5), compares:
 *
 *   - xkb_state_key_get_one_sym  <->  aw_xkb_state_key_get_one_sym
 *   - xkb_state_key_get_utf8     <->  aw_xkb_state_key_get_utf8
 *   - xkb_keysym_to_utf32        <->  aw_xkb_keysym_to_utf32  (every keysym the keymaps contain)
 *   - xkb_state_mod_name_is_active <-> aw_xkb_state_mod_name_is_active (per state component)
 *
 * Layouts are given as "layout" or "layout:variant" ("br:abnt2" is the Brazilian keyboard).  The
 * second group is always "ru", so the two-group path (and the locked-layout argument of
 * update_mask) is exercised the same way the mock compositor does.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xkbcommon/xkbcommon.h>

#include "wayland_xkb.h"

static int mismatches;
static int checks;

static void fail(const char *what, const char *layout, const char *mods, uint32_t kc, unsigned long a,
                 unsigned long b) {
    if (mismatches < 100000)
        printf("MISMATCH %-8s layout=%-10s mods=%-10s kc=%-4u xkbcommon=%#lx static=%#lx\n", what,
               layout, mods, kc, a, b);
    mismatches++;
}

static void compare_layout(const char *layout, const char *variant) {
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) {
        fprintf(stderr, "probe: no xkb context\n");
        exit(1);
    }
    char layouts[64];
    snprintf(layouts, sizeof layouts, "%s,ru", layout);
    struct xkb_rule_names names = {.rules = "evdev", .model = "pc105", .layout = layouts,
                                   .variant = variant && *variant ? variant : "", .options = ""};
    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km) {
        printf("SKIP-layout %s: libxkbcommon cannot compile it\n", layout);
        xkb_context_unref(ctx);
        return;
    }
    char *text = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!text) {
        printf("SKIP-layout %s: no keymap text\n", layout);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        return;
    }

    void *mkm = aw_xkb_keymap_new_from_string(NULL, text, 1, 0);
    if (!mkm) {
        printf("MISMATCH parse    layout=%-10s the static parser rejected the keymap (%zu bytes)\n",
               layout, strlen(text));
        mismatches++;
        free(text);
        xkb_context_unref(ctx);
        return;
    }

    /* 1. keysym -> utf32 for every keysym both keymaps hold, over all keys and both groups */
    for (uint32_t kc = 8; kc <= 255; kc++) {
        for (xkb_layout_index_t g = 0; g < 2; g++) {
            xkb_level_index_t levels = xkb_keymap_num_levels_for_key(km, kc, g);
            for (xkb_level_index_t lv = 0; lv < levels; lv++) {
                const xkb_keysym_t *syms;
                int n = xkb_keymap_key_get_syms_by_level(km, kc, g, lv, &syms);
                for (int i = 0; i < n; i++) {
                    checks++;
                    uint32_t a = xkb_keysym_to_utf32(syms[i]);
                    uint32_t b = aw_xkb_keysym_to_utf32(syms[i]);
                    if (a != b) fail("utf32", layout, "none", kc, a, b);
                }
            }
        }
    }

    struct xkb_state *xs = xkb_state_new(km);
    void *ms = aw_xkb_state_new(mkm);
    if (!xs || !ms) {
        printf("MISMATCH state    layout=%s\n", layout);
        mismatches++;
    } else {
        static const struct { uint32_t dep, lat, lock; const char *name; } combos[] = {
            {0, 0, 0, "none"},
            {1, 0, 0, "Shift"},
            {0, 0, 2, "Lock"},
            {1, 0, 2, "Shift+Lock"},
            {4, 0, 0, "Control"},
            {0, 0, 0x10, "NumLock"},
            {0, 0, 0x40, "Mod4"},
            {0, 0, 0x80, "Mod5"},
            {1, 0, 0x80, "Shift+Mod5"},
            {1, 2, 4, "all"},
        };
        for (int gi = 0; gi < 2; gi++) {
            for (size_t c = 0; c < sizeof combos / sizeof combos[0]; c++) {
                xkb_state_update_mask(xs, combos[c].dep, combos[c].lat, combos[c].lock, 0, 0, gi);
                aw_xkb_state_update_mask(ms, combos[c].dep, combos[c].lat, combos[c].lock, 0, 0, gi);
                for (uint32_t kc = 8; kc <= 255; kc++) {
                    checks++;
                    uint32_t a = xkb_state_key_get_one_sym(xs, kc);
                    uint32_t b = aw_xkb_state_key_get_one_sym(ms, kc);
                    if (a != b) fail("one_sym", layout, combos[c].name, kc, a, b);
                    char u1[16] = {0}, u2[16] = {0};
                    checks++;
                    xkb_state_key_get_utf8(xs, kc, u1, sizeof u1);
                    aw_xkb_state_key_get_utf8(ms, kc, u2, sizeof u2);
                    if (strcmp(u1, u2)) fail("utf8", layout, combos[c].name, kc, (unsigned long)*u1,
                                             (unsigned long)*u2);
                }
                /* named modifiers, one check per state component */
                static const char *const modnames[] = {"Shift", "Lock",   "Control", "Mod1",
                                                       "Mod2",  "Mod5",  "CapsLock", "NumLock",
                                                       "Alt",   "AltGr", NULL};
                for (int i = 0; modnames[i]; i++) {
                    static const int types[] = {1, 2, 4, 8}; /* depressed..effective */
                    for (int t = 0; t < 4; t++) {
                        checks++;
                        int a = xkb_state_mod_name_is_active(xs, modnames[i], types[t]);
                        int b = aw_xkb_state_mod_name_is_active(ms, modnames[i], types[t]);
                        if (a != b)
                            fail("mod", layout, combos[c].name, (uint32_t)(t << 8 | i),
                                 (unsigned long)a, (unsigned long)b);
                    }
                }
            }
        }
    }
    printf("compared %-10s (%zu bytes of keymap text)\n", layout, strlen(text));
    aw_xkb_state_unref(ms);
    xkb_state_unref(xs);
    aw_xkb_keymap_unref(mkm);
    xkb_keymap_unref(km);
    free(text);
    xkb_context_unref(ctx);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        char arg[64];
        snprintf(arg, sizeof arg, "%s", argv[i]);
        char *colon = strchr(arg, ':');
        if (colon) *colon = 0;
        compare_layout(arg, colon ? colon + 1 : NULL);
    }
    printf("xkb_static: %d checks, %d mismatches\n", checks, mismatches);
    return mismatches ? 1 : 0;
}
