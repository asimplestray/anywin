/* anywin - menu object model and item API (work package G subset, used by S6).
 * HMENUs are 1-based indices into a global table (they fit in 32 bits, as the contract requires).
 * Popup tracking (TrackPopupMenu) lives in menu_popup.c; the menu bar hooks are still deferred
 * (user32_nc.c provides weak no-op defaults). */
#include "menu_int.h"

static aw_menu **g_menus;
void aw_user_obj_count(int delta); /* user32_sys.c */
static int g_menus_n, g_menus_cap;

#define ITEM_TYPE_MASK (MFT_BITMAP | MFT_MENUBARBREAK | MFT_MENUBREAK | MFT_OWNERDRAW | MFT_RADIOCHECK | \
                        MFT_SEPARATOR | MFT_RIGHTJUSTIFY)
#define ITEM_STATE_MASK (MFS_CHECKED | MFS_GRAYED | MFS_HILITE | MFS_DEFAULT)

aw_menu *aw_menu_get(HMENU h)
{
    uintptr_t i = (uintptr_t)h;
    if (!i || i > (uintptr_t)g_menus_n)
        return NULL;
    aw_menu *m = g_menus[i - 1];
    return (m && m->magic == AW_MENU_MAGIC) ? m : NULL;
}

static HMENU menu_register_slot(aw_menu *m)
{
    int slot = -1;
    for (int i = 0; i < g_menus_n; i++)
        if (!g_menus[i]) {
            slot = i;
            break;
        }
    if (slot < 0) {
        if (g_menus_n == g_menus_cap) {
            int nc = g_menus_cap ? g_menus_cap * 2 : 64;
            aw_menu **nm = realloc(g_menus, (size_t)nc * sizeof *nm);
            if (!nm)
                return NULL;
            memset(nm + g_menus_cap, 0, (size_t)(nc - g_menus_cap) * sizeof *nm);
            g_menus = nm;
            g_menus_cap = nc;
        }
        slot = g_menus_n++;
    }
    g_menus[slot] = m;
    m->self = (HMENU)(uintptr_t)(slot + 1);
    return m->self;
}

static aw_menu *menu_new(int popup)
{
    aw_menu *m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    m->magic = AW_MENU_MAGIC;
    m->popup = popup;
    m->info.cbSize = sizeof(AW_MENUINFO);
    if (!menu_register_slot(m)) {
        free(m);
        return NULL;
    }
    aw_user_obj_count(1);
    return m;
}

static void menu_free(aw_menu *m)
{
    for (int i = 0; i < m->n; i++) {
        aw_mitem *it = &m->it[i];
        if (it->popup && it->sub) {
            aw_menu *sm = aw_menu_get(it->sub);
            if (sm)
                menu_free(sm);
        }
        free(it->text);
    }
    free(m->it);
    uintptr_t h = (uintptr_t)m->self;
    if (h && h <= (uintptr_t)g_menus_n)
        g_menus[h - 1] = NULL;
    aw_user_obj_count(-1);
    m->magic = 0;
    free(m);
}

static int menu_reserve(aw_menu *m, int n)
{
    if (n <= m->cap)
        return 1;
    int nc = m->cap ? m->cap * 2 : 8;
    while (nc < n)
        nc *= 2;
    aw_mitem *ni = realloc(m->it, (size_t)nc * sizeof *ni);
    if (!ni)
        return 0;
    m->it = ni;
    m->cap = nc;
    return 1;
}

static void item_set_text(aw_mitem *it, const WCHAR *s, int len)
{
    free(it->text);
    it->text = NULL;
    if (!s)
        return;
    if (len < 0)
        len = (int)aw_wcslen(s);
    it->text = malloc(((size_t)len + 1) * sizeof(WCHAR));
    if (!it->text)
        return;
    memcpy(it->text, s, (size_t)len * sizeof(WCHAR));
    it->text[len] = 0;
}

/* Inserts at pos (-1 or n = append), taking ownership of src->text on success only. */
static BOOL menu_insert(aw_menu *m, int pos, const aw_mitem *src)
{
    if (pos < 0 || pos > m->n)
        pos = m->n;
    if (!menu_reserve(m, m->n + 1))
        return FALSE;
    memmove(&m->it[pos + 1], &m->it[pos], (size_t)(m->n - pos) * sizeof *m->it);
    m->n++;
    m->it[pos] = *src;
    return TRUE;
}

/* Builds an item from MF_* flags. text is the caption for strings and popups, a bitmap handle for
 * MF_BITMAP and the item data for MF_OWNERDRAW (Windows overloads lpNewItem this way). */
static int item_from_flags(aw_mitem *it, UINT flags, UINT_PTR id, const void *text, int text_is_wide)
{
    memset(it, 0, sizeof *it);
    it->fType = flags & ITEM_TYPE_MASK;
    if (flags & (MF_GRAYED | MF_DISABLED)) it->fState |= MFS_GRAYED;
    if (flags & MF_CHECKED) it->fState |= MFS_CHECKED;
    if (flags & MF_HILITE) it->fState |= MFS_HILITE;
    if (flags & MF_DEFAULT) it->fState |= MFS_DEFAULT;
    if (flags & MF_POPUP) {
        it->popup = 1;
        it->sub = (HMENU)(uintptr_t)id;
        it->id = (UINT)id; /* Windows sets wID of a popup appended with MF_POPUP to the submenu handle */
        it->fType = flags & (MFT_MENUBARBREAK | MFT_MENUBREAK | MFT_RIGHTJUSTIFY);
        if (text)
            item_set_text(it, text_is_wide ? (const WCHAR *)text : NULL, -1);
        return 1;
    }
    if (flags & MF_SEPARATOR) {
        it->fType = MFT_SEPARATOR;
        return 1;
    }
    it->id = (UINT)id;
    if (flags & MF_BITMAP) {
        it->bmpItem = (HBITMAP)text;
        it->id = (UINT)id;
        return 1;
    }
    if (flags & MF_OWNERDRAW) {
        it->data = (ULONG_PTR)text;
        return 1;
    }
    if (text_is_wide)
        item_set_text(it, text ? (const WCHAR *)text : NULL, -1);
    return 1;
}

/* Finds an item as Windows does (MENU_FindItem): by position in hMenu itself, or by command id in
 * hMenu and, depth first, in its submenus; a popup item whose id matches is the fallback when no
 * command item has the id. *pm receives the menu holding the item. -1 if none. */
static int find_item_rec_depth(aw_menu *m, UINT item, UINT flags, aw_menu **pm, int depth)
{
    if (flags & MF_BYPOSITION) {
        *pm = m;
        return item < (UINT)m->n ? (int)item : -1;
    }
    aw_menu *fb = NULL;
    int fbpos = -1;
    for (int i = 0; i < m->n; i++) {
        aw_mitem *it = &m->it[i];
        if (it->popup) {
            aw_menu *sm = depth < 32 ? aw_menu_get(it->sub) : NULL;
            if (sm) {
                int p = find_item_rec_depth(sm, item, flags, pm, depth + 1);
                if (p >= 0)
                    return p;
            }
            if (it->id == item && !fb) {
                fb = m;
                fbpos = i;
            }
        } else if (it->id == item) {
            *pm = m;
            return i;
        }
    }
    *pm = fb;
    return fbpos;
}

static int find_item_rec(HMENU h, UINT item, UINT flags, aw_menu **pm)
{
    aw_menu *m = aw_menu_get(h);
    *pm = NULL;
    if (!m)
        return -1;
    int pos = find_item_rec_depth(m, item, flags, pm, 0);
    if (pos < 0)
        *pm = NULL;
    return pos;
}

static HMENU create_menu(int popup)
{
    aw_menu *m = menu_new(popup);
    return m ? m->self : NULL;
}

API(user32, HMENU, CreateMenu, (void)) { return create_menu(0); }
API(user32, HMENU, CreatePopupMenu, (void)) { return create_menu(1); }

API(user32, BOOL, DestroyMenu, (HMENU hMenu))
{
    aw_menu *m = aw_menu_get(hMenu);
    if (!m)
        return FALSE;
    menu_free(m);
    return TRUE;
}

API(user32, BOOL, IsMenu, (HMENU hMenu)) { return aw_menu_get(hMenu) != NULL; }

/* ---- insertion ------------------------------------------------------- */
static BOOL insert_flags(HMENU hMenu, int pos, UINT flags, UINT_PTR id, const void *text, int wide)
{
    aw_menu *m = aw_menu_get(hMenu);
    aw_mitem it;
    if (!m)
        return FALSE;
    item_from_flags(&it, flags, id, text, wide);
    if (it.popup && !aw_menu_get(it.sub)) {
        free(it.text);
        return FALSE;
    }
    if (!menu_insert(m, pos, &it)) {
        free(it.text);
        return FALSE;
    }
    return TRUE;
}

/* text must be converted to UTF-16 by the caller when ANSI */
static BOOL insert_at(HMENU hMenu, UINT position, UINT flags, UINT_PTR id, LPCSTR ansi, LPCWSTR wide, int is_wide)
{
    aw_menu *m = aw_menu_get(hMenu);
    if (!m)
        return FALSE;
    int pos;
    flags &= ~(UINT)MF_END; /* same bit as MF_HILITE in templates; not an item flag */
    if (flags & MF_BYPOSITION) {
        if (position == (UINT)-1) {
            pos = -1;
        } else if (position > (UINT)m->n) {
            return FALSE;
        } else {
            pos = (int)position;
        }
    } else {
        aw_menu *hm;
        pos = find_item_rec(hMenu, position, 0, &hm);
        if (pos < 0)
            pos = -1; /* not found: append */
        else
            hMenu = hm->self; /* inserted before the item, in the menu that holds it */
    }
    if (is_wide) {
        return insert_flags(hMenu, pos, flags, id, wide, 1);
    }
    WCHAR *w = NULL;
    const void *text = NULL;
    int wide_text = 0;
    if (ansi && !(flags & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR))) {
        w = aw_u2w(ansi, -1);
        text = w;
        wide_text = 1;
    } else {
        text = ansi;
    }
    BOOL ok = insert_flags(hMenu, pos, flags, id, text, wide_text);
    free(w);
    return ok;
}

API(user32, BOOL, AppendMenuA, (HMENU hMenu, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem))
{
    return insert_at(hMenu, (UINT)-1, uFlags | MF_BYPOSITION, uIDNewItem, lpNewItem, NULL, 0);
}

API(user32, BOOL, AppendMenuW, (HMENU hMenu, UINT uFlags, UINT_PTR uIDNewItem, LPCWSTR lpNewItem))
{
    return insert_at(hMenu, (UINT)-1, uFlags | MF_BYPOSITION, uIDNewItem, NULL, lpNewItem, 1);
}

API(user32, BOOL, InsertMenuA, (HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem))
{
    return insert_at(hMenu, uPosition, uFlags, uIDNewItem, lpNewItem, NULL, 0);
}

API(user32, BOOL, InsertMenuW, (HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCWSTR lpNewItem))
{
    return insert_at(hMenu, uPosition, uFlags, uIDNewItem, NULL, lpNewItem, 1);
}

/* ---- MENUITEMINFO ---------------------------------------------------------------------------
 * The structure is read and written only as far as its cbSize reaches: the current size, or the
 * size before hbmpItem was added (Windows 98 / NT 4 programs). Both sizes differ between x86 and
 * x64 (pointer members). Other sizes fail with ERROR_INVALID_PARAMETER, as on Windows. A and W
 * structures share the layout; only the caption's charset differs. */
#define MENUITEMINFO_V1_SIZE (offsetof(AW_MENUITEMINFOW, hbmpItem))
#define ERR_INVALID_PARAMETER_M 87
#define ERR_MENU_ITEM_NOT_FOUND 1456
#define IS_STRING_ITEM(t) (!((t) & (MFT_BITMAP | MFT_OWNERDRAW | MFT_SEPARATOR)))

/* copies the caller's structure into a full-size one; validates cbSize */
static BOOL mii_read(const void *in, AW_MENUITEMINFOW *out)
{
    const AW_MENUITEMINFOW *mi = in;
    if (!mi || (mi->cbSize != sizeof(AW_MENUITEMINFOW) && mi->cbSize != MENUITEMINFO_V1_SIZE)) {
        aw_set_last_error(ERR_INVALID_PARAMETER_M);
        return FALSE;
    }
    memset(out, 0, sizeof *out);
    memcpy(out, mi, mi->cbSize);
    return TRUE;
}

/* MENU_NormalizeMenuItemInfoStruct: rejects invalid fMask combinations and turns the old MIIM_TYPE
 * into MIIM_FTYPE plus MIIM_STRING or MIIM_BITMAP (the bitmap handle is then in dwTypeData) */
static BOOL mii_normalize(AW_MENUITEMINFOW *mi)
{
    if (((mi->fMask & MIIM_TYPE) && (mi->fMask & (MIIM_STRING | MIIM_FTYPE | MIIM_BITMAP))) ||
        ((mi->fMask & MIIM_FTYPE) && (mi->fType & MFT_BITMAP))) {
        aw_set_last_error(ERR_INVALID_PARAMETER_M);
        return FALSE;
    }
    if (mi->fMask & MIIM_TYPE) {
        mi->fMask |= MIIM_FTYPE;
        if (IS_STRING_ITEM(mi->fType)) {
            mi->fMask |= MIIM_STRING;
        } else if (mi->fType & MFT_BITMAP) {
            mi->fMask |= MIIM_BITMAP;
            mi->hbmpItem = (HBITMAP)(uintptr_t)(WORD)(uintptr_t)mi->dwTypeDataW;
        }
    }
    return TRUE;
}

/* SetMenuItemInfo_common: applies the members fMask names; text is the converted caption */
static BOOL mii_apply(aw_mitem *it, const AW_MENUITEMINFOW *mi, const WCHAR *text)
{
    UINT mask = mi->fMask;
    if ((mask & MIIM_SUBMENU) && mi->hSubMenu && !aw_menu_get(mi->hSubMenu)) {
        aw_set_last_error(ERR_INVALID_PARAMETER_M);
        return FALSE;
    }
    if (mask & MIIM_FTYPE)
        it->fType = (it->fType & ~(UINT)ITEM_TYPE_MASK) | (mi->fType & ITEM_TYPE_MASK & ~(UINT)MFT_BITMAP);
    if (mask & MIIM_STRING)
        item_set_text(it, text, -1);
    if (mask & MIIM_STATE)
        it->fState = mi->fState & ITEM_STATE_MASK;
    if (mask & MIIM_ID)
        it->id = mi->wID;
    if (mask & MIIM_SUBMENU) {
        it->sub = mi->hSubMenu;
        it->popup = mi->hSubMenu != NULL;
    }
    if (mask & MIIM_CHECKMARKS) {
        it->bmpChecked = mi->hbmpChecked;
        it->bmpUnchecked = mi->hbmpUnchecked;
    }
    if (mask & MIIM_DATA)
        it->data = mi->dwItemData;
    if (mask & MIIM_BITMAP)
        it->bmpItem = mi->hbmpItem;
    /* a string item with neither text nor bitmap is a separator */
    if (!it->text && IS_STRING_ITEM(it->fType) && !it->bmpItem && !it->popup)
        it->fType |= MFT_SEPARATOR;
    return TRUE;
}

/* the caption of an A or W structure (MIIM_STRING) as UTF-16; *owned is freed by the caller */
static const WCHAR *mii_text(const AW_MENUITEMINFOW *mi, int unicode, WCHAR **owned)
{
    *owned = NULL;
    if (!(mi->fMask & MIIM_STRING) || !mi->dwTypeDataW)
        return NULL;
    if (unicode)
        return mi->dwTypeDataW;
    *owned = aw_u2w((const char *)mi->dwTypeDataW, -1);
    return *owned;
}

static BOOL set_item_info(HMENU hMenu, UINT item, BOOL bypos, const void *lpmii, int unicode)
{
    AW_MENUITEMINFOW mi;
    if (!mii_read(lpmii, &mi) || !mii_normalize(&mi))
        return FALSE;
    aw_menu *m;
    int pos = find_item_rec(hMenu, item, bypos ? MF_BYPOSITION : 0, &m);
    if (pos < 0) {
        aw_set_last_error(ERR_MENU_ITEM_NOT_FOUND);
        return FALSE;
    }
    if ((mi.fMask & MIIM_SUBMENU) && mi.hSubMenu == m->self) {
        aw_set_last_error(ERR_INVALID_PARAMETER_M);
        return FALSE;
    }
    WCHAR *owned;
    const WCHAR *text = mii_text(&mi, unicode, &owned);
    BOOL ok = mii_apply(&m->it[pos], &mi, text);
    free(owned);
    return ok;
}

API(user32, BOOL, SetMenuItemInfoW, (HMENU hMenu, UINT uItem, BOOL fByPosition, const AW_MENUITEMINFOW *lpmii))
{
    return set_item_info(hMenu, uItem, fByPosition, lpmii, 1);
}

API(user32, BOOL, SetMenuItemInfoA, (HMENU hMenu, UINT uItem, BOOL fByPosition, const AW_MENUITEMINFOA *lpmii))
{
    return set_item_info(hMenu, uItem, fByPosition, lpmii, 0);
}

/* InsertMenuItem: a blank item goes before uItem (appended when there is no such item), then the
 * structure is applied to it as SetMenuItemInfo would */
static BOOL insert_item_info(HMENU hMenu, UINT item, BOOL bypos, const void *lpmii, int unicode)
{
    AW_MENUITEMINFOW mi;
    if (!mii_read(lpmii, &mi) || !mii_normalize(&mi))
        return FALSE;
    aw_menu *m = aw_menu_get(hMenu);
    if (!m)
        return FALSE;
    int pos;
    if (bypos) {
        pos = item >= (UINT)m->n ? -1 : (int)item; /* past the end appends */
    } else {
        aw_menu *hm;
        pos = find_item_rec(hMenu, item, 0, &hm);
        if (pos >= 0)
            m = hm;
    }
    if ((mi.fMask & MIIM_SUBMENU) && mi.hSubMenu == m->self) {
        aw_set_last_error(ERR_INVALID_PARAMETER_M);
        return FALSE;
    }
    aw_mitem it;
    memset(&it, 0, sizeof it);
    WCHAR *owned;
    const WCHAR *text = mii_text(&mi, unicode, &owned);
    BOOL ok = mii_apply(&it, &mi, text);
    free(owned);
    if (!ok)
        return FALSE;
    if (!menu_insert(m, pos, &it)) {
        free(it.text);
        return FALSE;
    }
    return TRUE;
}

API(user32, BOOL, InsertMenuItemW, (HMENU hMenu, UINT uItem, BOOL fByPosition, const AW_MENUITEMINFOW *lpmii))
{
    return insert_item_info(hMenu, uItem, fByPosition, lpmii, 1);
}

API(user32, BOOL, InsertMenuItemA, (HMENU hMenu, UINT uItem, BOOL fByPosition, const AW_MENUITEMINFOA *lpmii))
{
    return insert_item_info(hMenu, uItem, fByPosition, lpmii, 0);
}

/* GetMenuItemInfo_common */
static BOOL get_item_info(HMENU hMenu, UINT item, BOOL bypos, void *lpmii, int unicode)
{
    AW_MENUITEMINFOW mi;
    if (!mii_read(lpmii, &mi))
        return FALSE;
    aw_menu *m;
    int pos = find_item_rec(hMenu, item, bypos ? MF_BYPOSITION : 0, &m);
    if (pos < 0) {
        aw_set_last_error(ERR_MENU_ITEM_NOT_FOUND);
        return FALSE;
    }
    const aw_mitem *it = &m->it[pos];
    UINT type = it->fType & ITEM_TYPE_MASK;
    int want_text = (mi.fMask & (MIIM_TYPE | MIIM_STRING)) != 0;
    if (mi.fMask & MIIM_TYPE) {
        if (mi.fMask & (MIIM_STRING | MIIM_FTYPE | MIIM_BITMAP)) {
            aw_set_last_error(ERR_INVALID_PARAMETER_M);
            return FALSE;
        }
        mi.fType = type;
        if (it->bmpItem && (uintptr_t)it->bmpItem > 11 && it->bmpItem != HBMMENU_CALLBACK)
            mi.fType |= MFT_BITMAP;
        mi.hbmpItem = it->bmpItem;
        if (mi.fType & MFT_BITMAP) {
            mi.dwTypeDataW = (LPWSTR)it->bmpItem;
            mi.cch = 0;
            want_text = 0;
        } else if (mi.fType & (MFT_OWNERDRAW | MFT_SEPARATOR)) {
            mi.dwTypeDataW = NULL;
            mi.cch = 0;
            want_text = 0;
        }
    }
    if (want_text) {
        if (!it->text) {
            if (mi.dwTypeDataW && mi.cch) {
                if (unicode)
                    mi.dwTypeDataW[0] = 0;
                else
                    ((char *)mi.dwTypeDataW)[0] = 0;
            }
            mi.cch = 0;
        } else {
            UINT len;
            if (unicode) {
                len = (UINT)aw_wcslen(it->text);
                if (mi.dwTypeDataW && mi.cch) {
                    UINT n = len < mi.cch - 1 ? len : mi.cch - 1;
                    memcpy(mi.dwTypeDataW, it->text, (size_t)n * sizeof(WCHAR));
                    mi.dwTypeDataW[n] = 0;
                }
            } else {
                char *u = aw_w2u(it->text, -1);
                len = u ? (UINT)strlen(u) : 0;
                if (mi.dwTypeDataW && mi.cch) {
                    UINT n = len < mi.cch - 1 ? len : mi.cch - 1;
                    if (u)
                        memcpy(mi.dwTypeDataW, u, n);
                    ((char *)mi.dwTypeDataW)[n] = 0;
                }
                free(u);
            }
            /* a copied (maybe truncated) caption reports the copied length, otherwise the full one */
            if (mi.dwTypeDataW && mi.cch)
                mi.cch = mi.cch <= len + 1 ? mi.cch - 1 : len;
            else
                mi.cch = len;
        }
    }
    if (mi.fMask & MIIM_FTYPE)
        mi.fType = type;
    if (mi.fMask & MIIM_BITMAP)
        mi.hbmpItem = it->bmpItem;
    if (mi.fMask & MIIM_STATE)
        mi.fState = it->fState & ITEM_STATE_MASK;
    if (mi.fMask & MIIM_ID)
        mi.wID = it->id;
    mi.hSubMenu = (mi.fMask & MIIM_SUBMENU) && it->popup ? it->sub : NULL; /* always written */
    if (mi.fMask & MIIM_CHECKMARKS) {
        mi.hbmpChecked = it->bmpChecked;
        mi.hbmpUnchecked = it->bmpUnchecked;
    }
    if (mi.fMask & MIIM_DATA)
        mi.dwItemData = it->data;
    memcpy(lpmii, &mi, mi.cbSize);
    return TRUE;
}

API(user32, BOOL, GetMenuItemInfoW, (HMENU hMenu, UINT uItem, BOOL fByPosition, AW_MENUITEMINFOW *lpmii))
{
    return get_item_info(hMenu, uItem, fByPosition, lpmii, 1);
}

API(user32, BOOL, GetMenuItemInfoA, (HMENU hMenu, UINT uItem, BOOL fByPosition, AW_MENUITEMINFOA *lpmii))
{
    return get_item_info(hMenu, uItem, fByPosition, lpmii, 0);
}

/* GetMenuString: the caption's length without the terminator; 0 for items without text */
API(user32, int, GetMenuStringW, (HMENU hMenu, UINT uIDItem, LPWSTR lpString, int cchMax, UINT flags))
{
    if (lpString && cchMax > 0)
        lpString[0] = 0;
    aw_menu *m;
    int pos = find_item_rec(hMenu, uIDItem, flags, &m);
    if (pos < 0) {
        aw_set_last_error(ERR_MENU_ITEM_NOT_FOUND);
        return 0;
    }
    const WCHAR *t = m->it[pos].text;
    if (!t)
        return 0;
    int len = (int)aw_wcslen(t);
    if (!lpString || cchMax <= 0)
        return len;
    int n = len < cchMax - 1 ? len : cchMax - 1;
    memcpy(lpString, t, (size_t)n * sizeof(WCHAR));
    lpString[n] = 0;
    return n;
}

API(user32, int, GetMenuStringA, (HMENU hMenu, UINT uIDItem, LPSTR lpString, int cchMax, UINT flags))
{
    if (lpString && cchMax > 0)
        lpString[0] = 0;
    aw_menu *m;
    int pos = find_item_rec(hMenu, uIDItem, flags, &m);
    if (pos < 0) {
        aw_set_last_error(ERR_MENU_ITEM_NOT_FOUND);
        return 0;
    }
    const aw_mitem *it = &m->it[pos];
    if (!IS_STRING_ITEM(it->fType) || !it->text)
        return 0;
    char *u = aw_w2u(it->text, -1);
    if (!u)
        return 0;
    int len = (int)strlen(u);
    if (!lpString || cchMax <= 0) {
        free(u);
        return len;
    }
    int n = len < cchMax - 1 ? len : cchMax - 1;
    memcpy(lpString, u, (size_t)n);
    lpString[n] = 0;
    free(u);
    return n;
}

/* ---- default item ---------------------------------------------------------------------------- */
static UINT default_item(HMENU hMenu, UINT bypos, UINT flags, int depth)
{
    aw_menu *m = aw_menu_get(hMenu);
    if (!m)
        return (UINT)-1;
    int i = 0;
    while (i < m->n && !(m->it[i].fState & MFS_DEFAULT))
        i++;
    if (i >= m->n)
        return (UINT)-1;
    const aw_mitem *it = &m->it[i];
    if (!(flags & GMDI_USEDISABLED) && (it->fState & MFS_DISABLED))
        return (UINT)-1;
    if (it->popup && (flags & GMDI_GOINTOPOPUPS) && depth < 32) {
        UINT r = default_item(it->sub, bypos, flags, depth + 1);
        if (r != (UINT)-1)
            return r;
    }
    return bypos ? (UINT)i : it->id;
}

API(user32, UINT, GetMenuDefaultItem, (HMENU hMenu, UINT fByPos, UINT gmdiFlags))
{
    return default_item(hMenu, fByPos, gmdiFlags, 0);
}

/* one item at most is the default: the flag is cleared on the others; uItem -1 clears it */
API(user32, BOOL, SetMenuDefaultItem, (HMENU hMenu, UINT uItem, UINT fByPos))
{
    aw_menu *m = aw_menu_get(hMenu);
    if (!m)
        return FALSE;
    for (int i = 0; i < m->n; i++)
        m->it[i].fState &= ~(UINT)MFS_DEFAULT;
    if (uItem == (UINT)-1)
        return TRUE;
    if (fByPos) {
        if (uItem >= (UINT)m->n)
            return FALSE;
        m->it[uItem].fState |= MFS_DEFAULT;
        return TRUE;
    }
    for (int i = 0; i < m->n; i++)
        if (m->it[i].id == uItem) {
            m->it[i].fState |= MFS_DEFAULT;
            return TRUE;
        }
    return FALSE;
}

/* ---- modification / removal ------------------------------------------ */
static BOOL modify_at(HMENU hMenu, UINT position, UINT flags, UINT_PTR id, const void *text, int wide)
{
    aw_menu *m;
    int pos = find_item_rec(hMenu, position, flags & MF_BYPOSITION, &m);
    if (pos < 0)
        return FALSE;
    aw_mitem it;
    if (!item_from_flags(&it, flags, id, text, wide))
        return FALSE;
    if (it.popup && !aw_menu_get(it.sub)) {
        free(it.text);
        return FALSE;
    }
    /* the old item (its caption and, for DeleteMenu-like replacement, not its submenu) is released */
    free(m->it[pos].text);
    m->it[pos] = it;
    return TRUE;
}

API(user32, BOOL, ModifyMenuA, (HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCSTR lpNewItem))
{
    if (uFlags & (MF_BITMAP | MF_OWNERDRAW | MF_SEPARATOR) || !lpNewItem)
        return modify_at(hMenu, uPosition, uFlags, uIDNewItem, lpNewItem, 0);
    WCHAR *w = aw_u2w(lpNewItem, -1);
    BOOL ok = modify_at(hMenu, uPosition, uFlags, uIDNewItem, w, 1);
    free(w);
    return ok;
}

API(user32, BOOL, ModifyMenuW, (HMENU hMenu, UINT uPosition, UINT uFlags, UINT_PTR uIDNewItem, LPCWSTR lpNewItem))
{
    return modify_at(hMenu, uPosition, uFlags, uIDNewItem, lpNewItem, 1);
}

static BOOL remove_at(HMENU hMenu, UINT position, UINT flags, int destroy_sub)
{
    aw_menu *m;
    int pos = find_item_rec(hMenu, position, flags, &m);
    if (pos < 0)
        return FALSE;
    aw_mitem *it = &m->it[pos];
    if (destroy_sub && it->popup && it->sub) {
        aw_menu *sm = aw_menu_get(it->sub);
        if (sm)
            menu_free(sm);
    }
    free(it->text);
    memmove(&m->it[pos], &m->it[pos + 1], (size_t)(m->n - pos - 1) * sizeof *m->it);
    m->n--;
    return TRUE;
}

API(user32, BOOL, RemoveMenu, (HMENU hMenu, UINT uPosition, UINT uFlags)) { return remove_at(hMenu, uPosition, uFlags, 0); }
API(user32, BOOL, DeleteMenu, (HMENU hMenu, UINT uPosition, UINT uFlags)) { return remove_at(hMenu, uPosition, uFlags, 1); }

/* ---- queries and state ----------------------------------------------- */
API(user32, int, GetMenuItemCount, (HMENU hMenu))
{
    aw_menu *m = aw_menu_get(hMenu);
    return m ? m->n : -1;
}

API(user32, UINT, GetMenuItemID, (HMENU hMenu, int nPos))
{
    aw_menu *m = aw_menu_get(hMenu);
    if (!m || nPos < 0 || nPos >= m->n || m->it[nPos].popup)
        return (UINT)-1;
    return m->it[nPos].id;
}

API(user32, HMENU, GetSubMenu, (HMENU hMenu, int nPos))
{
    aw_menu *m = aw_menu_get(hMenu);
    if (!m || nPos < 0 || nPos >= m->n || !m->it[nPos].popup)
        return NULL;
    return aw_menu_get(m->it[nPos].sub) ? m->it[nPos].sub : NULL;
}

API(user32, UINT, GetMenuState, (HMENU hMenu, UINT uId, UINT uFlags))
{
    aw_menu *m;
    int pos = find_item_rec(hMenu, uId, uFlags, &m);
    if (pos < 0)
        return (UINT)-1;
    aw_mitem *it = &m->it[pos];
    UINT r = 0;
    if (it->fState & MFS_GRAYED) r |= MF_GRAYED | MF_DISABLED;
    if (it->fState & MFS_CHECKED) r |= MF_CHECKED;
    if (it->fState & MFS_HILITE) r |= MF_HILITE;
    if (it->fState & MFS_DEFAULT) r |= MF_DEFAULT;
    if (it->popup) r |= MF_POPUP;
    if (it->fType & MFT_SEPARATOR) r |= MF_SEPARATOR;
    if (it->fType & MFT_MENUBARBREAK) r |= MF_MENUBARBREAK;
    if (it->fType & MFT_MENUBREAK) r |= MF_MENUBREAK;
    return r;
}

/* sets the enable/check bits of an item; returns the previous MF_* state or -1 */
static UINT set_state_bits(HMENU hMenu, UINT uId, UINT uFlags, UINT bits, int enable_mode)
{
    aw_menu *m;
    int pos = find_item_rec(hMenu, uId, uFlags, &m);
    if (pos < 0)
        return (UINT)-1;
    aw_mitem *it = &m->it[pos];
    UINT prev = (it->fState & MFS_GRAYED) ? MF_GRAYED : MF_ENABLED;
    if (bits == MFS_CHECKED)
        prev = (it->fState & MFS_CHECKED) ? MF_CHECKED : MF_UNCHECKED;
    if (enable_mode == 1)
        it->fState |= bits;
    else if (enable_mode == 0)
        it->fState &= ~bits;
    return prev;
}

API(user32, DWORD, CheckMenuItem, (HMENU hMenu, UINT uIDCheckItem, UINT uCheck))
{
    return set_state_bits(hMenu, uIDCheckItem, uCheck & MF_BYPOSITION, MFS_CHECKED, (uCheck & MF_CHECKED) ? 1 : 0);
}

API(user32, BOOL, EnableMenuItem, (HMENU hMenu, UINT uIDEnableItem, UINT uEnable))
{
    int on = (uEnable & (MF_GRAYED | MF_DISABLED)) ? 1 : 0;
    return (BOOL)set_state_bits(hMenu, uIDEnableItem, uEnable & MF_BYPOSITION, MFS_GRAYED, on);
}
