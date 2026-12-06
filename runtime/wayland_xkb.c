/* A static compiler for the XKB keymap text a Wayland compositor sends (wl_keyboard.keymap).
 *
 * This is the slice of libxkbcommon the backend needs, and nothing else: the keymap the compositor
 * sends is already resolved (no includes, no rule evaluation), and what a Win32 program wants from
 * a key press is its keysym and its text.  So this file parses xkb_keycodes, xkb_types and
 * xkb_symbols out of the text, resolves each key's type (which modifier combination picks which
 * level) and answers the questions wayland.c asks: one keysym for a keycode, the UTF-8 text of a
 * key press, whether a named modifier is active, and a keysym's Unicode.  xkb_compat (actions, dead
 * key overlays) is skipped: modifier state arrives in wl_keyboard.modifiers rather than from
 * tracking key presses, and a dead key's composition belongs to the application (WM_DEADCHAR).
 *
 * Level selection follows libxkbcommon exactly (src/state.c, get_entry_for_key_state): the active
 * modifiers are the depressed | latched | locked masks, masked down to the key type's declared
 * modifiers, and the type entry whose modifier mask is *exactly* that value picks the level; with
 * no exact match the level is 0.  (This is why Shift+CapsLock types lowercase on X: the ALPHABETIC
 * type has entries for Shift and for Lock, none for Shift+Lock.)
 *
 * The keysym name and Unicode tables live in xkb_keysyms.h, generated from libxkbcommon's keysym
 * header by tools/gen_keysyms.py and checked in.  There is no dlopen and no library on this path.
 *
 * Behaviour is pinned by tests/xkb_static.sh, which compares this parser with libxkbcommon over
 * whole layouts (US, ABNT2, Cyrillic, German) for every keycode and modifier combination.
 */
#include "wayland_xkb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "keys.h" /* aw_utf8_encode */
#include "xkb_keysyms.h"

#define AW_XKB_MIN_KC 8
#define AW_XKB_MAX_KC 255 /* the range the backend reports keys over (X's own convention) */
#define AW_XKB_NKC (AW_XKB_MAX_KC - AW_XKB_MIN_KC + 1)
#define AW_XKB_GROUPS 4
#define AW_XKB_LEVELS 8
#define AW_XKB_TYPE_MAPS 32 /* entries per type: CTRL+ALT alone has 15 */
#define AW_XKB_TYPES 64
#define AW_XKB_VMODS 16
#define AW_XKB_NAMES 512
#define AW_XKB_NAME_LEN 24 /* <KEY_NAME>s are short; longer tokens truncate harmlessly */

/* Real (core) modifier bits, the same order Wayland's wl_keyboard modifier masks use. */
#define M_SHIFT (1u << 0)
#define M_LOCK (1u << 1)
#define M_CONTROL (1u << 2)
#define M_MOD1 (1u << 3)
#define M_MOD2 (1u << 4)
#define M_MOD3 (1u << 5)
#define M_MOD4 (1u << 6)
#define M_MOD5 (1u << 7)
#define M_REAL 0xffu /* the real-modifier part of a Wayland modifier mask */

struct aw_xkb_type {
    char *name;
    int nmaps;
    struct { uint32_t mods; uint8_t level; } map[AW_XKB_TYPE_MAPS];
    uint8_t max_level; /* 1-based count of levels this type addresses */
};

struct aw_xkb_key {
    uint32_t sym[AW_XKB_GROUPS][AW_XKB_LEVELS];
    uint8_t ngroups; /* groups this key defines; a higher active group wraps onto these */
    uint8_t nlevels[AW_XKB_GROUPS];
    uint8_t type[AW_XKB_GROUPS];      /* index into keymap->types, plus 1; 0 = not set */
    uint8_t type_given[AW_XKB_GROUPS];
};

struct aw_xkb_keymap {
    struct aw_xkb_key keys[AW_XKB_NKC];
    struct aw_xkb_type types[AW_XKB_TYPES];
    int ntypes;
    struct { char name[24]; uint32_t mask; } vmods[AW_XKB_VMODS];
    int nvmods;
    struct { char name[24]; int kc; } names[AW_XKB_NAMES];
    int nnames;
};

struct aw_xkb_state {
    struct aw_xkb_keymap *km;
    uint32_t dep, lat, lock;
    uint32_t group; /* locked layout index */
};

/* ======================================================================
 * Lexer
 * ====================================================================== */
struct lex {
    const char *p, *end;
};

/* Tokens: words (identifiers, numbers, keysym spellings), strings (quoted "..." and key names
 * <BRACKETED>, told apart by `quoted`), and punctuators. */
struct tok {
    const char *s;
    size_t n;
    int kind;    /* 0 end, 1 word, 2 string, 3 punctuator */
    char quoted; /* 0, or the character the token was quoted with ('"' or '<') */
    char punct;  /* the punctuator, when kind == 3 */
};

static void lex_skip_ws(struct lex *l) {
    for (;;) {
        while (l->p < l->end &&
               (*l->p == ' ' || *l->p == '\t' || *l->p == '\n' || *l->p == '\r'))
            l->p++;
        if (l->p + 1 < l->end && l->p[0] == '/' && l->p[1] == '/') {
            while (l->p < l->end && *l->p != '\n') l->p++;
            continue;
        }
        if (l->p + 1 < l->end && l->p[0] == '/' && l->p[1] == '*') {
            l->p += 2;
            while (l->p + 1 < l->end && !(l->p[0] == '*' && l->p[1] == '/')) l->p++;
            l->p = l->p + 1 < l->end ? l->p + 2 : l->end;
            continue;
        }
        return;
    }
}

static void lex_next(struct lex *l, struct tok *t) {
    lex_skip_ws(l);
    t->s = l->p;
    t->n = 0;
    t->quoted = 0;
    if (l->p >= l->end) {
        t->kind = 0;
        return;
    }
    char c = *l->p;
    if (c == '"' || c == '<') {
        char close = c == '"' ? '"' : '>';
        t->quoted = c;
        l->p++;
        t->s = l->p;
        while (l->p < l->end && *l->p != close) l->p++;
        t->kind = 2;
        t->n = (size_t)(l->p - t->s);
        if (l->p < l->end) l->p++;
        return;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= '0' && c <= '9')) {
        while (l->p < l->end) {
            c = *l->p;
            if (c == '+') {
                /* '+' joins words only in the "U+00E7" spellings of a keysym; everywhere else
                 * ("Control+Super") it separates modifiers and must be its own token */
                if (l->p > t->s && l->p - t->s <= 2 && (t->s[0] == 'U' || t->s[0] == 'u'))
                    l->p++;
                else
                    break;
            } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       c == '_' || (c == '-' && t->s[0] != '-'))
                l->p++;
            else
                break;
        }
        t->kind = 1;
        t->n = (size_t)(l->p - t->s);
        return;
    }
    t->kind = 3;
    t->punct = c;
    l->p++;
}

static int tok_is(struct tok *t, char c) { return t->kind == 3 && t->punct == c; }

static int tok_word(struct tok *t, const char *w) {
    return t->kind == 1 && strlen(w) == t->n && !memcmp(t->s, w, t->n);
}

static int tok_is_word(struct tok *t) { return t->kind == 1; }

/* A <BRACKETED> key name (the lexer reports it as a string token quoted with '<'). */
static int tok_name(struct tok *t) { return t->kind == 2 && t->quoted == '<'; }

/* A quoted section/type string. */
static int tok_qstr(struct tok *t) { return t->kind == 2 && t->quoted == '"'; }

#define STR_SCRATCH 128

/* Copy a token into one of the keymap's fixed name fields (24 bytes; key names and modifier names
 * are short in every real keymap and a longer token simply truncates). */
static void tok_name_copy(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}
static void tok_str(struct tok *t, char *out) {
    size_t n = t->n < STR_SCRATCH - 1 ? t->n : STR_SCRATCH - 1;
    memcpy(out, t->s, n);
    out[n] = 0;
}

/* A parse loop must always advance: call this at the end of an iteration with the loop's mark and
 * it forces a step when no branch consumed anything.  The keymap text is host data, and a
 * malformed statement must cost bytes, not the program. */
#define LEX_PROGRESS(l, t, mark)                                                                                  \
    do {                                                                                                          \
        if ((l)->p == (mark)) lex_next((l), (t));                                                                 \
    } while (0)

/* ======================================================================
 * Modifier names
 * ====================================================================== */
static uint32_t real_mod_of(const char *name, size_t n) {
    if (n == 5 && !memcmp(name, "Shift", 5)) return M_SHIFT;
    if (n == 4 && !memcmp(name, "Lock", 4)) return M_LOCK;
    if (n == 7 && !memcmp(name, "Control", 7)) return M_CONTROL;
    if (n == 4 && !memcmp(name, "Mod1", 4)) return M_MOD1;
    if (n == 4 && !memcmp(name, "Mod2", 4)) return M_MOD2;
    if (n == 4 && !memcmp(name, "Mod3", 4)) return M_MOD3;
    if (n == 4 && !memcmp(name, "Mod4", 4)) return M_MOD4;
    if (n == 4 && !memcmp(name, "Mod5", 4)) return M_MOD5;
    return 0;
}

/* The names keymaps and callers use for the same bits ("Alt", "NumLock", "LevelThree", ...). */
static uint32_t alias_mod_of(const char *name, size_t n) {
    if (n == 3 && !memcmp(name, "Alt", 3)) return M_MOD1;
    if (n == 4 && !memcmp(name, "Meta", 4)) return M_MOD1;
    if (n == 7 && !memcmp(name, "NumLock", 7)) return M_MOD2;
    if (n == 5 && !memcmp(name, "Super", 5)) return M_MOD4;
    if (n == 5 && !memcmp(name, "Hyper", 5)) return M_MOD4;
    if (n == 5 && !memcmp(name, "AltGr", 5)) return M_MOD5;
    if (n == 10 && !memcmp(name, "LevelThree", 10)) return M_MOD5;
    if (n == 9 && !memcmp(name, "LevelFive", 9)) return M_MOD3;
    if (n == 10 && !memcmp(name, "ScrollLock", 10)) return M_MOD3;
    if (n == 8 && !memcmp(name, "CapsLock", 8)) return M_LOCK;
    return 0;
}

/* Bit for one element of a modifier list: a real name, a virtual name, or a common alias. */
static uint32_t mod_elem(struct aw_xkb_keymap *km, const char *s, size_t n) {
    uint32_t m = real_mod_of(s, n);
    if (m) return m;
    for (int i = 0; i < km->nvmods; i++)
        if (km->vmods[i].mask && strlen(km->vmods[i].name) == n && !memcmp(km->vmods[i].name, s, n))
            return km->vmods[i].mask;
    return alias_mod_of(s, n);
}

/* ======================================================================
 * Keysym names (generated tables)
 * ====================================================================== */
static uint32_t keysym_from_name(const char *s, size_t n) {
    if (n == 8 && !memcmp(s, "NoSymbol", 8)) return 0;
    if (n == 3 && !memcmp(s, "any", 3)) return 0;
    int lo = 0, hi = AW_KEYSYM_NNAMES - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const char *name = aw_keysym_names + aw_keysym_by_name[mid].off;
        int c = strncmp(name, s, n);
        if (!c && name[n]) c = 1; /* the table's name is longer: ours sorts first */
        if (!c) return aw_keysym_by_name[mid].val;
        if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    /* Unnamed keysyms appear in generated text as I<hex> (an offset into the Unicode range);
     * "U####"/"U+####" spell out a Unicode code point directly. */
    if (s[0] == 'I' || s[0] == 'U') {
        const char *hex = s + 1;
        size_t k = 1;
        if (s[0] == 'U' && n > 2 && s[1] == '+') {
            hex = s + 2;
            k = 2;
        }
        if (n > k && n - k < 9) {
            char buf[9];
            memcpy(buf, hex, n - k);
            buf[n - k] = 0;
            char *end;
            unsigned long v = strtoul(buf, &end, 16);
            if (*end == 0) return s[0] == 'I' ? (uint32_t)(0x01000000u + v) : (uint32_t)v;
        }
    }
    if (n > 2 && s[0] == '0' && s[1] == 'x') {
        char buf[12];
        if (n - 2 < sizeof buf) {
            memcpy(buf, s + 2, n - 2);
            buf[n - 2] = 0;
            char *end;
            unsigned long v = strtoul(buf, &end, 16);
            if (*end == 0) return (uint32_t)v;
        }
    }
    return 0xffffffffu; /* not a keysym at all (the caller tells this from NoSymbol) */
}

uint32_t aw_xkb_keysym_to_utf32(uint32_t ks) {
    if (ks >= 0x20 && ks < 0x7f) return ks;
    if (ks >= 0xa0 && ks < 0x100) return ks;
    if (ks >= 0x01000000u && ks <= 0x0110ffffu) return ks - 0x01000000u;
    int lo = 0, hi = AW_KEYSYM_NUTF - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (aw_keysym_to_utf[mid].ks == ks) return aw_keysym_to_utf[mid].cp;
        if (aw_keysym_to_utf[mid].ks < ks) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

/* ======================================================================
 * Parsing
 * ====================================================================== */
static void keymap_clear(struct aw_xkb_keymap *km) {
    for (int i = 0; i < km->ntypes; i++) free(km->types[i].name);
}

/* Consumes a statement that may contain braces, leaving the token after its closing brace. */
static void skip_statement(struct lex *l, struct tok *t) {
    int depth = 0;
    while (t->kind) {
        if (tok_is(t, '{')) depth++;
        else if (tok_is(t, '}')) {
            depth--;
            if (depth <= 0) return;
        } else if (tok_is(t, ';') && depth <= 0) return;
        lex_next(l, t);
    }
}

static int find_type(const struct aw_xkb_keymap *km, const char *name) {
    for (int i = 0; i < km->ntypes; i++)
        if (!strcmp(km->types[i].name, name)) return i;
    return -1;
}

/* Index of a "LevelN"/"GroupN"/"N" token, 0-based: group and level numbers are 1-based in the text
 * format (symbols[1] is Group1, map[..] = Level2 is the second level). */
static int parse_level_tok(struct tok *t) {
    char buf[STR_SCRATCH];
    tok_str(t, buf);
    size_t n = strlen(buf);
    const char *digits = buf;
    if (n > 5 && (!memcmp(buf, "Level", 5) || !memcmp(buf, "Group", 5))) {
        digits = buf + 5;
        n -= 5;
    } else if (n >= 5 && !memcmp(buf, "Level", 5)) {
        digits = buf + 5;
        n -= 5;
    }
    if (!n || n > 2) return 0;
    for (size_t i = 0; i < n; i++)
        if (digits[i] < '0' || digits[i] > '9') return 0;
    int v = atoi(digits);
    return v > 0 ? v - 1 : 0;
}

/* Reads a modifier list ("Shift+Mod5", "none"); consumes tokens up to the first non-modifier one. */
static uint32_t parse_mods(struct lex *l, struct tok *t, struct aw_xkb_keymap *km) {
    if (tok_word(t, "none")) {
        lex_next(l, t);
        return 0;
    }
    uint32_t mask = 0;
    while (t->kind == 1) {
        char buf[STR_SCRATCH];
        tok_str(t, buf);
        mask |= mod_elem(km, buf, strlen(buf));
        lex_next(l, t);
        if (!tok_is(t, '+')) break;
        lex_next(l, t);
    }
    return mask;
}

static void parse_types_section(struct aw_xkb_keymap *km, struct lex *l, struct tok *t) {
    if (tok_qstr(t)) lex_next(l, t); /* section name */
    if (!tok_is(t, '{')) {
        skip_statement(l, t);
        return;
    }
    lex_next(l, t);
    while (t->kind && !tok_is(t, '}')) {
        const char *mark = l->p;
        if (tok_word(t, "virtual_modifiers")) {
            lex_next(l, t);
            /* virtual_modifiers NumLock, Alt, LevelThree, Hyper=0x4000, ScrollLock=0x8000;  a vmod
             * named like a real modifier (NumLock, Alt, Meta, Super) follows that real modifier's
             * bit -- that is how xkeyboard-config's dumps name them and how their type maps
             * (map[NumLock], map[Alt], ...) activate from Wayland's real-modifier state.  An
             * explicit list ("= Mod2") is a mapping; a hex value ("= 0x4000") is the vmod's own
             * bit, which can never become active through Wayland's real-modifier event. */
            for (;;) {
                char name[STR_SCRATCH];
                if (!tok_is_word(t)) break;
                tok_str(t, name);
                int vi = -1;
                for (int i = 0; i < km->nvmods; i++)
                    if (!strcmp(km->vmods[i].name, name)) vi = i;
                if (vi < 0 && km->nvmods < AW_XKB_VMODS) {
                    vi = km->nvmods++;
                    tok_name_copy(km->vmods[vi].name, sizeof km->vmods[vi].name, name);
                }
                lex_next(l, t);
                uint32_t mask = 0;
                if (tok_is(t, '=')) {
                    lex_next(l, t);
                    if (t->kind == 1 && t->n > 2 && t->s[0] == '0' && (t->s[1] == 'x' || t->s[1] == 'X')) {
                        mask = 0; /* a vmod bit, not a real modifier: never active */
                        lex_next(l, t);
                    } else {
                        mask = parse_mods(l, t, km);
                    }
                }
                if (vi >= 0 && !mask) {
                    mask = real_mod_of(name, strlen(name));
                    if (!mask) mask = alias_mod_of(name, strlen(name));
                }
                if (vi >= 0) km->vmods[vi].mask = mask;
                if (!tok_is(t, ',')) break;
                lex_next(l, t);
            }
        } else if (tok_word(t, "type")) {
            lex_next(l, t);
            if (!tok_qstr(t)) {
                LEX_PROGRESS(l, t, mark);
                continue;
            }
            char name[STR_SCRATCH];
            tok_str(t, name);
            struct aw_xkb_type *ty = NULL;
            int ti = find_type(km, name);
            if (ti >= 0) ty = &km->types[ti];
            else if (km->ntypes < AW_XKB_TYPES) {
                ty = &km->types[km->ntypes];
                ty->name = strdup(name);
                if (ty->name) {
                    ti = km->ntypes++;
                } else {
                    ty = NULL;
                }
            }
            lex_next(l, t);
            if (tok_is(t, '{')) {
                lex_next(l, t);
                while (t->kind && !tok_is(t, '}')) {
                    const char *bmark = l->p;
                    if (tok_word(t, "modifiers")) {
                        lex_next(l, t);
                        if (tok_is(t, '=')) lex_next(l, t);
                        /* the type's own modifier set is implied by its map entries; this only
                         * declares which modifiers the type looks at */
                        parse_mods(l, t, km);
                    } else if (tok_word(t, "map") || tok_word(t, "preserve")) {
                        int is_preserve = tok_word(t, "preserve");
                        lex_next(l, t);                     /* map */
                        if (tok_is(t, '[')) lex_next(l, t); /* [ */
                        uint32_t mask = parse_mods(l, t, km);
                        if (tok_is(t, ']')) lex_next(l, t);
                        if (tok_is(t, '=')) lex_next(l, t);
                        if (is_preserve) {
                            parse_mods(l, t, km); /* preserved mods do not change the level */
                        } else {
                            int level = t->kind ? parse_level_tok(t) : 0;
                            if (t->kind) lex_next(l, t);
                            if (ty && ty->nmaps < AW_XKB_TYPE_MAPS) {
                                ty->map[ty->nmaps].mods = mask;
                                ty->map[ty->nmaps].level = (uint8_t)level;
                                ty->nmaps++;
                                if (level + 1 > ty->max_level) ty->max_level = (uint8_t)(level + 1);
                            }
                        }
                    } else if (t->kind) {
                        lex_next(l, t); /* level_name and anything else */
                    }
                    LEX_PROGRESS(l, t, bmark);
                }
                if (tok_is(t, '}')) lex_next(l, t);
            }
            if (tok_is(t, ';')) lex_next(l, t);
        } else if (t->kind) {
            lex_next(l, t);
        }
        LEX_PROGRESS(l, t, mark);
    }
    if (tok_is(t, '}')) lex_next(l, t);
    if (tok_is(t, ';')) lex_next(l, t);
}

static struct aw_xkb_key *key_by_name(struct aw_xkb_keymap *km, const char *name) {
    int kc = -1;
    for (int i = 0; i < km->nnames; i++)
        if (!strcmp(km->names[i].name, name)) {
            kc = km->names[i].kc;
            break;
        }
    if (kc < AW_XKB_MIN_KC || kc > AW_XKB_MAX_KC) return NULL;
    return &km->keys[kc - AW_XKB_MIN_KC];
}

/* Parses the symbol list of one group: [ a, A, ae, AE ] -- one level per element. */
static void parse_sym_list(struct aw_xkb_key *k, int group, struct lex *l, struct tok *t) {
    int level = 0;
    while (t->kind && !tok_is(t, ']')) {
        const char *mark = l->p;
        if (tok_is(t, ',')) {
            level++;
            if (level >= AW_XKB_LEVELS) { /* rest of the list is beyond what we store: skip it */
                while (t->kind && !tok_is(t, ']')) lex_next(l, t);
                break;
            }
            lex_next(l, t);
        } else if (t->kind == 1) {
            uint32_t ks = keysym_from_name(t->s, t->n);
            if (group < AW_XKB_GROUPS) k->sym[group][level] = ks == 0xffffffffu ? 0 : ks;
            lex_next(l, t);
        } else if (t->kind) {
            lex_next(l, t);
        }
        LEX_PROGRESS(l, t, mark);
    }
    if (tok_is(t, ']')) lex_next(l, t);
    if (group < AW_XKB_GROUPS && level + 1 > k->nlevels[group])
        k->nlevels[group] = (uint8_t)(level + 1);
    if (group + 1 > (int)k->ngroups) k->ngroups = (uint8_t)(group + 1);
}

/* Parses one `key <NAME> { ... }` body. */
static void parse_key_body(struct aw_xkb_keymap *km, struct aw_xkb_key *k, struct lex *l, struct tok *t) {
    while (t->kind && !tok_is(t, '}')) {
        const char *mark = l->p;
        if (tok_is(t, ',') || tok_is(t, ';')) {
            lex_next(l, t);
        } else if (tok_is(t, '[')) { /* a bare [syms] list: Group1 */
            lex_next(l, t);
            parse_sym_list(k, 0, l, t);
        } else if (tok_word(t, "type")) {
            lex_next(l, t);
            int g = 0;
            if (tok_is(t, '[')) {
                lex_next(l, t);
                g = parse_level_tok(t);
                if (g >= AW_XKB_GROUPS) g = 0;
                if (t->kind) lex_next(l, t); /* the index token itself */
                if (tok_is(t, ']')) lex_next(l, t);
            }
            if (tok_is(t, '=')) lex_next(l, t);
            if (t->kind == 1 || tok_qstr(t)) {
                char name[STR_SCRATCH];
                tok_str(t, name);
                int ti = find_type(km, name);
                if (ti >= 0 && g < AW_XKB_GROUPS) {
                    k->type[g] = (uint8_t)(ti + 1); /* 0 = not set */
                    k->type_given[g] = 1;
                }
                lex_next(l, t);
            }
        } else if (tok_word(t, "symbols")) {
            lex_next(l, t);
            int g = 0;
            if (tok_is(t, '[')) {
                lex_next(l, t);
                g = parse_level_tok(t);
                if (g >= AW_XKB_GROUPS) g = 0;
                if (t->kind) lex_next(l, t); /* the index token itself */
                if (tok_is(t, ']')) lex_next(l, t);
            }
            if (tok_is(t, '=')) lex_next(l, t);
            if (tok_is(t, '[')) {
                lex_next(l, t);
                parse_sym_list(k, g, l, t);
            }
        } else if (tok_word(t, "actions") || tok_word(t, "virtualMods") || tok_word(t, "overlay") ||
                   tok_word(t, "repeat")) {
            lex_next(l, t);
            while (t->kind && !tok_is(t, ';') && !tok_is(t, '}') && !tok_is(t, ',')) lex_next(l, t);
        } else if (t->kind) {
            lex_next(l, t);
        }
        LEX_PROGRESS(l, t, mark);
    }
    if (tok_is(t, '}')) lex_next(l, t);
}

/* Registers `<NAME> = keycode` and `alias <NEW> = <OLD>` entries. */
static void parse_keycodes_section(struct aw_xkb_keymap *km, struct lex *l, struct tok *t) {
    if (tok_qstr(t)) lex_next(l, t); /* section name */
    if (!tok_is(t, '{')) {
        skip_statement(l, t);
        return;
    }
    lex_next(l, t);
    while (t->kind && !tok_is(t, '}')) {
        const char *mark = l->p;
        if (tok_name(t)) { /* <NAME> = keycode */
            char name[STR_SCRATCH];
            tok_str(t, name);
            lex_next(l, t);
            if (tok_is(t, '=')) lex_next(l, t);
            if (t->kind == 1) {
                char val[STR_SCRATCH];
                tok_str(t, val);
                int kc = atoi(val);
                lex_next(l, t);
                if (kc >= 0 && km->nnames < AW_XKB_NAMES) {
                    tok_name_copy(km->names[km->nnames].name, sizeof km->names[0].name, name);
                    km->names[km->nnames].kc = kc;
                    km->nnames++;
                }
            }
        } else if (tok_word(t, "alias")) {
            lex_next(l, t);
            if (tok_name(t)) {
                char name[STR_SCRATCH];
                tok_str(t, name);
                lex_next(l, t);
                if (tok_is(t, '=')) lex_next(l, t);
                if (tok_name(t)) {
                    char target[STR_SCRATCH];
                    tok_str(t, target);
                    lex_next(l, t);
                    /* an alias may name another alias: resolve through the same table on use, so
                     * register the target as its own entry too when it is not there yet */
                    int kc = -1;
                    for (int i = 0; i < km->nnames; i++)
                        if (!strcmp(km->names[i].name, target)) {
                            kc = km->names[i].kc;
                            break;
                        }
                    if (kc >= 0 && km->nnames < AW_XKB_NAMES) {
                        tok_name_copy(km->names[km->nnames].name, sizeof km->names[0].name, name);
                        km->names[km->nnames].kc = kc;
                        km->nnames++;
                    }
                }
            }
        } else if (t->kind) {
            lex_next(l, t); /* minimum/maximum/indicator/... */
        }
        LEX_PROGRESS(l, t, mark);
    }
    if (tok_is(t, '}')) lex_next(l, t);
    if (tok_is(t, ';')) lex_next(l, t);
}

static void parse_symbols_section(struct aw_xkb_keymap *km, struct lex *l, struct tok *t) {
    if (tok_qstr(t)) lex_next(l, t); /* section name */
    if (!tok_is(t, '{')) {
        skip_statement(l, t);
        return;
    }
    lex_next(l, t);
    while (t->kind && !tok_is(t, '}')) {
        const char *mark = l->p;
        if (tok_word(t, "key")) {
            lex_next(l, t);
            if (tok_name(t)) {
                char namebuf[STR_SCRATCH];
                tok_str(t, namebuf);
                lex_next(l, t);
                struct aw_xkb_key *k = key_by_name(km, namebuf);
                if (tok_is(t, '{')) {
                    lex_next(l, t);
                    if (k) parse_key_body(km, k, l, t);
                    else skip_statement(l, t);
                }
            }
        } else if (tok_word(t, "modifier_map") || tok_word(t, "indicator") ||
                   (tok_word(t, "name") || tok_word(t, "include") || tok_word(t, "hidden"))) {
            skip_statement(l, t);
            if (tok_is(t, ';')) lex_next(l, t);
        } else if (t->kind) {
            lex_next(l, t);
        }
        LEX_PROGRESS(l, t, mark);
    }
    if (tok_is(t, '}')) lex_next(l, t);
    if (tok_is(t, ';')) lex_next(l, t);
}

/* The case of a keysym, from the generated table (absent = no case pair). */
/* The case of a keysym, from the generated table (absent = no case pair). */
static const aw_keysym_case_t *keysym_case_entry(uint32_t ks) {
    int lo = 0, hi = AW_KEYSYM_NCASE - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (aw_keysym_case[mid].ks == ks) return &aw_keysym_case[mid];
        if (aw_keysym_case[mid].ks < ks) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

static int keysym_is_lower(uint32_t ks) {
    const aw_keysym_case_t *c = keysym_case_entry(ks);
    return c && ks == c->lo;
}

static int keysym_is_upper(uint32_t ks) {
    const aw_keysym_case_t *c = keysym_case_entry(ks);
    return c && ks == c->up;
}

static int keysym_is_keypad(uint32_t ks) { return ks >= 0xff80 && ks <= 0xffbd; }

/* The type of a key whose keymap text did not name one: xkbcomp's FindAutomaticType
 * (src/xkbcomp/symbols.c).  The name is looked up among the keymap's types; a missing one falls
 * back to types[0], exactly like xkbcomp's "was not previously defined" path. */
static void infer_types(struct aw_xkb_keymap *km) {
    for (int i = 0; i < AW_XKB_NKC; i++) {
        struct aw_xkb_key *k = &km->keys[i];
        for (int g = 0; g < AW_XKB_GROUPS; g++) {
            const char *name = NULL;
            if (!k->nlevels[g] || k->type_given[g]) continue;
            uint32_t s0 = k->sym[g][0], s1 = k->sym[g][1], s2 = k->sym[g][2], s3 = k->sym[g][3];
            if (k->nlevels[g] == 1) {
                name = "ONE_LEVEL";
            } else if (k->nlevels[g] == 2) {
                if (keysym_is_lower(s0) && keysym_is_upper(s1)) name = "ALPHABETIC";
                else if (keysym_is_keypad(s0) || keysym_is_keypad(s1)) name = "KEYPAD";
                else name = "TWO_LEVEL";
            } else if (k->nlevels[g] <= 4) {
                if (keysym_is_lower(s0) && keysym_is_upper(s1)) {
                    int full = k->nlevels[g] == 4;
                    if (keysym_is_lower(s2) && (!full || keysym_is_upper(s3)))
                        name = "FOUR_LEVEL_ALPHABETIC";
                    else
                        name = "FOUR_LEVEL_SEMIALPHABETIC";
                } else if (keysym_is_keypad(s0) || keysym_is_keypad(s1)) {
                    name = "FOUR_LEVEL_KEYPAD";
                } else {
                    name = "FOUR_LEVEL";
                }
            }
            int ti = name ? find_type(km, name) : -1;
            if (ti < 0) ti = 0; /* "was not previously defined; using the default type" */
            k->type[g] = (uint8_t)(ti + 1);
        }
    }
}

void *aw_xkb_keymap_new_from_string(void *ctx, const char *text, int format, int flags) {
    (void)ctx;
    if (format != 1 /* XKB_KEYMAP_FORMAT_TEXT_V1 */ || (flags & ~1) || !text || !*text) return NULL;
    struct aw_xkb_keymap *km = calloc(1, sizeof *km);
    if (!km) return NULL;

    struct lex l = {text, text + strlen(text)};
    struct tok t;
    lex_next(&l, &t);
    while (t.kind) {
        const char *mark = l.p;
        if (tok_word(&t, "xkb_keycodes")) {
            lex_next(&l, &t);
            parse_keycodes_section(km, &l, &t);
        } else if (tok_word(&t, "xkb_types")) {
            lex_next(&l, &t);
            parse_types_section(km, &l, &t);
        } else if (tok_word(&t, "xkb_compat")) {
            lex_next(&l, &t);
            skip_statement(&l, &t);
            if (tok_is(&t, ';')) lex_next(&l, &t);
        } else if (tok_word(&t, "xkb_symbols")) {
            lex_next(&l, &t);
            parse_symbols_section(km, &l, &t);
        } else if (t.kind) {
            lex_next(&l, &t);
        }
        LEX_PROGRESS(&l, &t, mark);
    }
    infer_types(km);
    return km;
}

void aw_xkb_keymap_unref(void *keymap) {
    struct aw_xkb_keymap *km = keymap;
    if (!km) return;
    keymap_clear(km);
    free(km);
}

/* ======================================================================
 * State
 * ====================================================================== */
void *aw_xkb_state_new(void *keymap) {
    struct aw_xkb_keymap *km = keymap;
    if (!km) return NULL;
    struct aw_xkb_state *st = calloc(1, sizeof *st);
    if (!st) return NULL;
    st->km = km;
    return st;
}

void aw_xkb_state_unref(void *state) { free(state); }

uint32_t aw_xkb_state_update_mask(void *state, uint32_t dep, uint32_t lat, uint32_t lock,
                                  uint32_t dep_layout, uint32_t lat_layout, uint32_t locked_layout) {
    struct aw_xkb_state *st = state;
    if (!st) return 0;
    st->dep = dep & M_REAL;
    st->lat = lat & M_REAL;
    st->lock = lock & M_REAL;
    st->group = locked_layout;
    (void)dep_layout;
    (void)lat_layout;
    return 0;
}

static int state_mod_bit_is_active(const struct aw_xkb_state *st, uint32_t bit, int type) {
    switch (type) {
    case 1: return (st->dep & bit) != 0;  /* XKB_STATE_MODS_DEPRESSED */
    case 2: return (st->lat & bit) != 0;  /* XKB_STATE_MODS_LATCHED */
    case 4: return (st->lock & bit) != 0; /* XKB_STATE_MODS_LOCKED */
    default: return (((st->dep | st->lat | st->lock) & bit) != 0); /* EFFECTIVE */
    }
}

int aw_xkb_state_mod_name_is_active(void *state, const char *name, int type) {
    struct aw_xkb_state *st = state;
    if (!st || !st->km || !name) return 0;
    /* a name resolves iff it is a real modifier (Shift, Lock, Control, Mod1..Mod5) or a virtual
     * modifier declared in this keymap; anything else is invalid, like libxkbcommon's -1 */
    uint32_t bit = real_mod_of(name, strlen(name));
    if (!bit) {
        int found = 0;
        for (int i = 0; i < st->km->nvmods; i++)
            if (!strcmp(st->km->vmods[i].name, name)) {
                found = 1;
                bit = st->km->vmods[i].mask;
                break;
            }
        if (!found) return -1; /* unknown name, like libxkbcommon */
        if (!bit) return 0;    /* declared but never maps to a real modifier: never active */
    }
    return state_mod_bit_is_active(st, bit, type) != 0;
}
/* The level a key is at right now: libxkbcommon's exact-match rule (see the top comment). */
static int state_level_for_mods(const struct aw_xkb_state *st, const struct aw_xkb_key *k, int g,
                                uint32_t *declared_out) {
    const struct aw_xkb_type *ty = &st->km->types[k->type[g] ? k->type[g] - 1 : 0];
    uint32_t mods = (st->dep | st->lat | st->lock) & M_REAL;
    /* the type only looks at the modifiers its map entries declare */
    uint32_t declared = 0;
    for (int i = 0; i < ty->nmaps; i++) declared |= ty->map[i].mods;
    mods &= declared;
    for (int i = 0; i < ty->nmaps; i++)
        if (ty->map[i].mods == mods) {
            if (declared_out) *declared_out = declared;
            return ty->map[i].level;
        }
    if (declared_out) *declared_out = declared;
    return 0;
}

static int state_key_level(const struct aw_xkb_state *st, const struct aw_xkb_key *k, int g) {
    uint32_t declared;
    return state_level_for_mods(st, k, g, &declared);
}

uint32_t aw_xkb_state_key_get_one_sym(void *state, uint32_t keycode) {
    struct aw_xkb_state *st = state;
    if (!st || !st->km || keycode < AW_XKB_MIN_KC || keycode > AW_XKB_MAX_KC) return 0;
    const struct aw_xkb_key *k = &st->km->keys[keycode - AW_XKB_MIN_KC];
    if (!k->ngroups) return 0;
    uint32_t g = st->group % k->ngroups;
    uint32_t declared = 0;
    int level = state_level_for_mods(st, k, (int)g, &declared);
    if (level >= AW_XKB_LEVELS) level = 0;
    uint32_t ks = k->sym[g][level];
    /* Caps Lock uppercases the symbol when the key's type does not consume Lock (xkbcommon's
     * caps transformation, applied by xkb_state_key_get_syms since 1.10); for types that do
     * consume Lock the level already carries the capital, and an upper-case keysym is inert. */
    if ((st->dep | st->lat | st->lock) & M_LOCK && !(declared & M_LOCK) && keysym_is_lower(ks)) {
        const aw_keysym_case_t *c = keysym_case_entry(ks);
        if (c) ks = c->up;
    }
    return ks;
}

/* libX11's XkbToControl (state.c copies it verbatim): the character a Ctrl+key press becomes. */
static char keysym_to_control(char ch) {
    unsigned char c = (unsigned char)ch;
    if ((c >= '@' && c < 0x7f) || c == ' ') c &= 0x1f;
    else if (c == '2') c = 0;
    else if (c >= '3' && c <= '7') c -= ('3' - 0x1b);
    else if (c == '8') c = 0x7f;
    else if (c == '/') c = '_' & 0x1f;
    return (char)c;
}

int aw_xkb_state_key_get_utf8(void *state, uint32_t keycode, char *buf, size_t size) {
    struct aw_xkb_state *st = state;
    if (!st || !st->km || !buf || size < 2) {
        if (buf && size) buf[0] = 0;
        return 0;
    }
    *buf = 0;
    if (keycode < AW_XKB_MIN_KC || keycode > AW_XKB_MAX_KC) return 0;
    const struct aw_xkb_key *k = &st->km->keys[keycode - AW_XKB_MIN_KC];
    if (!k->ngroups) return 0;
    uint32_t g = st->group % k->ngroups;
    uint32_t declared = 0;
    int level = state_level_for_mods(st, k, (int)g, &declared);
    if (level >= AW_XKB_LEVELS) level = 0;
    uint32_t ks = k->sym[g][level];
    uint32_t ctrl = M_CONTROL, caps = M_LOCK;
    uint32_t mods = (st->dep | st->lat | st->lock) & M_REAL;
    /* Ctrl: with Control active and not consumed by the key's type, libxkbcommon looks through
     * every layout for an ASCII symbol at that layout's current level, so Ctrl+Q is ^Q whatever
     * the active layout is (state.c get_one_sym_for_string). */
    if ((mods & ctrl) && !(declared & ctrl) && (ks > 127 || !ks)) {
        for (uint32_t gi = 0; gi < k->ngroups; gi++) {
            int gl = state_key_level(st, k, (int)gi);
            if (gl < AW_XKB_LEVELS) {
                uint32_t gs = k->sym[gi][gl];
                if (gs && gs <= 127) {
                    ks = gs;
                    break;
                }
            }
        }
    }
    /* Caps Lock: with Lock active and not consumed by the key's type, uppercase the symbol */
    if ((mods & caps) && !(declared & caps) && keysym_is_lower(ks)) {
        const aw_keysym_case_t *c = keysym_case_entry(ks);
        if (c) ks = c->up;
    }
    uint32_t cp = ks ? aw_xkb_keysym_to_utf32(ks) : 0;
    if (!cp) {
        buf[0] = 0;
        return 0;
    }
    int n = aw_utf8_encode(cp, buf);
    buf[n] = 0;
    /* a one-byte ASCII result becomes its control character when Ctrl is active (xkbcommon's
     * ControlFallback, on by default: Ctrl+<KP_Divide> is ^_, Ctrl+Q is ^Q whatever the layout) */
    if (n == 1 && (unsigned char)buf[0] <= 127 && (mods & ctrl))
        buf[0] = keysym_to_control(buf[0]);
    return (int)strlen(buf);
}
