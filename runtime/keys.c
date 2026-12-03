/* Key translation shared by the platform backends: keysym -> VK_*, evdev -> PC set-1 scancode,
 * keysym -> text.  See keys.h.  Pure functions, no platform state. */
#include "keys.h"

int aw_vk_of_keysym(uint32_t ks, int *ext) {
    *ext = 0;
    if (ks >= 'a' && ks <= 'z') return (int)ks - 32;
    if ((ks >= 'A' && ks <= 'Z') || (ks >= '0' && ks <= '9')) return (int)ks;
    if (ks >= 0xffb0 && ks <= 0xffb9) return 0x60 + (int)(ks - 0xffb0);
    if (ks >= 0xffbe && ks <= 0xffd5) return 0x70 + (int)(ks - 0xffbe);
    switch (ks) {
    case ' ': case 0xff80: return 0x20;
    case ';': return 0xBA;
    case '=': return 0xBB;
    case ',': return 0xBC;
    case '-': return 0xBD;
    case '.': return 0xBE;
    case '/': return 0xBF;
    case '`': return 0xC0;
    case '[': return 0xDB;
    case '\\': return 0xDC;
    case ']': return 0xDD;
    case '\'': return 0xDE;
    case 0xff08: return 0x08;
    case 0xff09: case 0xfe20: return 0x09;
    case 0xff0d: return 0x0D;
    case 0xff8d: *ext = 1; return 0x0D;
    case 0xff1b: return 0x1B;
    case 0xff13: return 0x13;
    case 0xff14: return 0x91;
    case 0xff61: *ext = 1; return 0x2C;
    case 0xff7f: *ext = 1; return 0x90;
    case 0xffe5: return 0x14;
    case 0xffe1: case 0xffe2: return 0x10;
    case 0xffe3: return 0x11;
    case 0xffe4: *ext = 1; return 0x11;
    case 0xffe9: case 0xffe7: case 0xffe8: return 0x12;
    case 0xffea: *ext = 1; return 0x12;
    case 0xffeb: return 0x5B;
    case 0xffec: *ext = 1; return 0x5C;
    case 0xff67: *ext = 1; return 0x5D;
    case 0xff50: case 0xff95: *ext = 1; return 0x24;
    case 0xff51: case 0xff96: *ext = 1; return 0x25;
    case 0xff52: case 0xff97: *ext = 1; return 0x26;
    case 0xff53: case 0xff98: *ext = 1; return 0x27;
    case 0xff54: case 0xff99: *ext = 1; return 0x28;
    case 0xff55: case 0xff9a: *ext = 1; return 0x21;
    case 0xff56: case 0xff9b: *ext = 1; return 0x22;
    case 0xff57: case 0xff9c: *ext = 1; return 0x23;
    case 0xff9d: return 0x0C;
    case 0xff63: case 0xff9e: *ext = 1; return 0x2D;
    case 0xffff: case 0xff9f: *ext = 1; return 0x2E;
    case 0xffaa: return 0x6A;
    case 0xffab: return 0x6B;
    case 0xffac: return 0x6C;
    case 0xffad: return 0x6D;
    case 0xffae: return 0x6E;
    case 0xffaf: *ext = 1; return 0x6F;
    default: return 0;
    }
}

/* PC set-1 scancode (0x100 = extended, the E0 prefix) of an evdev keycode.  Linux keycodes are evdev
 * codes; 1..88 are the set-1 codes of the main block, the rest (arrows, the navigation block, right
 * Ctrl/Alt, ...) need this table. */
int aw_scancode_of_evdev(unsigned ev) {
    if (ev >= 1 && ev <= 88)
        return ev == 69 ? 0x145 : (int)ev; /* Num Lock is reported as an extended 0x45 */
    if (ev >= 183 && ev <= 194)            /* F13..F24 */
        return ev == 194 ? 0x76 : 0x64 + (int)(ev - 183);
    switch (ev) {
    case 89:  return 0x73;  /* KEY_RO (ABNT2 "/?", JIS "\\_") */
    case 92:  return 0x79;  /* henkan */
    case 93:  return 0x70;  /* katakana/hiragana */
    case 94:  return 0x7B;  /* muhenkan */
    case 96:  return 0x11C; /* keypad Enter */
    case 97:  return 0x11D; /* right Ctrl */
    case 98:  return 0x135; /* keypad / */
    case 99:  return 0x137; /* Print Screen */
    case 100: return 0x138; /* right Alt / AltGr */
    case 102: return 0x147; /* Home */
    case 103: return 0x148; /* Up */
    case 104: return 0x149; /* Page Up */
    case 105: return 0x14B; /* Left */
    case 106: return 0x14D; /* Right */
    case 107: return 0x14F; /* End */
    case 108: return 0x150; /* Down */
    case 109: return 0x151; /* Page Down */
    case 110: return 0x152; /* Insert */
    case 111: return 0x153; /* Delete */
    case 113: return 0x120; /* mute */
    case 114: return 0x12E; /* volume down */
    case 115: return 0x130; /* volume up */
    case 116: return 0x15E; /* power */
    case 117: return 0x59;  /* keypad = */
    case 119: return 0x45;  /* Pause (WM_KEYDOWN reports 0x45 without the extended bit) */
    case 121: return 0x7E;  /* keypad , (ABNT2 keypad ".") */
    case 122: return 0x72;  /* hangeul */
    case 123: return 0x71;  /* hanja */
    case 124: return 0x7D;  /* yen */
    case 125: return 0x15B; /* left Windows */
    case 126: return 0x15C; /* right Windows */
    case 127: return 0x15D; /* menu (Apps) */
    case 128: return 0x168; /* browser stop */
    case 140: return 0x121; /* calculator */
    case 142: return 0x15F; /* sleep */
    case 143: return 0x163; /* wake */
    case 155: return 0x16C; /* mail */
    case 156: return 0x166; /* favorites */
    case 157: return 0x16B; /* my computer */
    case 158: return 0x16A; /* browser back */
    case 159: return 0x169; /* browser forward */
    case 163: return 0x119; /* next track */
    case 164: return 0x122; /* play/pause */
    case 165: return 0x110; /* previous track */
    case 166: return 0x124; /* stop */
    case 172: return 0x132; /* browser home */
    case 173: return 0x167; /* browser refresh */
    case 217: return 0x165; /* browser search */
    case 226: return 0x16D; /* media select */
    default:  return 0;
    }
}

/* Virtual key by position for keys whose keysym has no VK of its own (non-ASCII characters and dead
 * keys of a national layout, e.g. "ç" and the dead acute on ABNT2): the VK_OEM_* a Windows layout
 * gives the key at that position. */
int aw_oem_vk_of_scancode(int sc) {
    switch (sc) {
    case 0x0C: return 0xBD; case 0x0D: return 0xBB; case 0x1A: return 0xDB; case 0x1B: return 0xDD;
    case 0x27: return 0xBA; case 0x28: return 0xDE; case 0x29: return 0xC0; case 0x2B: return 0xDC;
    case 0x33: return 0xBC; case 0x34: return 0xBE; case 0x35: return 0xBF; case 0x56: return 0xE2;
    case 0x73: return 0xC1; case 0x7E: return 0xC2;
    default:   return 0;
    }
}

/* evdev keycode -> VK for keys that must work even without a layout that names them (the navigation
 * block, modifiers, function keys), used when the keysym gives nothing. */
int aw_vk_from_evdev(unsigned ev) {
    static const struct { unsigned ev; int vk; } t[] = {
        {1, 0x1B}, {2, '1'}, {3, '2'}, {4, '3'}, {5, '4'}, {6, '5'}, {7, '6'}, {8, '7'}, {9, '8'},
        {10, '9'}, {11, '0'}, {12, 0xBD}, {13, 0xBB}, {14, 0x08}, {15, 0x09}, {16, 'Q'}, {17, 'W'},
        {18, 'E'}, {19, 'R'}, {20, 'T'}, {21, 'Y'}, {22, 'U'}, {23, 'I'}, {24, 'O'}, {25, 'P'},
        {26, 0xDB}, {27, 0xDD}, {28, 0x0D}, {29, 0x11}, {30, 'A'}, {31, 'S'}, {32, 'D'}, {33, 'F'},
        {34, 'G'}, {35, 'H'}, {36, 'J'}, {37, 'K'}, {38, 'L'}, {39, 0xBA}, {40, 0xDE}, {41, 0xC0},
        {42, 0x10}, {43, 0xDC}, {44, 'Z'}, {45, 'X'}, {46, 'C'}, {47, 'V'}, {48, 'B'}, {49, 'N'},
        {50, 'M'}, {51, 0xBC}, {52, 0xBE}, {53, 0xBF}, {54, 0x10}, {55, 0x6A}, {56, 0x12}, {57, 0x20},
        {58, 0x14}, {59, 0x70}, {60, 0x71}, {61, 0x72}, {62, 0x73}, {63, 0x74}, {64, 0x75}, {65, 0x76},
        {66, 0x77}, {67, 0x78}, {68, 0x79}, {69, 0x90}, {70, 0x91}, {71, 0x67}, {72, 0x68}, {73, 0x69},
        {74, 0x6D}, {75, 0x64}, {76, 0x65}, {77, 0x66}, {78, 0x6B}, {79, 0x61}, {80, 0x62}, {81, 0x63},
        {82, 0x60}, {83, 0x6E}, {87, 0x7A}, {88, 0x5C}, {96, 0x0D}, {97, 0x11}, {98, 0x6F}, {99, 0x2C},
        {100, 0x12}, {102, 0x24}, {103, 0x26}, {104, 0x21}, {105, 0x25}, {106, 0x27}, {107, 0x23},
        {108, 0x28}, {109, 0x22}, {110, 0x2D}, {111, 0x2E}, {119, 0x13}, {125, 0x5B}, {126, 0x5C},
        {127, 0x5D}, {183, 0x7C}, {184, 0x7D}, {185, 0x7E}, {186, 0x7F}, {187, 0x80}, {188, 0x81},
        {189, 0x82}, {190, 0x83}, {191, 0x84}, {192, 0x85}, {193, 0x86}, {194, 0x87},
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        if (t[i].ev == ev) return t[i].vk;
    return 0;
}

size_t aw_utf8_encode(uint32_t cp, char *o) {
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xc0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xe0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        o[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    o[0] = (char)(0xf0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
    o[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

/* UTF-8 text a key press produces (control characters included), "" if none. */
void aw_key_text(uint32_t ks, int ctrl, char out[8]) {
    uint32_t cp = 0;
    out[0] = 0;
    if (ks == 0xff08) cp = '\b';
    else if (ks == 0xff09) cp = '\t';
    else if (ks == 0xff0d || ks == 0xff8d) cp = '\r';
    else if (ks == 0xff1b) cp = 0x1b;
    else if (ks == 0xff80) cp = ' ';
    else if (ks >= 0xffb0 && ks <= 0xffb9) cp = '0' + (ks - 0xffb0);
    else if (ks == 0xffaa) cp = '*';
    else if (ks == 0xffab) cp = '+';
    else if (ks == 0xffad) cp = '-';
    else if (ks == 0xffae) cp = '.';
    else if (ks == 0xffaf) cp = '/';
    else if (ks < 0x100) cp = ks >= 0x20 && ks != 0x7f ? ks : 0;
    else if (ks >= 0x01000000 && ks <= 0x0110ffff) cp = ks - 0x01000000;
    if (!cp) return;
    if (ctrl && ((cp >= 0x40 && cp <= 0x5f) || (cp >= 0x61 && cp <= 0x7a))) cp &= 0x1f;
    out[aw_utf8_encode(cp, out)] = 0;
}
