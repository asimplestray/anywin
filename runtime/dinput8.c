/* dinput8: DirectInput 8 with the system keyboard and mouse.
 *
 * IDirectInput8A/W enumerates and creates two devices, GUID_SysKeyboard and GUID_SysMouse
 * (no game controllers: there is no host joystick backend). An IDirectInputDevice8A/W supports what
 * games use from them:
 *   - SetDataFormat with any DIDATAFORMAT (c_dfDIKeyboard, c_dfDIMouse, c_dfDIMouse2 or a custom one):
 *     each format object is matched to a device object by GUID, type and instance, as DirectInput does;
 *   - GetDeviceState (immediate data) and GetDeviceData (buffered data, DIPROP_BUFFERSIZE, DIGDD_PEEK);
 *   - relative mouse axes (or absolute, DIPROP_AXISMODE / DIDF_ABSAXIS), the wheel as the Z axis;
 *   - SetEventNotification, SetCooperativeLevel, Acquire / Unacquire, GetCapabilities,
 *     GetDeviceInfo, EnumObjects, GetObjectInfo and the common properties.
 * Force feedback and action maps are not supported (DIERR_UNSUPPORTED).
 *
 * The data comes from the same X events as the window messages: user32_rawinput.c calls
 * aw_dinput_feed() with each key, button, wheel and motion event (motion as a relative delta, from
 * the pointer's previous position). A keyboard key is its DIK code: the PC set-1 scancode, plus 0x80
 * for an extended (E0) key. A mouse acquired in exclusive mode while its window is in the foreground
 * keeps the pointer at the window's center, so the motion is not stopped by the screen edges. When the
 * program loses the keyboard focus, held keys and buttons are released; when it gets the focus back
 * (or a grab such as the window manager's Alt+Tab ends), the keys the keyboard no longer holds are
 * released, since their releases went to another window. */
#include "user32_int.h"
#include <pthread.h>

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID_S;

#define DI_OK 0
#define DI_NOEFFECT 1
#define DI_BUFFEROVERFLOW 1
#define DIERR_NOTACQUIRED 0x8007000Cu
#define DIERR_NOTINITIALIZED 0x80070015u
#define DIERR_ACQUIRED 0x800700AAu
#define DIERR_OBJECTNOTFOUND 0x80070002u
#define DIERR_NOTBUFFERED 0x80040207u
#define DIERR_DEVICENOTREG 0x80040154u
#define DIERR_NOAGGREGATION 0x80040110u
#define DIERR_OLDDIRECTINPUTVERSION 0x8007047Eu
#define DIERR_BETADIRECTINPUTVERSION 0x80070481u
#define DIERR_UNSUPPORTED 0x80004001u
#define E_NOINTERFACE 0x80004002u
#define E_POINTER 0x80004003u
#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000Eu

#define DIDFT_RELAXIS 0x01u
#define DIDFT_ABSAXIS 0x02u
#define DIDFT_AXIS 0x03u
#define DIDFT_PSHBUTTON 0x04u
#define DIDFT_TGLBUTTON 0x08u
#define DIDFT_BUTTON 0x0Cu
#define DIDFT_POV 0x10u
#define DIDFT_ANYINSTANCE 0xFFFFu
#define DIDFT_INSTANCE(t) (((t) >> 8) & 0xFFFFu)
#define DIDFT_MAKEINSTANCE(n) ((uint32_t)(n) << 8)
#define DIDF_ABSAXIS 1u
#define DIGDD_PEEK 1u
#define DIPH_DEVICE 0
#define DIPH_BYOFFSET 1
#define DIPH_BYID 2
#define DISCL_EXCLUSIVE 1u
#define DISCL_NONEXCLUSIVE 2u
#define DISCL_FOREGROUND 4u
#define DISCL_BACKGROUND 8u
#define DIDOI_ASPECTPOSITION 0x100u
#define DIDC_ATTACHED 1u
#define DIDC_EMULATED 4u
#define DI8DEVTYPE_MOUSE 0x12u
#define DI8DEVTYPE_KEYBOARD 0x13u
#define DEVTYPE_MOUSE (DI8DEVTYPE_MOUSE | (2u << 8))       /* DI8DEVTYPEMOUSE_TRADITIONAL */
#define DEVTYPE_KEYBOARD (DI8DEVTYPE_KEYBOARD | (4u << 8)) /* DI8DEVTYPEKEYBOARD_PCENH */

static const GUID_S IID_IUnknown_ = {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_S IID_IDirectInput8A_ = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
static const GUID_S IID_IDirectInput8W_ = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
static const GUID_S IID_IDirectInputDevice8A_ = {0x54D41080, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};
static const GUID_S IID_IDirectInputDevice8W_ = {0x54D41081, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};
static const GUID_S GUID_SysMouse_ = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_SysKeyboard_ = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_SysMouseEm_ = {0x6F1D2B80, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_SysMouseEm2_ = {0x6F1D2B81, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_SysKeyboardEm_ = {0x6F1D2B82, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_SysKeyboardEm2_ = {0x6F1D2B83, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_XAxis_ = {0xA36D02E0, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_YAxis_ = {0xA36D02E1, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_ZAxis_ = {0xA36D02E2, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_Button_ = {0xA36D02F0, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S GUID_Key_ = {0x55728220, 0xD33C, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};

static int guid_eq(const GUID_S *a, const GUID_S *b) { return a && b && !memcmp(a, b, sizeof *a); }

extern BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);
extern int WINAPI __aw_user32_GetKeyNameTextW(LONG lparam, WCHAR *buf, int n);
void aw_rawinput_warp(int x, int y);

/* ---- device objects ----------------------------------------------------------------------------- */
enum { KIND_KEYBOARD, KIND_MOUSE };
#define MOUSE_BUTTONS 8
#define MAX_OBJS 256

typedef struct {
    const GUID_S *guid;
    uint32_t type;  /* DIDFT_* type bits | DIDFT_MAKEINSTANCE(instance) */
    const char *name;
} OBJ;

static OBJ g_kbd_objs[MAX_OBJS], g_mouse_objs[3 + MOUSE_BUTTONS];
static int g_kbd_n;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static char g_key_names[MAX_OBJS][32];

static void objs_init(void)
{
    for (int dik = 1; dik < MAX_OBJS; dik++) {
        LONG lp = (LONG)(((dik & 0x7F) << 16) | ((dik & 0x80) ? (1 << 24) : 0));
        WCHAR w[32];
        int n = __aw_user32_GetKeyNameTextW(lp, w, 32);
        if (n <= 0)
            continue; /* no key at this scancode */
        for (int i = 0; i < n && i < 31; i++)
            g_key_names[dik][i] = w[i] < 0x80 ? (char)w[i] : '?';
        g_kbd_objs[g_kbd_n++] = (OBJ){&GUID_Key_, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(dik), g_key_names[dik]};
    }
    static const char *const bnames[MOUSE_BUTTONS] = {"Button 0", "Button 1", "Button 2", "Button 3",
                                                      "Button 4", "Button 5", "Button 6", "Button 7"};
    g_mouse_objs[0] = (OBJ){&GUID_XAxis_, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(0), "X-axis"};
    g_mouse_objs[1] = (OBJ){&GUID_YAxis_, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(1), "Y-axis"};
    g_mouse_objs[2] = (OBJ){&GUID_ZAxis_, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(2), "Wheel"};
    for (int i = 0; i < MOUSE_BUTTONS; i++)
        g_mouse_objs[3 + i] = (OBJ){&GUID_Button_, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(3 + i), bnames[i]};
}

/* ---- devices --------------------------------------------------------------------------------------- */
typedef struct {
    uint32_t ofs, data, time, seq;
} EVT;

typedef struct dev {
    const void *vtbl;
    LONG refs;
    int wide, kind;
    struct dev *next;
    /* data format: device object -> offset in the program's data (-1: not in the format) */
    int have_format, abs_axes;
    uint32_t data_size;
    int map[MAX_OBJS];
    /* state */
    int acquired, hides, state_logged, raw_ref; /* raw_ref: counted in aw_raw_motion_need */ /* hides: an exclusive mouse, counted in aw_cursor_force_hidden */
    DWORD coop;
    HWND hwnd;
    HANDLE event;
    uint8_t keys[MAX_OBJS];
    uint8_t buttons[MOUSE_BUTTONS];
    LONG axis[3];      /* relative: accumulated since the last GetDeviceState; absolute: position */
    /* buffered data */
    EVT *buf;
    uint32_t buf_size, buf_head, buf_count;
    int overflow;
} DEV;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static DEV *g_devs;
static uint32_t g_seq;

static const OBJ *dev_objs(const DEV *d, int *n)
{
    *n = d->kind == KIND_KEYBOARD ? g_kbd_n : 3 + MOUSE_BUTTONS;
    return d->kind == KIND_KEYBOARD ? g_kbd_objs : g_mouse_objs;
}

static int obj_index_by_instance(const DEV *d, uint32_t inst)
{
    int n;
    const OBJ *o = dev_objs(d, &n);
    for (int i = 0; i < n; i++)
        if (DIDFT_INSTANCE(o[i].type) == inst)
            return i;
    return -1;
}

/* the device object a DIPROPHEADER / GetObjectInfo request names, -1 if none */
static int obj_by_how(const DEV *d, DWORD obj, DWORD how)
{
    int n;
    const OBJ *o = dev_objs(d, &n);
    for (int i = 0; i < n; i++) {
        if (how == DIPH_BYOFFSET && d->have_format && d->map[i] >= 0 && (DWORD)d->map[i] == obj)
            return i;
        if (how == DIPH_BYID && (o[i].type & 0x00FFFFFFu) == (obj & 0x00FFFFFFu))
            return i;
    }
    return -1;
}

/* one input change of object i, under g_mu */
static void dev_event(DEV *d, int i, uint32_t data, uint32_t time)
{
    if (!d->acquired || !d->have_format || d->map[i] < 0 || !d->buf_size) {
        if (aw_debug && d->kind == KIND_KEYBOARD && data)
            aw_log("dinput8: key %#x not buffered for %p (acquired %d format %d mapped %d buffer %u)", i, (void *)d,
                   d->acquired, d->have_format, d->have_format ? d->map[i] : -1, d->buf_size);
        return;
    }
    if (d->buf_count == d->buf_size) {
        d->overflow = 1;
        d->buf_head = (d->buf_head + 1) % d->buf_size; /* the oldest event is lost */
        d->buf_count--;
    }
    EVT *e = &d->buf[(d->buf_head + d->buf_count) % d->buf_size];
    e->ofs = (uint32_t)d->map[i];
    e->data = data;
    e->time = time;
    e->seq = ++g_seq;
    d->buf_count++;
}

/* Called by user32_rawinput.c for each key, button, wheel and motion event (dx, dy: the pointer's
 * movement), and for the loss of the keyboard focus (PEV_FOCUSOUT: everything is released). */
void aw_dinput_feed(const aw_plat_event *ev, int dx, int dy)
{
    if (!g_devs)
        return;
    int warp = 0, wx = 0, wy = 0;
    HANDLE events[16];
    int nev = 0;
    uint8_t held[512];
    if (ev->type == PEV_KEYMAP)
        plat_keymap_held(held);
    pthread_mutex_lock(&g_mu);
    for (DEV *d = g_devs; d; d = d->next) {
        int changed = 0;
        if (ev->type == PEV_KEYMAP) { /* release the keys the keyboard no longer holds */
            if (d->kind == KIND_KEYBOARD)
                for (int i = 0; i < g_kbd_n; i++) {
                    uint32_t dik = DIDFT_INSTANCE(g_kbd_objs[i].type);
                    int sc = (int)(dik & 0x7F) | ((dik & 0x80) ? 0x100 : 0);
                    if (d->keys[dik] && !held[sc]) {
                        TRACE("dinput8: key %#x released while unfocused\n", dik);
                        d->keys[dik] = 0;
                        dev_event(d, i, 0, ev->time);
                        changed = 1;
                    }
                }
        } else if (ev->type == PEV_FOCUSOUT) {
            if (d->kind == KIND_KEYBOARD) {
                for (int i = 0; i < g_kbd_n; i++) {
                    uint32_t dik = DIDFT_INSTANCE(g_kbd_objs[i].type);
                    if (d->keys[dik]) {
                        d->keys[dik] = 0;
                        dev_event(d, i, 0, ev->time);
                        changed = 1;
                    }
                }
            } else {
                for (int b = 0; b < MOUSE_BUTTONS; b++)
                    if (d->buttons[b]) {
                        d->buttons[b] = 0;
                        dev_event(d, 3 + b, 0, ev->time);
                        changed = 1;
                    }
            }
        } else if (d->kind == KIND_KEYBOARD && (ev->type == PEV_KEYDOWN || ev->type == PEV_KEYUP)) {
            uint32_t dik = (uint32_t)(ev->scancode & 0x7F) | ((ev->scancode & 0x100) ? 0x80u : 0);
            uint8_t v = ev->type == PEV_KEYDOWN ? 0x80 : 0;
            if (dik && d->keys[dik] != v) { /* auto-repeat is not a change */
                d->keys[dik] = v;
                int i = obj_index_by_instance(d, dik);
                if (i >= 0)
                    dev_event(d, i, v, ev->time);
                changed = 1;
            }
        } else if (d->kind == KIND_MOUSE) {
            /* device motion while one of our windows has the focus (a background device: always) */
            int motion = (ev->type == PEV_MOTION || (ev->type == PEV_RAWMOTION && (ev->win || (d->coop & DISCL_BACKGROUND))));
            if (motion && (dx || dy)) {
                ITRACE("dinput: mouse %p motion %d,%d (event %d)", (void *)d, dx, dy, ev->type);
                d->axis[0] += dx;
                d->axis[1] += dy;
                if (dx)
                    dev_event(d, 0, (uint32_t)(d->abs_axes ? d->axis[0] : dx), ev->time);
                if (dy)
                    dev_event(d, 1, (uint32_t)(d->abs_axes ? d->axis[1] : dy), ev->time);
                changed = 1;
            } else if (ev->type == PEV_WHEEL && !ev->wheel_horizontal) {
                d->axis[2] += ev->wheel_delta;
                dev_event(d, 2, (uint32_t)(d->abs_axes ? d->axis[2] : ev->wheel_delta), ev->time);
                changed = 1;
            } else if (ev->type == PEV_BUTTONDOWN || ev->type == PEV_BUTTONUP) {
                /* X: 1 left, 2 middle, 3 right, 4 X1, 5 X2 -> DirectInput 0 left, 1 right, 2 middle, 3, 4 */
                static const int map[6] = {-1, 0, 2, 1, 3, 4};
                int b = ev->button >= 1 && ev->button <= 5 ? map[ev->button] : -1;
                uint8_t v = ev->type == PEV_BUTTONDOWN ? 0x80 : 0;
                if (b >= 0 && d->buttons[b] != v) {
                    d->buttons[b] = v;
                    dev_event(d, 3 + b, v, ev->time);
                    changed = 1;
                }
            }
            /* exclusive mouse in the foreground: the pointer stays at the window's center */
            if (ev->type == PEV_MOTION && d->acquired && (d->coop & DISCL_EXCLUSIVE) && d->hwnd) {
                aw_win *w = aw_win_from_hwnd(d->hwnd);
                aw_win *top = w ? aw_top_ancestor(w) : NULL;
                if (top && top->active && !top->destroyed) {
                    int cx = (int)(top->rect.left + top->rect.right) / 2, cy = (int)(top->rect.top + top->rect.bottom) / 2;
                    if (ev->root_x != cx || ev->root_y != cy) {
                        warp = 1;
                        wx = cx;
                        wy = cy;
                    }
                }
            }
        }
        if (changed && d->acquired && d->event && nev < 16)
            events[nev++] = d->event;
    }
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < nev; i++)
        __aw_kernel32_SetEvent(events[i]);
    if (warp)
        aw_rawinput_warp(wx, wy);
}

/* ---- IDirectInputDevice8 ------------------------------------------------------------------------------ */
static void cursor_hide(struct dev *d, int hide);
static ULONG ref_inc(LONG *r) { return (ULONG)__atomic_add_fetch(r, 1, __ATOMIC_ACQ_REL); }
static LONG ref_dec(LONG *r) { return __atomic_sub_fetch(r, 1, __ATOMIC_ACQ_REL); }

static HRESULT WINAPI dev_qi(DEV *d, const GUID_S *iid, void **out)
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!iid)
        return E_INVALIDARG;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, d->wide ? &IID_IDirectInputDevice8W_ : &IID_IDirectInputDevice8A_)) {
        ref_inc(&d->refs);
        *out = d;
        return DI_OK;
    }
    return E_NOINTERFACE;
}

static ULONG WINAPI dev_addref(DEV *d) { return ref_inc(&d->refs); }

static ULONG WINAPI dev_release(DEV *d)
{
    LONG r = ref_dec(&d->refs);
    if (r)
        return (ULONG)r;
    pthread_mutex_lock(&g_mu);
    for (DEV **p = &g_devs; *p; p = &(*p)->next)
        if (*p == d) {
            *p = d->next;
            break;
        }
    pthread_mutex_unlock(&g_mu);
    cursor_hide(d, 0);
    if (d->raw_ref)
        aw_raw_motion_need(-1);
    free(d->buf);
    free(d);
    return 0;
}

/* DIDEVCAPS: dwSize, dwFlags, dwDevType, dwAxes, dwButtons, dwPOVs, then force-feedback fields */
static HRESULT WINAPI dev_GetCapabilities(DEV *d, DWORD *caps)
{
    if (!caps || (caps[0] != 44 && caps[0] != 24))
        return E_INVALIDARG;
    DWORD size = caps[0];
    memset(caps, 0, size);
    caps[0] = size;
    caps[1] = DIDC_ATTACHED | DIDC_EMULATED;
    caps[2] = d->kind == KIND_KEYBOARD ? DEVTYPE_KEYBOARD : DEVTYPE_MOUSE;
    caps[3] = d->kind == KIND_KEYBOARD ? 0 : 3;
    caps[4] = d->kind == KIND_KEYBOARD ? (DWORD)g_kbd_n : MOUSE_BUTTONS;
    return DI_OK;
}

/* DIDEVICEOBJECTINSTANCE{A,W}: dwSize, guidType, dwOfs, dwType, dwFlags, tszName[260],
 * then dwFFMaxForce, dwFFForceResolution, wCollectionNumber, wDesignatorIndex, wUsagePage, wUsage,
 * dwDimension, wExponent, wReserved. */
static void fill_objinst(const DEV *d, int i, uint8_t *p, DWORD size)
{
    int n;
    const OBJ *o = &dev_objs(d, &n)[i];
    memset(p, 0, size);
    *(DWORD *)p = size;
    memcpy(p + 4, o->guid, 16);
    *(DWORD *)(p + 20) = d->have_format && d->map[i] >= 0 ? (DWORD)d->map[i]
                         : d->kind == KIND_KEYBOARD     ? DIDFT_INSTANCE(o->type)
                         : i < 3                         ? (DWORD)i * 4
                                                         : 12 + (DWORD)(i - 3);
    *(DWORD *)(p + 24) = o->type;
    *(DWORD *)(p + 28) = (o->type & DIDFT_AXIS) ? DIDOI_ASPECTPOSITION : 0;
    if (d->wide) {
        WCHAR *w = (WCHAR *)(p + 32);
        for (int k = 0; o->name[k] && k < 259; k++)
            w[k] = (WCHAR)(unsigned char)o->name[k];
    } else {
        snprintf((char *)p + 32, 260, "%s", o->name);
    }
    uint8_t *tail = p + 32 + (d->wide ? 520 : 260);
    if (size >= (DWORD)(tail - p) + 16) {
        *(uint16_t *)(tail + 12) = 1; /* wUsagePage: generic desktop / keyboard */
        *(uint16_t *)(tail + 14) = d->kind == KIND_KEYBOARD ? (uint16_t)DIDFT_INSTANCE(o->type)
                                   : i < 3                  ? (uint16_t)(0x30 + i)
                                                            : (uint16_t)(i - 2);
        if (d->kind == KIND_KEYBOARD || i >= 3)
            *(uint16_t *)(tail + 12) = d->kind == KIND_KEYBOARD ? 7 : 9;
    }
}

static DWORD objinst_size(const DEV *d) { return d->wide ? 576 : 316; }

typedef BOOL(WINAPI *enumobj_cb)(const void *inst, void *ref);

static HRESULT WINAPI dev_EnumObjects(DEV *d, enumobj_cb cb, void *ref, DWORD flags)
{
    if (!cb)
        return E_INVALIDARG;
    int n;
    const OBJ *o = dev_objs(d, &n);
    uint8_t buf[576];
    for (int i = 0; i < n; i++) {
        uint32_t t = flags & 0xFF; /* DIDFT_ALL = 0: every object */
        if (t && !(o[i].type & t))
            continue;
        fill_objinst(d, i, buf, objinst_size(d));
        if (!cb(buf, ref))
            break;
    }
    return DI_OK;
}

static HRESULT WINAPI dev_GetObjectInfo(DEV *d, uint8_t *out, DWORD obj, DWORD how)
{
    if (!out || (*(DWORD *)out != objinst_size(d) && *(DWORD *)out != (d->wide ? 556u : 296u)))
        return E_INVALIDARG;
    int i = obj_by_how(d, obj, how);
    if (i < 0)
        return DIERR_OBJECTNOTFOUND;
    fill_objinst(d, i, out, *(DWORD *)out);
    return DI_OK;
}

/* DIPROPHEADER: dwSize, dwHeaderSize, dwObj, dwHow; DIPROPDWORD adds dwData, DIPROPSTRING wsz[260] */
static uintptr_t prop_id(const GUID_S *g) { return (uintptr_t)g; }

static HRESULT WINAPI dev_GetProperty(DEV *d, const GUID_S *prop, DWORD *ph)
{
    if (!ph || ph[1] != 16)
        return E_INVALIDARG;
    pthread_mutex_lock(&g_mu);
    HRESULT r = DI_OK;
    switch (prop_id(prop)) {
    case 1: /* DIPROP_BUFFERSIZE */
        ph[4] = d->buf_size;
        break;
    case 2: /* DIPROP_AXISMODE */
        ph[4] = d->abs_axes ? 1 : 0;
        break;
    case 3: { /* DIPROP_GRANULARITY */
        int i = ph[3] == DIPH_DEVICE ? -1 : obj_by_how(d, ph[2], ph[3]);
        if (d->kind != KIND_MOUSE || i < 0 || i > 2)
            r = DIERR_UNSUPPORTED;
        else
            ph[4] = i == 2 ? 120 : 1; /* WHEEL_DELTA */
        break;
    }
    case 13: /* DIPROP_INSTANCENAME */
    case 14: /* DIPROP_PRODUCTNAME */
    case 26: { /* DIPROP_TYPENAME */
        const char *s = d->kind == KIND_KEYBOARD ? "Keyboard" : "Mouse";
        WCHAR *w = (WCHAR *)(ph + 4);
        memset(w, 0, 520);
        for (int k = 0; s[k]; k++)
            w[k] = (WCHAR)s[k];
        break;
    }
    case 20: { /* DIPROP_KEYNAME */
        int i = d->kind == KIND_KEYBOARD ? obj_by_how(d, ph[2], ph[3]) : -1;
        if (i < 0) {
            r = DIERR_OBJECTNOTFOUND;
            break;
        }
        WCHAR *w = (WCHAR *)(ph + 4);
        memset(w, 0, 520);
        for (int k = 0; g_kbd_objs[i].name[k] && k < 259; k++)
            w[k] = (WCHAR)(unsigned char)g_kbd_objs[i].name[k];
        break;
    }
    case 23: { /* DIPROP_SCANCODE */
        int i = d->kind == KIND_KEYBOARD ? obj_by_how(d, ph[2], ph[3]) : -1;
        if (i < 0) {
            r = DIERR_OBJECTNOTFOUND;
            break;
        }
        uint32_t dik = DIDFT_INSTANCE(g_kbd_objs[i].type);
        ph[4] = (dik & 0x7F) | ((dik & 0x80) ? 0xE000u : 0);
        break;
    }
    default:
        r = DIERR_UNSUPPORTED;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

static HRESULT WINAPI dev_SetProperty(DEV *d, const GUID_S *prop, const DWORD *ph)
{
    if (!ph || ph[1] != 16)
        return E_INVALIDARG;
    HRESULT r = DI_OK;
    pthread_mutex_lock(&g_mu);
    switch (prop_id(prop)) {
    case 1: { /* DIPROP_BUFFERSIZE */
        if (d->acquired) {
            r = DIERR_ACQUIRED;
            break;
        }
        uint32_t n = ph[4] > 4096 ? 4096 : ph[4];
        EVT *b = n ? calloc(n, sizeof *b) : NULL;
        if (n && !b) {
            r = E_OUTOFMEMORY;
            break;
        }
        free(d->buf);
        d->buf = b;
        d->buf_size = n;
        d->buf_head = d->buf_count = 0;
        d->overflow = 0;
        break;
    }
    case 2: /* DIPROP_AXISMODE */
        if (d->acquired)
            r = DIERR_ACQUIRED;
        else
            d->abs_axes = ph[4] == 1;
        break;
    default:
        r = DIERR_UNSUPPORTED;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* An exclusive mouse hides the pointer over the program's windows while it is acquired, as Windows
 * does: the program draws its own cursor from the relative motion. */
static void cursor_hide(DEV *d, int hide)
{
    if (d->hides == hide)
        return;
    d->hides = hide;
    __atomic_add_fetch(&aw_cursor_force_hidden, hide ? 1 : -1, __ATOMIC_ACQ_REL);
    aw_win *w = d->hwnd ? aw_win_from_hwnd(d->hwnd) : NULL;
    if (w && !w->destroyed)
        aw_apply_cursor(w);
}

static HRESULT WINAPI dev_Acquire(DEV *d)
{
    if (!d->have_format)
        return E_INVALIDARG;
    pthread_mutex_lock(&g_mu);
    HRESULT r = d->acquired ? DI_NOEFFECT : DI_OK;
    if (!d->acquired) {
        d->acquired = 1;
        d->axis[0] = d->axis[1] = d->axis[2] = 0;
        /* keys already held stay unreported until they change, as on Windows */
    }
    int hide = d->kind == KIND_MOUSE && (d->coop & DISCL_EXCLUSIVE);
    pthread_mutex_unlock(&g_mu);
    TRACE("dinput8: Acquire %s %p coop=%#x buffer=%u\n", d->kind == KIND_KEYBOARD ? "keyboard" : "mouse", (void *)d,
          d->coop, d->buf_size);
    if (hide)
        cursor_hide(d, 1);
    if (d->kind == KIND_MOUSE && !d->raw_ref) {
        d->raw_ref = 1;
        aw_raw_motion_need(1);
    }
    return r;
}

static HRESULT WINAPI dev_Unacquire(DEV *d)
{
    pthread_mutex_lock(&g_mu);
    HRESULT r = d->acquired ? DI_OK : DI_NOEFFECT;
    d->acquired = 0;
    pthread_mutex_unlock(&g_mu);
    cursor_hide(d, 0);
    if (d->raw_ref) {
        d->raw_ref = 0;
        aw_raw_motion_need(-1);
    }
    return r;
}

static HRESULT WINAPI dev_GetDeviceState(DEV *d, DWORD size, uint8_t *data)
{
    if (!data)
        return E_POINTER;
    pthread_mutex_lock(&g_mu);
    if (!d->acquired) {
        pthread_mutex_unlock(&g_mu);
        return DIERR_NOTACQUIRED;
    }
    if (size != d->data_size) {
        pthread_mutex_unlock(&g_mu);
        return E_INVALIDARG;
    }
    if (aw_debug && !d->state_logged) {
        d->state_logged = 1;
        aw_log("dinput8: GetDeviceState %s %p size %u (first call)", d->kind == KIND_KEYBOARD ? "keyboard" : "mouse",
               (void *)d, size);
    }
    memset(data, 0, size);
    int n;
    const OBJ *o = dev_objs(d, &n);
    for (int i = 0; i < n; i++) {
        int ofs = d->map[i];
        if (ofs < 0)
            continue;
        if (o[i].type & DIDFT_AXIS) {
            if ((uint32_t)ofs + 4 <= size)
                memcpy(data + ofs, &d->axis[i], 4);
        } else if ((uint32_t)ofs < size) {
            data[ofs] = d->kind == KIND_KEYBOARD ? d->keys[DIDFT_INSTANCE(o[i].type)] : d->buttons[i - 3];
        }
    }
    if (d->kind == KIND_MOUSE)
        ITRACE("dinput: GetDeviceState mouse %p -> %ld,%ld buttons %d%d", (void *)d, (long)d->axis[0], (long)d->axis[1], d->buttons[0] != 0, d->buttons[1] != 0);
    if (d->kind == KIND_MOUSE && !d->abs_axes)
        d->axis[0] = d->axis[1] = d->axis[2] = 0; /* relative data: the motion since the last call */
    pthread_mutex_unlock(&g_mu);
    return DI_OK;
}

/* DIDEVICEOBJECTDATA (x64): dwOfs, dwData, dwTimeStamp, dwSequence, UINT_PTR uAppData (24 bytes);
 * the DirectInput 3 layout (16 bytes) has no uAppData. */
static HRESULT WINAPI dev_GetDeviceData(DEV *d, DWORD objsize, uint8_t *out, DWORD *inout, DWORD flags)
{
    ITRACE("dinput: GetDeviceData %s %p want %u", d->kind == KIND_MOUSE ? "mouse" : "keyboard", (void *)d, inout ? (unsigned)*inout : 0);
    /* DIDEVICEOBJECTDATA (24 bytes, x86 20: a UINT_PTR uAppData ends it) or the 16-byte DX3 one */
    if (!inout || (objsize != (DWORD)(16 + sizeof(void *) + (sizeof(void *) == 8 ? 4 : 0)) && objsize != 16))
        return E_INVALIDARG;
    pthread_mutex_lock(&g_mu);
    if (!d->acquired) {
        pthread_mutex_unlock(&g_mu);
        return DIERR_NOTACQUIRED;
    }
    if (!d->buf_size) {
        pthread_mutex_unlock(&g_mu);
        return DIERR_NOTBUFFERED;
    }
    uint32_t want = *inout, n = d->buf_count < want ? d->buf_count : want;
    for (uint32_t k = 0; out && k < n; k++) {
        const EVT *e = &d->buf[(d->buf_head + k) % d->buf_size];
        uint8_t *p = out + (size_t)k * objsize;
        memset(p, 0, objsize);
        memcpy(p, e, 16);
    }
    if (!(flags & DIGDD_PEEK)) {
        d->buf_head = (d->buf_head + n) % d->buf_size;
        d->buf_count -= n;
    }
    *inout = n;
    if (aw_debug && out && !(flags & DIGDD_PEEK))
        for (uint32_t k = 0; k < n; k++) {
            const uint8_t *p = out + (size_t)k * objsize;
            aw_log("dinput8: GetDeviceData %s %p ofs=%#x data=%#x", d->kind == KIND_KEYBOARD ? "keyboard" : "mouse",
                   (void *)d, *(const uint32_t *)p, *(const uint32_t *)(p + 4));
        }
    HRESULT r = d->overflow ? DI_BUFFEROVERFLOW : DI_OK;
    if (!(flags & DIGDD_PEEK))
        d->overflow = 0;
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* DIDATAFORMAT (x64): dwSize, dwObjSize, dwFlags, dwDataSize, dwNumObjs, rgodf;
 * DIOBJECTDATAFORMAT: const GUID *pguid, dwOfs, dwType, dwFlags (24 bytes) */
typedef struct {
    DWORD size, objsize, flags, datasize, numobjs;
    AW_PAD64(pad)
    const uint8_t *objs;
} DATAFORMAT_L;

static HRESULT WINAPI dev_SetDataFormat(DEV *d, const DATAFORMAT_L *f)
{
    if (!f || f->size != sizeof *f || f->objsize != (sizeof(void *) == 8 ? 24 : 16) || (f->numobjs && !f->objs))
        return E_INVALIDARG;
    pthread_mutex_lock(&g_mu);
    if (d->acquired) {
        pthread_mutex_unlock(&g_mu);
        return DIERR_ACQUIRED;
    }
    int n;
    const OBJ *o = dev_objs(d, &n);
    for (int i = 0; i < MAX_OBJS; i++)
        d->map[i] = -1;
    for (DWORD k = 0; k < f->numobjs; k++) {
        /* DIOBJECTDATAFORMAT {const GUID *pguid; DWORD dwOfs, dwType, dwFlags}: 24 bytes (x86: 16) */
        const uint8_t *e = f->objs + (size_t)k * (sizeof(void *) == 8 ? 24 : 16);
        const GUID_S *g = *(const GUID_S *const *)e;
        DWORD ofs = *(const DWORD *)(e + sizeof(void *)), type = *(const DWORD *)(e + sizeof(void *) + 4);
        uint32_t inst = DIDFT_INSTANCE(type);
        for (int i = 0; i < n; i++) {
            if (d->map[i] >= 0)
                continue;
            if (g && !guid_eq(g, o[i].guid))
                continue;
            if ((type & 0xFF) && !(type & o[i].type & 0xFF))
                continue;
            if (inst != DIDFT_ANYINSTANCE && inst != DIDFT_INSTANCE(o[i].type))
                continue;
            if (ofs >= f->datasize)
                break;
            d->map[i] = (int)ofs;
            break;
        }
    }
    d->data_size = f->datasize;
    d->abs_axes = (f->flags & DIDF_ABSAXIS) != 0;
    d->have_format = 1;
    pthread_mutex_unlock(&g_mu);
    return DI_OK;
}

static HRESULT WINAPI dev_SetEventNotification(DEV *d, HANDLE ev)
{
    pthread_mutex_lock(&g_mu);
    HRESULT r = d->acquired ? DIERR_ACQUIRED : DI_OK;
    if (!d->acquired)
        d->event = ev;
    pthread_mutex_unlock(&g_mu);
    return r;
}

static HRESULT WINAPI dev_SetCooperativeLevel(DEV *d, HWND hwnd, DWORD flags)
{
    int excl = (flags & DISCL_EXCLUSIVE) != 0, nonexcl = (flags & DISCL_NONEXCLUSIVE) != 0;
    int fg = (flags & DISCL_FOREGROUND) != 0, bg = (flags & DISCL_BACKGROUND) != 0;
    if (excl == nonexcl || fg == bg || (fg && !hwnd))
        return E_INVALIDARG;
    TRACE("dinput8: SetCooperativeLevel %s hwnd=%p flags=%#x\n", d->kind == KIND_KEYBOARD ? "keyboard" : "mouse", hwnd,
          flags);
    pthread_mutex_lock(&g_mu);
    d->coop = flags;
    d->hwnd = hwnd;
    pthread_mutex_unlock(&g_mu);
    return DI_OK;
}

/* DIDEVICEINSTANCE{A,W}: dwSize, guidInstance, guidProduct, dwDevType, tszInstanceName[260],
 * tszProductName[260], guidFFDriver, wUsagePage, wUsage */
static void fill_devinst(int wide, int kind, uint8_t *p, DWORD size)
{
    const GUID_S *g = kind == KIND_KEYBOARD ? &GUID_SysKeyboard_ : &GUID_SysMouse_;
    const char *name = kind == KIND_KEYBOARD ? "Keyboard" : "Mouse";
    memset(p, 0, size);
    *(DWORD *)p = size;
    memcpy(p + 4, g, 16);
    memcpy(p + 20, g, 16);
    *(DWORD *)(p + 36) = kind == KIND_KEYBOARD ? DEVTYPE_KEYBOARD : DEVTYPE_MOUSE;
    int cw = wide ? 2 : 1;
    for (int k = 0; name[k]; k++) {
        if (wide) {
            ((WCHAR *)(p + 40))[k] = (WCHAR)name[k];
            ((WCHAR *)(p + 40 + 520))[k] = (WCHAR)name[k];
        } else {
            p[40 + k] = (uint8_t)name[k];
            p[40 + 260 + k] = (uint8_t)name[k];
        }
    }
    uint8_t *tail = p + 40 + 520 * cw;
    if (size >= (DWORD)(tail - p) + 20) {
        *(uint16_t *)(tail + 16) = 1;                                /* generic desktop */
        *(uint16_t *)(tail + 18) = kind == KIND_KEYBOARD ? 6 : 2;    /* keyboard / mouse */
    }
}

static DWORD devinst_size(int wide) { return wide ? 1100 : 580; }
static DWORD devinst_size_old(int wide) { return wide ? 1080 : 560; } /* DirectInput 3 layout */

static HRESULT WINAPI dev_GetDeviceInfo(DEV *d, uint8_t *out)
{
    if (!out || (*(DWORD *)out != devinst_size(d->wide) && *(DWORD *)out != devinst_size_old(d->wide)))
        return E_INVALIDARG;
    fill_devinst(d->wide, d->kind, out, *(DWORD *)out);
    return DI_OK;
}

static HRESULT WINAPI dev_RunControlPanel(DEV *d, HWND h, DWORD f) { return DI_OK; }
static HRESULT WINAPI dev_Initialize(DEV *d, void *inst, DWORD ver, const GUID_S *g) { return DI_OK; }
static HRESULT WINAPI dev_CreateEffect(DEV *d, const GUID_S *g, const void *e, void **out, void *outer)
{
    if (out)
        *out = NULL;
    return DIERR_UNSUPPORTED;
}
static HRESULT WINAPI dev_EnumEffects(DEV *d, void *cb, void *ref, DWORD type) { return DI_OK; }
static HRESULT WINAPI dev_GetEffectInfo(DEV *d, void *info, const GUID_S *g) { return DIERR_UNSUPPORTED; }
static HRESULT WINAPI dev_GetForceFeedbackState(DEV *d, DWORD *out) { return DIERR_UNSUPPORTED; }
static HRESULT WINAPI dev_SendForceFeedbackCommand(DEV *d, DWORD f) { return DIERR_UNSUPPORTED; }
static HRESULT WINAPI dev_EnumCreatedEffectObjects(DEV *d, void *cb, void *ref, DWORD f) { return DI_OK; }
static HRESULT WINAPI dev_Escape(DEV *d, void *esc) { return DIERR_UNSUPPORTED; }
static HRESULT WINAPI dev_Poll(DEV *d) { return d->acquired ? DI_NOEFFECT : DIERR_NOTACQUIRED; }
static HRESULT WINAPI dev_SendDeviceData(DEV *d, DWORD sz, const void *data, DWORD *inout, DWORD f)
{
    return DIERR_UNSUPPORTED;
}
static HRESULT WINAPI dev_EnumEffectsInFile(DEV *d, const void *file, void *cb, void *ref, DWORD f)
{
    return DIERR_UNSUPPORTED;
}
static HRESULT WINAPI dev_WriteEffectToFile(DEV *d, const void *file, DWORD n, void *e, DWORD f)
{
    return DIERR_UNSUPPORTED;
}
static HRESULT WINAPI dev_BuildActionMap(DEV *d, void *map, const void *user, DWORD f) { return DIERR_UNSUPPORTED; }
static HRESULT WINAPI dev_SetActionMap(DEV *d, void *map, const void *user, DWORD f) { return DIERR_UNSUPPORTED; }
static HRESULT WINAPI dev_GetImageInfo(DEV *d, void *info) { return DIERR_UNSUPPORTED; }

static const void *const dev_vtbl[] = {
    dev_qi,           dev_addref,          dev_release,
    dev_GetCapabilities, dev_EnumObjects,  dev_GetProperty,
    dev_SetProperty,  dev_Acquire,         dev_Unacquire,
    dev_GetDeviceState, dev_GetDeviceData, dev_SetDataFormat,
    dev_SetEventNotification, dev_SetCooperativeLevel, dev_GetObjectInfo,
    dev_GetDeviceInfo, dev_RunControlPanel, dev_Initialize,
    dev_CreateEffect, dev_EnumEffects,     dev_GetEffectInfo,
    dev_GetForceFeedbackState, dev_SendForceFeedbackCommand, dev_EnumCreatedEffectObjects,
    dev_Escape,       dev_Poll,            dev_SendDeviceData,
    dev_EnumEffectsInFile, dev_WriteEffectToFile, dev_BuildActionMap,
    dev_SetActionMap, dev_GetImageInfo,
};

/* ---- IDirectInput8 ----------------------------------------------------------------------------------- */
typedef struct {
    const void *vtbl;
    LONG refs;
    int wide;
} DI8;

static int device_kind(const GUID_S *g)
{
    if (guid_eq(g, &GUID_SysKeyboard_) || guid_eq(g, &GUID_SysKeyboardEm_) || guid_eq(g, &GUID_SysKeyboardEm2_))
        return KIND_KEYBOARD;
    if (guid_eq(g, &GUID_SysMouse_) || guid_eq(g, &GUID_SysMouseEm_) || guid_eq(g, &GUID_SysMouseEm2_))
        return KIND_MOUSE;
    return -1;
}

static HRESULT WINAPI di_qi(DI8 *o, const GUID_S *iid, void **out)
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!iid)
        return E_INVALIDARG;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, o->wide ? &IID_IDirectInput8W_ : &IID_IDirectInput8A_)) {
        ref_inc(&o->refs);
        *out = o;
        return DI_OK;
    }
    return E_NOINTERFACE;
}

static ULONG WINAPI di_addref(DI8 *o) { return ref_inc(&o->refs); }
static ULONG WINAPI di_release(DI8 *o)
{
    LONG r = ref_dec(&o->refs);
    if (!r)
        free(o);
    return (ULONG)r;
}

static HRESULT WINAPI di_CreateDevice(DI8 *o, const GUID_S *g, void **out, void *outer)
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (outer)
        return DIERR_NOAGGREGATION;
    int kind = g ? device_kind(g) : -1;
    TRACE("dinput8: CreateDevice %s\n", kind == KIND_KEYBOARD ? "keyboard" : kind == KIND_MOUSE ? "mouse" : "unknown");
    if (kind < 0)
        return DIERR_DEVICENOTREG;
    pthread_once(&g_once, objs_init);
    DEV *d = calloc(1, sizeof *d);
    if (!d)
        return E_OUTOFMEMORY;
    d->vtbl = dev_vtbl;
    d->refs = 1;
    d->wide = o->wide;
    d->kind = kind;
    for (int i = 0; i < MAX_OBJS; i++)
        d->map[i] = -1;
    pthread_mutex_lock(&g_mu);
    d->next = g_devs;
    g_devs = d;
    pthread_mutex_unlock(&g_mu);
    *out = d;
    return DI_OK;
}

/* the devices a DI8DEVCLASS_* / DI8DEVTYPE_* filter selects: bit 0 keyboard, bit 1 mouse */
static int class_mask(DWORD type)
{
    switch (type & 0xFF) {
    case 0: /* DI8DEVCLASS_ALL */
    case 1: /* DI8DEVCLASS_DEVICE */
        return 3;
    case 2: /* DI8DEVCLASS_POINTER */
    case DI8DEVTYPE_MOUSE:
        return 2;
    case 3: /* DI8DEVCLASS_KEYBOARD */
    case DI8DEVTYPE_KEYBOARD:
        return 1;
    default:
        return 0;
    }
}

typedef BOOL(WINAPI *enumdev_cb)(const void *inst, void *ref);

static HRESULT WINAPI di_EnumDevices(DI8 *o, DWORD type, enumdev_cb cb, void *ref, DWORD flags)
{
    if (!cb)
        return E_INVALIDARG;
    if (flags & 0x100) /* DIEDFL_FORCEFEEDBACK: none of these */
        return DI_OK;
    int mask = class_mask(type);
    uint8_t buf[1100];
    for (int kind = KIND_KEYBOARD; kind <= KIND_MOUSE; kind++) {
        if (!(mask & (kind == KIND_KEYBOARD ? 1 : 2)))
            continue;
        fill_devinst(o->wide, kind, buf, devinst_size(o->wide));
        if (!cb(buf, ref))
            break;
    }
    return DI_OK;
}

static HRESULT WINAPI di_GetDeviceStatus(DI8 *o, const GUID_S *g)
{
    return g && device_kind(g) >= 0 ? DI_OK : DIERR_DEVICENOTREG;
}

static HRESULT WINAPI di_RunControlPanel(DI8 *o, HWND h, DWORD f) { return DI_OK; }
static HRESULT WINAPI di_Initialize(DI8 *o, void *inst, DWORD version)
{
    return version < 0x0800 ? DIERR_OLDDIRECTINPUTVERSION : version > 0x0800 ? DIERR_BETADIRECTINPUTVERSION : DI_OK;
}
static HRESULT WINAPI di_FindDevice(DI8 *o, const GUID_S *cls, const void *name, GUID_S *out)
{
    return DIERR_DEVICENOTREG;
}
static HRESULT WINAPI di_EnumDevicesBySemantics(DI8 *o, const void *user, void *format, void *cb, void *ref, DWORD f)
{
    return DI_OK;
}
static HRESULT WINAPI di_ConfigureDevices(DI8 *o, void *cb, void *params, DWORD f, void *ref)
{
    return DIERR_UNSUPPORTED;
}

static const void *const di8_vtbl[] = {
    di_qi,         di_addref,      di_release,          di_CreateDevice,       di_EnumDevices, di_GetDeviceStatus,
    di_RunControlPanel, di_Initialize, di_FindDevice, di_EnumDevicesBySemantics, di_ConfigureDevices,
};

API(dinput8, HRESULT, DirectInput8Create, (void *hinst, DWORD version, const GUID_S *riid, void **out, void *outer))
{
    (void)hinst;
    TRACE("dinput8: DirectInput8Create version=%#x\n", version);
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (version < 0x0800)
        return DIERR_OLDDIRECTINPUTVERSION;
    if (version > 0x0800)
        return DIERR_BETADIRECTINPUTVERSION;
    if (outer)
        return DIERR_NOAGGREGATION;
    int wide;
    if (guid_eq(riid, &IID_IDirectInput8W_))
        wide = 1;
    else if (guid_eq(riid, &IID_IDirectInput8A_))
        wide = 0;
    else
        return E_NOINTERFACE;
    DI8 *o = calloc(1, sizeof *o);
    if (!o)
        return E_OUTOFMEMORY;
    o->vtbl = di8_vtbl;
    o->refs = 1;
    o->wide = wide;
    *out = o;
    return DI_OK;
}

API(dinput8, HRESULT, DllCanUnloadNow, (void)) { return 1; /* S_FALSE */ }
