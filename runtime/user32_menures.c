/* anywin user32: menus from templates. LoadMenuA/W read an RT_MENU resource of a module and
 * LoadMenuIndirectA/W build the menu from a template in memory. Both template formats are parsed:
 *   standard (version 0): MENUITEMTEMPLATEHEADER {WORD version, WORD offset}, then per item
 *     WORD flags, WORD id (not for MF_POPUP), a NUL-terminated UTF-16 caption; MF_END (0x80) ends a
 *     level, and a popup's items follow its caption
 *   extended (version 1, MENUEX): {WORD version, WORD offset, DWORD helpid}, then per item DWORD type,
 *     DWORD state, DWORD id, WORD resinfo, the caption (WORD aligned), then DWORD alignment; a popup
 *     (resinfo & 1) is followed by a DWORD help id and its items; resinfo & 0x80 ends a level
 * Templates are UTF-16 in both A and W variants. The menu itself is the runtime's (menu.c), built
 * through the public item API, so the result behaves like a menu built by hand. */
#include "menu_int.h"

#define RT_MENU 4
#define ERR_RESOURCE_NAME_NOT_FOUND 1814
#define ERR_INVALID_PARAMETER 87

HMENU WINAPI __aw_user32_CreateMenu(void);
HMENU WINAPI __aw_user32_CreatePopupMenu(void);
BOOL WINAPI __aw_user32_DestroyMenu(HMENU);
BOOL WINAPI __aw_user32_AppendMenuW(HMENU, UINT, UINT_PTR, LPCWSTR);
BOOL WINAPI __aw_user32_InsertMenuItemW(HMENU, UINT, BOOL, const AW_MENUITEMINFOW *);

typedef struct {
    const uint8_t *base, *p, *end;
} tpl_reader;

static int rd_word(tpl_reader *r, WORD *v)
{
    if (r->p + 2 > r->end)
        return 0;
    memcpy(v, r->p, 2);
    r->p += 2;
    return 1;
}

static int rd_dword(tpl_reader *r, DWORD *v)
{
    if (r->p + 4 > r->end)
        return 0;
    memcpy(v, r->p, 4);
    r->p += 4;
    return 1;
}

/* a NUL-terminated UTF-16 string at the cursor, copied (the template may be unaligned) */
static WCHAR *rd_str(tpl_reader *r)
{
    const uint8_t *s = r->p;
    size_t n = 0;
    for (;;) {
        if (s + 2 * n + 2 > r->end)
            return NULL;
        WORD c;
        memcpy(&c, s + 2 * n, 2);
        if (!c)
            break;
        n++;
    }
    WCHAR *w = malloc((n + 1) * sizeof(WCHAR));
    if (!w)
        return NULL;
    memcpy(w, s, n * sizeof(WCHAR));
    w[n] = 0;
    r->p = s + 2 * n + 2;
    return w;
}

static void align(tpl_reader *r, size_t a)
{
    size_t off = (size_t)(r->p - r->base);
    off = (off + a - 1) & ~(a - 1);
    r->p = r->base + off;
}

/* MENU_ParseResource */
static int parse_std(tpl_reader *r, HMENU menu, int depth)
{
    if (depth > 32)
        return 0;
    for (;;) {
        WORD flags, id = 0;
        if (!rd_word(r, &flags))
            return 0;
        int end = (flags & MF_END) != 0;
        flags &= (WORD)~MF_END; /* same value as MF_HILITE */
        if (!(flags & MF_POPUP) && !rd_word(r, &id))
            return 0;
        WCHAR *str = rd_str(r);
        if (!str)
            return 0;
        BOOL ok;
        if (flags & MF_POPUP) {
            HMENU sub = __aw_user32_CreatePopupMenu();
            if (!sub || !parse_std(r, sub, depth + 1)) {
                if (sub)
                    __aw_user32_DestroyMenu(sub);
                free(str);
                return 0;
            }
            ok = __aw_user32_AppendMenuW(menu, flags, (UINT_PTR)sub, str);
        } else {
            /* "MENUITEM SEPARATOR" is an item with id 0 and an empty caption */
            if (!str[0] && !(flags & (MF_BITMAP | MF_OWNERDRAW)))
                flags |= MF_SEPARATOR;
            ok = __aw_user32_AppendMenuW(menu, flags, id, str[0] ? str : NULL);
        }
        free(str);
        if (!ok)
            return 0;
        if (end)
            return 1;
    }
}

/* MENUEX_ParseResource */
static int parse_ex(tpl_reader *r, HMENU menu, int depth)
{
    if (depth > 32)
        return 0;
    for (;;) {
        DWORD type, state, id, helpid;
        WORD resinfo;
        if (!rd_dword(r, &type) || !rd_dword(r, &state) || !rd_dword(r, &id) || !rd_word(r, &resinfo))
            return 0;
        align(r, 2);
        WCHAR *str = rd_str(r);
        if (!str)
            return 0;
        align(r, 4);
        AW_MENUITEMINFOW mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        mi.fMask = MIIM_STATE | MIIM_ID | MIIM_TYPE;
        mi.fType = type;
        mi.fState = state;
        mi.wID = id;
        mi.dwTypeDataW = str;
        if (resinfo & 1) { /* popup */
            if (!rd_dword(r, &helpid)) {
                free(str);
                return 0;
            }
            HMENU sub = __aw_user32_CreatePopupMenu();
            if (!sub || !parse_ex(r, sub, depth + 1)) {
                if (sub)
                    __aw_user32_DestroyMenu(sub);
                free(str);
                return 0;
            }
            mi.fMask |= MIIM_SUBMENU;
            mi.hSubMenu = sub;
        } else if (!str[0] && !(mi.fType & MFT_SEPARATOR)) {
            mi.fType |= MFT_SEPARATOR;
        }
        BOOL ok = __aw_user32_InsertMenuItemW(menu, (UINT)-1, TRUE, &mi);
        free(str);
        if (!ok)
            return 0;
        if (resinfo & MF_END)
            return 1;
    }
}

/* size bounds the template when it comes from a resource; an in-memory template is unbounded */
static HMENU load_template(const void *tpl, size_t size)
{
    if (!tpl) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return NULL;
    }
    tpl_reader r;
    r.base = r.p = tpl;
    r.end = r.base + size;
    WORD version, offset;
    if (!rd_word(&r, &version) || !rd_word(&r, &offset))
        return NULL;
    if (version > 1) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return NULL;
    }
    r.p += offset; /* version 0: offset 0; version 1: 4, past the help id */
    if (r.p > r.end)
        return NULL;
    HMENU menu = __aw_user32_CreateMenu();
    if (!menu)
        return NULL;
    int ok = version == 0 ? parse_std(&r, menu, 0) : parse_ex(&r, menu, 0);
    if (!ok) {
        __aw_user32_DestroyMenu(menu);
        return NULL;
    }
    return menu;
}

API(user32, HMENU, LoadMenuIndirectW, (const void *lpMenuTemplate))
{
    return load_template(lpMenuTemplate, (size_t)1 << 24);
}

API(user32, HMENU, LoadMenuIndirectA, (const void *lpMenuTemplate))
{
    return load_template(lpMenuTemplate, (size_t)1 << 24);
}

static HMENU load_menu(HINSTANCE inst, const void *name)
{
    uint32_t size = 0;
    const void *tpl = aw_find_resource(inst, (const void *)(uintptr_t)RT_MENU, name, &size);
    if (!tpl) {
        aw_set_last_error(ERR_RESOURCE_NAME_NOT_FOUND);
        return NULL;
    }
    return load_template(tpl, size);
}

API(user32, HMENU, LoadMenuW, (HINSTANCE hInstance, LPCWSTR lpMenuName))
{
    return load_menu(hInstance, lpMenuName);
}

/* an ANSI resource name is converted to UTF-16 (the runtime's ANSI charset is UTF-8) */
API(user32, HMENU, LoadMenuA, (HINSTANCE hInstance, LPCSTR lpMenuName))
{
    if (IS_INTRESOURCE(lpMenuName))
        return load_menu(hInstance, lpMenuName);
    WCHAR *w = aw_u2w(lpMenuName, -1);
    HMENU m = w ? load_menu(hInstance, w) : NULL;
    free(w);
    return m;
}
