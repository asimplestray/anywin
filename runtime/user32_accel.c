/* anywin user32: keyboard accelerator tables.
 *
 * CreateAcceleratorTableA/W copy an ACCEL array, LoadAcceleratorsA/W read an RT_ACCELERATOR
 * resource (8-byte entries: WORD fVirt, WORD key, WORD cmd, WORD pad; 0x80 in fVirt marks the last
 * one), CopyAcceleratorTableA/W return the entries, and TranslateAcceleratorA/W turn a matching
 * WM_KEYDOWN / WM_SYSKEYDOWN / WM_CHAR / WM_SYSCHAR into WM_COMMAND (or WM_SYSCOMMAND), as
 * Wine's translate_accelerator does: a virtual-key entry needs exactly its Shift / Ctrl / Alt
 * state, a character entry matches WM_CHAR with the same Alt state; a command that is a grayed item
 * of the window's menu is swallowed without a command. ACCEL is 6 bytes with a pad after fVirt
 * (key at offset 2) on x86 and x64 alike. The A and W variants differ only in how a character
 * key is converted (the runtime's ANSI charset is UTF-8, so ASCII keys are unchanged). */
#include "user32_int.h"

#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_INVALID_ACCEL_HANDLE 1403
#define ERR_INVALID_WINDOW_HANDLE 1400
#define ERR_RESOURCE_NAME_NOT_FOUND 1814
#define RT_ACCEL 9

#define A_FVIRTKEY 0x01
#define A_FNOINVERT 0x02
#define A_FSHIFT 0x04
#define A_FCONTROL 0x08
#define A_FALT 0x10

typedef struct {
    BYTE fVirt;
    WORD key;
    WORD cmd;
} ACCEL_W;
_Static_assert(sizeof(ACCEL_W) == 6 && offsetof(ACCEL_W, key) == 2, "ACCEL layout");

#define ACCEL_MAGIC 0x4c434341u
struct accel_table {
    uint32_t magic;
    int count;
    ACCEL_W entries[];
};

extern SHORT WINAPI __aw_user32_GetKeyState(int vk);
extern HMENU WINAPI __aw_user32_GetMenu(HWND h);
extern UINT WINAPI __aw_user32_GetMenuState(HMENU, UINT, UINT);
extern BOOL WINAPI __aw_user32_IsIconic(HWND h);
extern BOOL WINAPI __aw_user32_IsWindowEnabled(HWND h);
extern HWND WINAPI __aw_user32_GetCapture(void);
extern LONG WINAPI __aw_user32_GetWindowLongW(HWND h, int idx);
extern LRESULT WINAPI __aw_user32_SendMessageW(HWND, UINT, WPARAM, LPARAM);
extern BOOL WINAPI __aw_user32_IsWindow(HWND h);

static struct accel_table *table_of(HACCEL h)
{
    struct accel_table *t = (struct accel_table *)h;
    if (!t || t->magic != ACCEL_MAGIC)
        return NULL;
    return t;
}

static struct accel_table *table_new(int count)
{
    struct accel_table *t = malloc(sizeof *t + (size_t)count * sizeof(ACCEL_W));
    if (!t) {
        aw_set_last_error(ERR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    t->magic = ACCEL_MAGIC;
    t->count = count;
    return t;
}

static HACCEL create_table(const ACCEL_W *entries, int count, int ansi)
{
    if (count <= 0 || !entries) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return NULL;
    }
    struct accel_table *t = table_new(count);
    if (!t)
        return NULL;
    for (int i = 0; i < count; i++) {
        t->entries[i].fVirt = entries[i].fVirt & 0x7f;
        t->entries[i].key = entries[i].key;
        t->entries[i].cmd = entries[i].cmd;
        if (ansi && !(entries[i].fVirt & A_FVIRTKEY))
            t->entries[i].key &= 0xff; /* a single-byte character */
    }
    return (HACCEL)t;
}

API(user32, HACCEL, CreateAcceleratorTableW, (const ACCEL_W *entries, int count))
{
    return create_table(entries, count, 0);
}

API(user32, HACCEL, CreateAcceleratorTableA, (const ACCEL_W *entries, int count))
{
    return create_table(entries, count, 1);
}

API(user32, BOOL, DestroyAcceleratorTable, (HACCEL table))
{
    struct accel_table *t = table_of(table);
    if (!t) {
        aw_set_last_error(ERR_INVALID_ACCEL_HANDLE);
        return FALSE;
    }
    t->magic = 0;
    free(t);
    return TRUE;
}

/* the number of entries, or as many as fit copied to dst */
static int copy_table(HACCEL src, ACCEL_W *dst, int n)
{
    struct accel_table *t = table_of(src);
    if (!t) {
        aw_set_last_error(ERR_INVALID_ACCEL_HANDLE);
        return 0;
    }
    if (!dst)
        return t->count;
    if (n > t->count)
        n = t->count;
    if (n < 0)
        n = 0;
    memcpy(dst, t->entries, (size_t)n * sizeof(ACCEL_W));
    return n;
}

API(user32, int, CopyAcceleratorTableW, (HACCEL src, ACCEL_W *dst, int n)) { return copy_table(src, dst, n); }
API(user32, int, CopyAcceleratorTableA, (HACCEL src, ACCEL_W *dst, int n)) { return copy_table(src, dst, n); }

/* RT_ACCELERATOR: 8-byte entries up to and including the one with 0x80 in fVirt */
static HACCEL load_table(HINSTANCE inst, const void *name)
{
    uint32_t size = 0;
    const uint8_t *res = aw_find_resource(inst, (const void *)(uintptr_t)RT_ACCEL, name, &size);
    if (!res) {
        aw_set_last_error(ERR_RESOURCE_NAME_NOT_FOUND);
        return NULL;
    }
    int count = 0;
    while ((uint32_t)(count + 1) * 8 <= size) {
        WORD f;
        memcpy(&f, res + count * 8, 2);
        count++;
        if (f & 0x80)
            break;
    }
    if (!count) {
        aw_set_last_error(ERR_RESOURCE_NAME_NOT_FOUND);
        return NULL;
    }
    struct accel_table *t = table_new(count);
    if (!t)
        return NULL;
    for (int i = 0; i < count; i++) {
        WORD f, key, cmd;
        memcpy(&f, res + i * 8, 2);
        memcpy(&key, res + i * 8 + 2, 2);
        memcpy(&cmd, res + i * 8 + 4, 2);
        t->entries[i].fVirt = (BYTE)(f & 0x7f);
        t->entries[i].key = key;
        t->entries[i].cmd = cmd;
    }
    return (HACCEL)t;
}

API(user32, HACCEL, LoadAcceleratorsW, (HINSTANCE inst, LPCWSTR name))
{
    return load_table(inst, name);
}

API(user32, HACCEL, LoadAcceleratorsA, (HINSTANCE inst, LPCSTR name))
{
    if (IS_INTRESOURCE(name))
        return load_table(inst, name);
    WCHAR *w = aw_u2w(name, -1);
    HACCEL h = w ? load_table(inst, w) : NULL;
    free(w);
    return h;
}

/* one entry against one message; returns 1 when it matched (the message is then consumed) */
static int try_entry(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, const ACCEL_W *e)
{
    if (wp != e->key)
        return 0;
    int mask = 0;
    if (__aw_user32_GetKeyState(0x11 /* VK_CONTROL */) & 0x8000)
        mask |= A_FCONTROL;
    if (__aw_user32_GetKeyState(0x12 /* VK_MENU */) & 0x8000)
        mask |= A_FALT;
    if (__aw_user32_GetKeyState(0x10 /* VK_SHIFT */) & 0x8000)
        mask |= A_FSHIFT;
    int found = 0;
    if (message == WM_CHAR || message == WM_SYSCHAR) {
        if (!(e->fVirt & A_FVIRTKEY) && (mask & A_FALT) == (e->fVirt & A_FALT))
            found = 1;
    } else if (e->fVirt & A_FVIRTKEY) {
        if (mask == (e->fVirt & (A_FSHIFT | A_FCONTROL | A_FALT)))
            found = 1;
    } else if (!(lp & 0x01000000) && (e->fVirt & A_FALT) && (lp & 0x20000000)) {
        found = 1; /* Alt+character entry seen as a WM_SYSKEYDOWN */
    }
    if (!found)
        return 0;
    /* the command of a grayed item of the window's menu, or of a minimized window's menu, is not
     * sent; WM_INITMENU lets the program update the menu first */
    int send = 1;
    LONG style = (LONG)__aw_user32_GetWindowLongW(hwnd, GWL_STYLE);
    HMENU menu = (style & WS_CHILD) ? NULL : __aw_user32_GetMenu(hwnd);
    if (menu && __aw_user32_GetMenuState(menu, e->cmd, MF_BYCOMMAND) != (UINT)-1) {
        if (__aw_user32_GetCapture() || !__aw_user32_IsWindowEnabled(hwnd)) {
            send = 0;
        } else {
            __aw_user32_SendMessageW(hwnd, WM_INITMENU, (WPARAM)menu, 0);
            UINT st = __aw_user32_GetMenuState(menu, e->cmd, MF_BYCOMMAND);
            if (__aw_user32_IsIconic(hwnd) || (st != (UINT)-1 && (st & (MF_GRAYED | MF_DISABLED))))
                send = 0;
        }
    }
    if (send)
        __aw_user32_SendMessageW(hwnd, WM_COMMAND, 0x10000 | e->cmd, 0);
    return 1;
}

static int translate(HWND hwnd, HACCEL table, const MSG *msg, int ansi)
{
    if (!msg) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    UINT m = msg->message;
    if (m != WM_KEYDOWN && m != WM_SYSKEYDOWN && m != WM_CHAR && m != WM_SYSCHAR)
        return 0;
    struct accel_table *t = table_of(table);
    if (!t) {
        aw_set_last_error(ERR_INVALID_ACCEL_HANDLE);
        return 0;
    }
    if (!__aw_user32_IsWindow(hwnd)) {
        aw_set_last_error(ERR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    WPARAM wp = msg->wParam;
    if (ansi && (m == WM_CHAR || m == WM_SYSCHAR))
        wp = (wp & 0xff) | (wp & ~(WPARAM)0xffff); /* single-byte character; ASCII is the same in UTF-16 */
    for (int i = 0; i < t->count; i++)
        if (try_entry(hwnd, m, wp, msg->lParam, &t->entries[i]))
            return 1;
    return 0;
}

API(user32, int, TranslateAcceleratorW, (HWND hwnd, HACCEL table, const MSG *msg))
{
    return translate(hwnd, table, msg, 0);
}

API(user32, int, TranslateAcceleratorA, (HWND hwnd, HACCEL table, const MSG *msg))
{
    return translate(hwnd, table, msg, 1);
}
