/* user32: raw input (RegisterRawInputDevices, WM_INPUT, GetRawInputData and the device queries).
 *
 * The X events that become mouse and keyboard messages are also turned into raw input for the
 * windows that registered for it: one mouse (usage page 1, usage 2) and one keyboard (usage 6)
 * device. Each event is stored in a ring of recent records; WM_INPUT carries the record's handle and
 * GetRawInputData copies it out. Mouse movement is relative, from the pointer's previous screen
 * position. RIDEV_NOLEGACY stops the matching WM_MOUSE* / WM_KEY* messages, as on Windows.
 *
 * X only delivers input to the program's own windows, so input meant for other programs never
 * arrives (RIDEV_INPUTSINK receives what X gives, with wParam RIM_INPUTSINK when the program is not
 * in the foreground). */
#include "user32_int.h"
#include <pthread.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_INVALID_FLAGS 1004

#define RIM_TYPEMOUSE 0
#define RIM_TYPEKEYBOARD 1
#define RIM_INPUT 0
#define RIM_INPUTSINK 1

#define RIDEV_REMOVE 0x00000001
#define RIDEV_EXCLUDE 0x00000010
#define RIDEV_PAGEONLY 0x00000020
#define RIDEV_NOLEGACY 0x00000030
#define RIDEV_INPUTSINK 0x00000100
#define RIDEV_CAPTUREMOUSE 0x00000200
#define RIDEV_NOHOTKEYS 0x00000200
#define RIDEV_APPKEYS 0x00000400
#define RIDEV_EXINPUTSINK 0x00001000
#define RIDEV_DEVNOTIFY 0x00002000
#define RIDEV_VALID 0x00003731

#define RID_INPUT 0x10000003
#define RID_HEADER 0x10000005
#define RIDI_PREPARSEDDATA 0x20000005
#define RIDI_DEVICENAME 0x20000007
#define RIDI_DEVICEINFO 0x2000000b

#define RI_MOUSE_LEFT_BUTTON_DOWN 0x0001
#define RI_MOUSE_LEFT_BUTTON_UP 0x0002
#define RI_MOUSE_RIGHT_BUTTON_DOWN 0x0004
#define RI_MOUSE_RIGHT_BUTTON_UP 0x0008
#define RI_MOUSE_MIDDLE_BUTTON_DOWN 0x0010
#define RI_MOUSE_MIDDLE_BUTTON_UP 0x0020
#define RI_MOUSE_BUTTON_4_DOWN 0x0040
#define RI_MOUSE_BUTTON_4_UP 0x0080
#define RI_MOUSE_BUTTON_5_DOWN 0x0100
#define RI_MOUSE_BUTTON_5_UP 0x0200
#define RI_MOUSE_WHEEL 0x0400
#define RI_MOUSE_HWHEEL 0x0800
#define RI_KEY_BREAK 1
#define RI_KEY_E0 2

typedef struct {
    USHORT page, usage;
    DWORD flags;
    HWND target;
} RAWINPUTDEVICE_L;
_Static_assert(sizeof(RAWINPUTDEVICE_L) == (AW_X86 ? 12 : 16), "RAWINPUTDEVICE");

typedef struct {
    DWORD type, size;
    HANDLE device;
    WPARAM wparam;
} RAWINPUTHEADER_L;
_Static_assert(sizeof(RAWINPUTHEADER_L) == (AW_X86 ? 16 : 24), "RAWINPUTHEADER");

typedef struct {
    USHORT flags, pad;
    USHORT button_flags, button_data;
    ULONG raw_buttons;
    LONG last_x, last_y;
    ULONG extra;
} RAWMOUSE_L;
_Static_assert(sizeof(RAWMOUSE_L) == 24, "RAWMOUSE");

typedef struct {
    USHORT make_code, flags, reserved, vkey;
    UINT message;
    ULONG extra;
} RAWKEYBOARD_L;
_Static_assert(sizeof(RAWKEYBOARD_L) == 16, "RAWKEYBOARD");

typedef struct {
    RAWINPUTHEADER_L header;
    union {
        RAWMOUSE_L mouse;
        RAWKEYBOARD_L keyboard;
    } data;
} RAWINPUT_L;
_Static_assert(sizeof(RAWINPUT_L) == (AW_X86 ? 40 : 48), "RAWINPUT");

typedef struct {
    HANDLE device;
    DWORD type;
} RAWINPUTDEVICELIST_L;
_Static_assert(sizeof(RAWINPUTDEVICELIST_L) == (AW_X86 ? 8 : 16), "RAWINPUTDEVICELIST");

/* the two devices: handles that cannot be mistaken for window or kernel handles */
#define DEV_MOUSE ((HANDLE)(uintptr_t)0x52494d30u)    /* "RIM0" */
#define DEV_KEYBOARD ((HANDLE)(uintptr_t)0x52494b30u) /* "RIK0" */
static const char mouse_name[] = "\\\\?\\HID#VID_0000&PID_0000#anywin_mouse#{378de44c-56ef-11d1-bc8c-00a0c91405dd}";
static const char kbd_name[] = "\\\\?\\HID#VID_0000&PID_0000#anywin_keyboard#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}";

/* registrations: [0] mouse, [1] keyboard */
static struct {
    int on;
    DWORD flags;
    HWND target;
} g_reg[2];

/* recent records; a handle is its sequence number, valid while it is still in the ring */
#define RING 1024
#define HANDLE_BASE 0x10000000u
static RAWINPUT_L g_ring[RING];
static uint32_t g_ring_seq[RING];
static uint32_t g_seq;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_last_x, g_last_y, g_have_last;

static int reg_slot(USHORT page, USHORT usage)
{
    if (page != 1)
        return -1;
    return usage == 2 ? 0 : usage == 6 ? 1 : -1;
}

API(user32, BOOL, RegisterRawInputDevices, (const RAWINPUTDEVICE_L *devs, UINT n, UINT size))
{
    if (size != sizeof(RAWINPUTDEVICE_L) || (n && !devs)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    for (UINT i = 0; i < n; i++) { /* checked first: on an error nothing is registered */
        DWORD f = devs[i].flags;
        if (f & ~(DWORD)RIDEV_VALID) {
            aw_set_last_error(ERR_INVALID_FLAGS);
            return FALSE;
        }
        if ((f & RIDEV_REMOVE) && devs[i].target) {
            aw_set_last_error(ERR_INVALID_PARAMETER);
            return FALSE;
        }
        if ((f & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK)) && !aw_win_from_hwnd(devs[i].target)) {
            aw_set_last_error(ERR_INVALID_PARAMETER);
            return FALSE;
        }
        if (devs[i].target && !aw_win_from_hwnd(devs[i].target)) {
            aw_set_last_error(ERR_INVALID_HANDLE);
            return FALSE;
        }
    }
    pthread_mutex_lock(&g_mu);
    int mouse_was = g_reg[0].on;
    for (UINT i = 0; i < n; i++) {
        int s = reg_slot(devs[i].page, devs[i].usage);
        ITRACE("rawinput: register page=%u usage=%u flags=%#x target=%p", devs[i].page, devs[i].usage,
               devs[i].flags, (void *)devs[i].target);
        if (s < 0)
            continue; /* other HID devices (game controllers): accepted, nothing arrives */
        if (devs[i].flags & RIDEV_REMOVE) {
            g_reg[s].on = 0;
            g_reg[s].flags = 0;
            g_reg[s].target = NULL;
        } else {
            g_reg[s].on = 1;
            g_reg[s].flags = devs[i].flags;
            g_reg[s].target = devs[i].target;
        }
    }
    int mouse_now = g_reg[0].on;
    pthread_mutex_unlock(&g_mu);
    if (mouse_now != mouse_was)
        aw_raw_motion_need(mouse_now ? 1 : -1);
    return TRUE;
}

API(user32, UINT, GetRegisteredRawInputDevices, (RAWINPUTDEVICE_L *devs, UINT *num, UINT size))
{
    if (!num || size != sizeof(RAWINPUTDEVICE_L)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return (UINT)-1;
    }
    pthread_mutex_lock(&g_mu);
    UINT have = (UINT)(g_reg[0].on + g_reg[1].on);
    if (!devs || *num < have) {
        pthread_mutex_unlock(&g_mu);
        *num = have;
        if (!devs)
            return 0;
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return (UINT)-1;
    }
    UINT k = 0;
    for (int s = 0; s < 2; s++)
        if (g_reg[s].on) {
            devs[k].page = 1;
            devs[k].usage = s == 0 ? 2 : 6;
            devs[k].flags = g_reg[s].flags;
            devs[k].target = g_reg[s].target;
            k++;
        }
    pthread_mutex_unlock(&g_mu);
    return k;
}

/* Relative mouse motion comes from the device (PEV_RAWMOTION) while somebody reads it: a raw input
 * mouse registration or an acquired DirectInput mouse. Pointer positions (PEV_MOTION) then give no
 * motion, so a program moving the pointer itself (recentering it with SetCursorPos) does not cancel
 * the user's movement. Without XInput 2, the motion is the pointer's change of position. */
static int g_raw_users, g_raw_on;
static pthread_mutex_t g_raw_mu = PTHREAD_MUTEX_INITIALIZER;

void aw_raw_motion_need(int delta)
{
    pthread_mutex_lock(&g_raw_mu);
    int was = g_raw_users > 0;
    g_raw_users += delta;
    if (g_raw_users < 0)
        g_raw_users = 0;
    int now = g_raw_users > 0;
    if (now != was && aw_display) {
        int on = plat_raw_motion(now);
        __atomic_store_n(&g_raw_on, now && on, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_raw_mu);
}

/* Moves the pointer for a device-level reader (an exclusive DirectInput mouse): the warp's own
 * motion event then measures zero, so it is not reported as movement. */
void aw_rawinput_warp(int x, int y)
{
    pthread_mutex_lock(&g_mu);
    g_last_x = x;
    g_last_y = y;
    g_have_last = 1;
    pthread_mutex_unlock(&g_mu);
    if (aw_display)
        plat_warp_pointer(x, y);
}

/* Raw input of one X event for the registered window. Returns 1 when the legacy messages of the
 * event must not be sent (RIDEV_NOLEGACY). */
int aw_rawinput_event(const aw_plat_event *ev)
{
    int kbd = ev->type == PEV_KEYDOWN || ev->type == PEV_KEYUP;
    int mouse = ev->type == PEV_BUTTONDOWN || ev->type == PEV_BUTTONUP || ev->type == PEV_MOTION ||
                ev->type == PEV_WHEEL || ev->type == PEV_RAWMOTION;
    if (!kbd && !mouse)
        return 0;
    ITRACE("rawinput: event type=%d vk=%d", ev->type, ev->vk);
    int s = kbd ? 1 : 0;
    RAWINPUT_L ri;
    memset(&ri, 0, sizeof ri);
    pthread_mutex_lock(&g_mu);
    /* the relative motion is tracked even with nobody registered, so the first record is right */
    int dx = 0, dy = 0, warp = 0, wx = 0, wy = 0;
    int raw_on = __atomic_load_n(&g_raw_on, __ATOMIC_ACQUIRE);
    if (ev->type == PEV_RAWMOTION) {
        if (raw_on) {
            dx = ev->x;
            dy = ev->y;
        }
    } else if (mouse) {
        if (g_have_last) {
            dx = ev->root_x - g_last_x;
            dy = ev->root_y - g_last_y;
        }
        g_last_x = ev->root_x;
        g_last_y = ev->root_y;
        g_have_last = 1;
        /* ClipCursor: a pointer that left the rectangle is put back on its edge. The movement still
         * counts (raw input is device motion, not pointer position), and the warp's own motion event
         * then measures zero. Programs that read relative motion clip the cursor to a tiny rectangle
         * and rely on this. */
        RECT c;
        if (ev->type == PEV_MOTION && aw_clip_cursor_rect(&c)) {
            wx = ev->root_x < c.left ? c.left : ev->root_x >= c.right ? c.right - 1 : ev->root_x;
            wy = ev->root_y < c.top ? c.top : ev->root_y >= c.bottom ? c.bottom - 1 : ev->root_y;
            if (wx != ev->root_x || wy != ev->root_y) {
                warp = 1;
                g_last_x = wx;
                g_last_y = wy;
            }
        }
        if (raw_on) /* the motion comes from the device events */
            dx = dy = 0;
    }
    int on = g_reg[s].on;
    DWORD flags = g_reg[s].flags;
    HWND target_h = g_reg[s].target;
    pthread_mutex_unlock(&g_mu);
    if (warp && aw_display)
        plat_warp_pointer(wx, wy);
    aw_dinput_feed(ev, dx, dy); /* DirectInput devices see the same device input */
    if (ev->type == PEV_RAWMOTION) {
        if (!on || (!dx && !dy))
            return 1; /* not a pointer event: nothing else to do */
    } else if (!on) {
        return 0;
    }
    if (ev->type == PEV_MOTION && raw_on && !dx && !dy)
        return (flags & RIDEV_NOLEGACY) == RIDEV_NOLEGACY; /* no raw record: the device events carry the motion */

    aw_win *xw = aw_win_from_xwin(ev->win);
    aw_win *top = xw ? aw_top_ancestor(xw) : NULL;
    int foreground = top && top->active;
    aw_win *target = target_h ? aw_win_from_hwnd(target_h) : NULL;
    if (!target && top) { /* no target window: the window with the keyboard focus */
        aw_queue *q = aw_queue_for_tid(top->tid);
        target = (q && q->active && q->focus) ? aw_win_from_hwnd(q->focus) : NULL;
        if (!target && foreground)
            target = top;
    }
    int deliver = target && (foreground || (flags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK)));
    ITRACE("rawinput: kbd=%d on=%d flags=%#x fg=%d target=%p deliver=%d", kbd, on, flags, foreground,
           (void *)target_h, deliver);

    if (kbd) {
        int down = ev->type == PEV_KEYDOWN;
        int vk = ev->vk;
        if (vk >= 0xA0 && vk <= 0xA5) /* raw input reports the generic Shift / Ctrl / Alt keys */
            vk = 0x10 + (vk - 0xA0) / 2;
        int alt = (ev->mods & AW_MOD_ALT) || vk == 0x12;
        ri.header.type = RIM_TYPEKEYBOARD;
        ri.header.device = DEV_KEYBOARD;
        ri.data.keyboard.make_code = (USHORT)(ev->scancode & 0xFF);
        ri.data.keyboard.flags = (USHORT)((down ? 0 : RI_KEY_BREAK) | ((ev->scancode & 0x100) ? RI_KEY_E0 : 0));
        ri.data.keyboard.vkey = (USHORT)vk;
        ri.data.keyboard.message = down ? (alt ? WM_SYSKEYDOWN : WM_KEYDOWN) : (alt ? WM_SYSKEYUP : WM_KEYUP);
    } else {
        ri.header.type = RIM_TYPEMOUSE;
        ri.header.device = DEV_MOUSE;
        ri.data.mouse.flags = 0; /* MOUSE_MOVE_RELATIVE */
        if (ev->type == PEV_MOTION || ev->type == PEV_RAWMOTION) {
            ri.data.mouse.last_x = dx;
            ri.data.mouse.last_y = dy;
        } else if (ev->type == PEV_WHEEL) {
            ri.data.mouse.button_flags = ev->wheel_horizontal ? RI_MOUSE_HWHEEL : RI_MOUSE_WHEEL;
            ri.data.mouse.button_data = (USHORT)(SHORT)ev->wheel_delta;
        } else {
            int down = ev->type == PEV_BUTTONDOWN;
            static const USHORT bits[6][2] = {
                {0, 0},
                {RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP},
                {RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP},
                {RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP},
                {RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP},
                {RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP},
            };
            int b = ev->button >= 1 && ev->button <= 5 ? ev->button : 0;
            ri.data.mouse.button_flags = bits[b][down ? 0 : 1];
        }
    }
    ri.header.size = kbd ? (UINT)(sizeof(RAWINPUTHEADER_L) + sizeof(RAWKEYBOARD_L))
                         : (UINT)(sizeof(RAWINPUTHEADER_L) + sizeof(RAWMOUSE_L)); /* like Windows */
    ri.header.wparam = foreground ? RIM_INPUT : RIM_INPUTSINK;

    if (deliver) {
        pthread_mutex_lock(&g_mu);
        uint32_t seq = ++g_seq;
        if (!seq)
            seq = ++g_seq;
        g_ring[seq % RING] = ri;
        g_ring_seq[seq % RING] = seq;
        pthread_mutex_unlock(&g_mu);
        int px = ev->root_x, py = ev->root_y;
        if (ev->type == PEV_RAWMOTION) { /* no position: the pointer's last one */
            pthread_mutex_lock(&g_mu);
            px = g_last_x;
            py = g_last_y;
            pthread_mutex_unlock(&g_mu);
        }
        aw_post_input(target, WM_INPUT, ri.header.wparam, (LPARAM)(uintptr_t)(HANDLE_BASE + (seq & 0x0FFFFFFFu)),
                      ev->time, px, py);
    }
    if (ev->type == PEV_RAWMOTION)
        return 1;

    if ((flags & RIDEV_NOLEGACY) != RIDEV_NOLEGACY)
        return 0;
    /* no legacy messages, but the key state still follows the device, as GetAsyncKeyState does */
    if (kbd) {
        aw_key_set(ev->vk, ev->type == PEV_KEYDOWN, 0);
    } else if (ev->type == PEV_BUTTONDOWN || ev->type == PEV_BUTTONUP) {
        int b = ev->button;
        int vk = b == 1 ? 1 : b == 2 ? 4 : b == 3 ? 2 : b == 4 ? 5 : b == 5 ? 6 : 0;
        if (vk)
            aw_key_set(vk, ev->type == PEV_BUTTONDOWN, 0);
    }
    return 1;
}

/* the record of a WM_INPUT handle, copied out under the lock; 0 when the handle is unknown or old */
static int record_of(HANDLE h, RAWINPUT_L *out)
{
    uintptr_t v = (uintptr_t)h;
    if (v < HANDLE_BASE || v >= HANDLE_BASE + 0x10000000u)
        return 0;
    uint32_t low = (uint32_t)(v - HANDLE_BASE);
    int ok = 0;
    pthread_mutex_lock(&g_mu);
    /* the newest sequence number whose low 28 bits match */
    uint32_t seq = (g_seq & ~0x0FFFFFFFu) | low;
    if (seq > g_seq)
        seq -= 0x10000000u;
    if (seq && g_seq - seq < RING && g_ring_seq[seq % RING] == seq) {
        *out = g_ring[seq % RING];
        ok = 1;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

API(user32, UINT, GetRawInputData, (HANDLE h, UINT cmd, void *data, UINT *size, UINT hdr))
{
    ITRACE("rawinput: GetData h=%p cmd=%#x size_in=%u", (void *)h, cmd, size ? *size : 0);
    if (!size || hdr != sizeof(RAWINPUTHEADER_L) || (cmd != RID_INPUT && cmd != RID_HEADER)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return (UINT)-1;
    }
    RAWINPUT_L ri;
    if (!record_of(h, &ri)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return (UINT)-1;
    }
    UINT need = cmd == RID_HEADER ? (UINT)sizeof(RAWINPUTHEADER_L) : ri.header.size;
    if (!data) {
        *size = need;
        return 0;
    }
    if (*size < need) {
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return (UINT)-1;
    }
    memcpy(data, &ri, need);
    return need;
}

API(user32, UINT, GetRawInputDeviceList, (RAWINPUTDEVICELIST_L *list, UINT *num, UINT size))
{
    ITRACE("rawinput: DeviceList list=%p num_in=%u", (void *)list, num ? *num : 0);
    if (!num || size != sizeof(RAWINPUTDEVICELIST_L)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return (UINT)-1;
    }
    if (!list) {
        *num = 2;
        return 0;
    }
    if (*num < 2) {
        *num = 2;
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return (UINT)-1;
    }
    list[0].device = DEV_MOUSE;
    list[0].type = RIM_TYPEMOUSE;
    list[1].device = DEV_KEYBOARD;
    list[1].type = RIM_TYPEKEYBOARD;
    return 2;
}

/* RID_DEVICE_INFO: cbSize, dwType, then the mouse or keyboard part */
static UINT device_info(HANDLE dev, uint32_t *out)
{
    memset(out, 0, 32);
    out[0] = 32;
    if (dev == DEV_MOUSE) {
        out[1] = RIM_TYPEMOUSE;
        out[2] = 256; /* dwId */
        out[3] = 5;   /* dwNumberOfButtons */
        out[4] = 0;   /* dwSampleRate */
        out[5] = 1;   /* fHasHorizontalWheel */
    } else {
        out[1] = RIM_TYPEKEYBOARD;
        out[2] = 4;   /* dwType: enhanced 101/102-key keyboard */
        out[3] = 0;   /* dwSubType */
        out[4] = 1;   /* dwKeyboardMode */
        out[5] = 12;  /* function keys */
        out[6] = 3;   /* indicators */
        out[7] = 101; /* keys */
    }
    return 32;
}

static UINT device_query(HANDLE dev, UINT cmd, void *data, UINT *size, int wide)
{
    ITRACE("rawinput: DeviceInfo dev=%p cmd=%#x wide=%d", (void *)dev, cmd, wide);
    if (!size) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return (UINT)-1;
    }
    if (dev != DEV_MOUSE && dev != DEV_KEYBOARD) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return (UINT)-1;
    }
    switch (cmd) {
    case RIDI_DEVICENAME: { /* *size and the result count characters */
        const char *name = dev == DEV_MOUSE ? mouse_name : kbd_name;
        UINT need = (UINT)strlen(name) + 1;
        if (!data || *size < need) {
            *size = need;
            if (!data)
                return 0;
            aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
            return (UINT)-1;
        }
        for (UINT i = 0; i < need; i++) {
            if (wide)
                ((WCHAR *)data)[i] = (WCHAR)(unsigned char)name[i];
            else
                ((char *)data)[i] = name[i];
        }
        return need;
    }
    case RIDI_DEVICEINFO: {
        uint32_t info[8];
        UINT need = device_info(dev, info);
        if (!data) {
            *size = need;
            return 0;
        }
        if (*size < need) {
            *size = need;
            aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
            return (UINT)-1;
        }
        memcpy(data, info, need);
        return need;
    }
    case RIDI_PREPARSEDDATA: /* only HID devices have it */
        *size = 0;
        return 0;
    default:
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return (UINT)-1;
    }
}

API(user32, UINT, GetRawInputDeviceInfoA, (HANDLE dev, UINT cmd, void *data, UINT *size))
{
    return device_query(dev, cmd, data, size, 0);
}

API(user32, UINT, GetRawInputDeviceInfoW, (HANDLE dev, UINT cmd, void *data, UINT *size))
{
    return device_query(dev, cmd, data, size, 1);
}

/* Buffered read: the WM_INPUT messages waiting in the calling thread's queue are removed and their
 * records copied out, as many as fit (RAWINPUT is already 8-byte aligned, NEXTRAWINPUTBLOCK's step). */
API(user32, UINT, GetRawInputBuffer, (RAWINPUT_L *data, UINT *size, UINT hdr))
{
    ITRACE("rawinput: Buffer data=%p size_in=%u", (void *)data, size ? *size : 0);
    if (!size || hdr != sizeof(RAWINPUTHEADER_L)) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return (UINT)-1;
    }
    aw_queue *q = aw_queue_current();
    MSG m;
    if (!data) { /* the size of the first waiting record (Windows reports the needed size) */
        *size = 0;
        if (aw_get_message(q, &m, NULL, WM_INPUT, WM_INPUT, 0, 0)) {
            RAWINPUT_L ri;
            if (record_of((HANDLE)m.lParam, &ri))
                *size = ri.header.size;
        }
        return 0;
    }
    UINT n = 0, used = 0;
    for (;;) {
        if (!aw_get_message(q, &m, NULL, WM_INPUT, WM_INPUT, 0, 0))
            break;
        RAWINPUT_L ri;
        if (!record_of((HANDLE)m.lParam, &ri)) {
            ITRACE("rawinput: Buffer stale handle %p", (void *)m.lParam);
            aw_get_message(q, &m, NULL, WM_INPUT, WM_INPUT, 1, 0); /* stale: drop */
            continue;
        }
        if (used + ri.header.size > *size) {
            if (!n) { /* nothing fitted: the Windows error */
                aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
                return (UINT)-1;
            }
            break; /* leave the rest queued */
        }
        aw_get_message(q, &m, NULL, WM_INPUT, WM_INPUT, 1, 0);
        memcpy((char *)data + used, &ri, ri.header.size);
        used += (ri.header.size + (UINT)sizeof(void *) - 1) & ~((UINT)sizeof(void *) - 1);
        n++;
    }
    ITRACE("rawinput: Buffer drained n=%u used=%u", n, used);
    return n;
}

API(user32, LRESULT, DefRawInputProc, (RAWINPUT_L **inputs, INT n, UINT hdr))
{
    (void)inputs;
    (void)n;
    return hdr == sizeof(RAWINPUTHEADER_L) ? 0 : (LRESULT)-1;
}
