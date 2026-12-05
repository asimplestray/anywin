/* anywin user32: Windows hooks (SetWindowsHookEx and friends), in process.
 *
 * Hooks are kept per hook id, newest first; a hook with a thread id applies to that thread, one with
 * thread id 0 to every thread of the program (there is no other process to hook).  The chain is
 * run by aw_hook_call and continued by CallNextHookEx.  Where hooks fire:
 *   WH_CALLWNDPROC / WH_CALLWNDPROCRET  around every window procedure call made by the runtime
 *                                       (sent, posted and internally sent messages alike)
 *   WH_GETMESSAGE, WH_KEYBOARD, WH_MOUSE  when GetMessage / PeekMessage return a message; a
 *                                       WH_KEYBOARD / WH_MOUSE hook that returns nonzero discards a
 *                                       message that is being removed from the queue
 *   WH_KEYBOARD_LL, WH_MOUSE_LL         for every key, button, motion and wheel event the X
 *                                       connection delivers, before it becomes a message; a nonzero
 *                                       result swallows the event
 *                                       and for SendInput's input (flagged as injected, with the
 *                                       INPUT's dwExtraInfo)
 *   WH_CBT                              HCBT_CREATEWND (CBT_CREATEWND with the CREATESTRUCT in the
 *                                       hook's charset: SetWindowsHookExA or W), HCBT_DESTROYWND,
 *                                       HCBT_ACTIVATE (CBTACTIVATESTRUCT), HCBT_MINMAX, HCBT_SETFOCUS,
 *                                       HCBT_SYSCOMMAND, and HCBT_MOVESIZE for moves and sizes made
 *                                       with the window manager; a nonzero result vetoes the action
 * The other ids (WH_MSGFILTER, WH_SHELL, WH_DEBUG, WH_FOREGROUNDIDLE, WH_SYSMSGFILTER) are
 * accepted and kept but never called.  The journal hooks (WH_JOURNALRECORD / PLAYBACK) fail with
 * ERROR_NOT_SUPPORTED, as on current Windows.  A hook procedure does not re-enter the chain of its
 * own hook id on the thread that is running it.  An unhooked record is not freed (another thread
 * may still be inside the procedure), so a stale handle fails cleanly. */
#include "user32_int.h"
#include <pthread.h>

#define E_NOT_SUPPORTED 50
#define E_INVALID_PARAMETER 87
#define E_INVALID_HOOK_HANDLE 1404
#define E_INVALID_HOOK_FILTER 1426
#define E_INVALID_FILTER_PROC 1427
#define E_HOOK_NEEDS_HMOD 1428

#define HOOK_MAGIC 0x4b4f4f48u
#define HC_ACTION 0
#define HC_NOREMOVE 3

typedef LRESULT(AWCALL *HOOKPROC_)(int, WPARAM, LPARAM);

typedef struct aw_hook {
    uint32_t magic;
    int id;
    HOOKPROC_ proc;
    DWORD tid;
    int dead;
    int unicode; /* installed with SetWindowsHookExW */
    struct aw_hook *next;
} aw_hook;

volatile unsigned aw_hook_mask;
static aw_hook *g_hooks[16]; /* index id + 1, newest first */
static pthread_mutex_t g_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread unsigned tls_in_hook;
static __thread aw_hook *tls_cur_hook; /* the hook procedure running on this thread: CallNextHookEx continues after it */

static int applies(const aw_hook *h, DWORD tid) { return !h->dead && (!h->tid || h->tid == tid); }

static HANDLE set_hook(int id, void *proc, HINSTANCE mod, DWORD tid, int unicode)
{
    if (id < -1 || id > 14) {
        aw_set_last_error(E_INVALID_HOOK_FILTER);
        return NULL;
    }
    if (!proc) {
        aw_set_last_error(E_INVALID_FILTER_PROC);
        return NULL;
    }
    if (id == 0 || id == 1) { /* journal hooks are gone from Windows */
        aw_set_last_error(E_NOT_SUPPORTED);
        return NULL;
    }
    int ll = id == 13 || id == 14;
    if (ll && tid) { /* low-level hooks are global only */
        aw_set_last_error(E_INVALID_PARAMETER);
        return NULL;
    }
    if (!ll && !tid && !mod) { /* a global hook lives in a DLL */
        aw_set_last_error(E_HOOK_NEEDS_HMOD);
        return NULL;
    }
    aw_hook *h = calloc(1, sizeof *h);
    if (!h) {
        aw_set_last_error(8);
        return NULL;
    }
    h->magic = HOOK_MAGIC;
    h->id = id;
    h->proc = (HOOKPROC_)proc;
    h->tid = tid;
    h->unicode = unicode;
    aw_set_last_error(0);
    pthread_mutex_lock(&g_hook_lock);
    h->next = g_hooks[id + 1];
    g_hooks[id + 1] = h;
    __atomic_or_fetch(&aw_hook_mask, AW_HOOK_BIT(id), __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&g_hook_lock);
    return h;
}

/* A and W differ only in the charset of the structures a hook is given (HCBT_CREATEWND) */
API(user32, HANDLE, SetWindowsHookExW, (int id, void *proc, HINSTANCE mod, DWORD tid))
{
    return set_hook(id, proc, mod, tid, 1);
}

API(user32, HANDLE, SetWindowsHookExA, (int id, void *proc, HINSTANCE mod, DWORD tid))
{
    return set_hook(id, proc, mod, tid, 0);
}

API(user32, BOOL, UnhookWindowsHookEx, (HANDLE hook))
{
    aw_hook *h = hook;
    int ok = 0;
    if (h) {
        pthread_mutex_lock(&g_hook_lock);
        for (int i = 0; i < 16 && !ok; i++)
            for (aw_hook **pp = &g_hooks[i]; *pp; pp = &(*pp)->next)
                if (*pp == h) {
                    *pp = h->next;
                    h->dead = 1;
                    h->magic = 0;
                    ok = 1;
                    if (!g_hooks[i])
                        __atomic_and_fetch(&aw_hook_mask, ~AW_HOOK_BIT(i - 1), __ATOMIC_SEQ_CST);
                    break;
                }
        pthread_mutex_unlock(&g_hook_lock);
    }
    if (!ok)
        aw_set_last_error(E_INVALID_HOOK_HANDLE);
    return ok ? TRUE : FALSE;
}

/* HCBT_CREATEWND being delivered on this thread: the CBT_CREATEWNDA and W versions, each hook
 * gets the one of its charset (also when CallNextHookEx passes the other one on) */
typedef struct {
    void *lpcs;
    HWND hwndInsertAfter;
} AW_CBT_CREATEWND;
static __thread AW_CBT_CREATEWND *tls_cbt_a, *tls_cbt_w;

static LPARAM hook_lparam(const aw_hook *h, int code, LPARAM lp)
{
    if (h->id == 5 && code == 3 /* HCBT_CREATEWND */ && tls_cbt_a &&
        (lp == (LPARAM)tls_cbt_a || lp == (LPARAM)tls_cbt_w))
        return (LPARAM)(h->unicode ? tls_cbt_w : tls_cbt_a);
    return lp;
}

/* runs `h` and, through CallNextHookEx, the hooks after it */
static LRESULT run_hook(aw_hook *h, int code, WPARAM wp, LPARAM lp)
{
    lp = hook_lparam(h, code, lp);
    unsigned saved = tls_in_hook;
    aw_hook *saved_cur = tls_cur_hook;
    tls_in_hook = saved | AW_HOOK_BIT(h->id);
    tls_cur_hook = h;
    LRESULT r = h->proc(code, wp, lp);
    tls_cur_hook = saved_cur;
    tls_in_hook = saved;
    return r;
}

static aw_hook *first_applicable(aw_hook *h)
{
    DWORD tid = aw_current_tid();
    while (h && !applies(h, tid))
        h = h->next;
    return h;
}

LRESULT aw_hook_call(int id, int code, WPARAM wp, LPARAM lp)
{
    if (tls_in_hook & AW_HOOK_BIT(id))
        return 0;
    pthread_mutex_lock(&g_hook_lock);
    aw_hook *h = first_applicable(g_hooks[id + 1]);
    pthread_mutex_unlock(&g_hook_lock);
    return h ? run_hook(h, code, wp, lp) : 0;
}

/* hhk is ignored, as on Windows (programs pass NULL, or a handle they just unhooked): the chain
 * continues after the hook whose procedure is running on this thread. Unhooked records keep their
 * next pointer, so the walk goes on past a hook removed from inside its own procedure. */
API(user32, LRESULT, CallNextHookEx, (HANDLE hook, int code, WPARAM wp, LPARAM lp))
{
    (void)hook;
    aw_hook *cur = tls_cur_hook;
    if (!cur)
        return 0;
    pthread_mutex_lock(&g_hook_lock);
    aw_hook *h = first_applicable(cur->next);
    pthread_mutex_unlock(&g_hook_lock);
    if (!h)
        return 0; /* end of the chain: nothing else to call */
    return run_hook(h, code, wp, lp);
}

/* ---- WH_CBT -------------------------------------------------------------------------------- */
LRESULT aw_hook_cbt(int code, WPARAM wp, LPARAM lp)
{
    if (!(aw_hook_mask & AW_HOOK_BIT(5)))
        return 0;
    return aw_hook_call(5, code, wp, lp);
}

LRESULT aw_hook_cbt_create(HWND h, void *csa, void *csw)
{
    if (!(aw_hook_mask & AW_HOOK_BIT(5)))
        return 0;
    AW_CBT_CREATEWND a = {csa, (HWND)0 /* HWND_TOP */}, w = {csw, (HWND)0};
    AW_CBT_CREATEWND *sa = tls_cbt_a, *sw = tls_cbt_w;
    tls_cbt_a = &a;
    tls_cbt_w = &w;
    LRESULT r = aw_hook_call(5, 3 /* HCBT_CREATEWND */, (WPARAM)h, (LPARAM)&w);
    tls_cbt_a = sa;
    tls_cbt_w = sw;
    return r;
}

/* ---- message loop hooks ----------------------------------------------------------------- */
typedef struct {
    POINT pt;
    HWND hwnd;
    UINT hit;
    ULONG_PTR extra;
} AW_MOUSEHOOKSTRUCT;

/* A message was retrieved by GetMessage / PeekMessage.  Returns nonzero when a WH_KEYBOARD or
 * WH_MOUSE hook asks for it to be discarded (only when it is being removed). */
int aw_hooks_on_message(MSG *m, int remove)
{
    unsigned mask = aw_hook_mask;
    int drop = 0;
    if (m->message >= 0x100 && m->message <= 0x105 && m->message != 0x102 && m->message != 0x103 &&
        (mask & AW_HOOK_BIT(2))) { /* WM_KEYDOWN, WM_KEYUP, WM_SYSKEYDOWN, WM_SYSKEYUP */
        if (aw_hook_call(2, remove ? HC_ACTION : HC_NOREMOVE, m->wParam, m->lParam) && remove)
            drop = 1;
    } else if (m->message >= 0x200 && m->message <= 0x20E && (mask & AW_HOOK_BIT(7))) {
        AW_MOUSEHOOKSTRUCT mh = {m->pt, m->hwnd, 1 /* HTCLIENT */, 0};
        if (aw_hook_call(7, remove ? HC_ACTION : HC_NOREMOVE, m->message, (LPARAM)&mh) && remove)
            drop = 1;
    }
    if (mask & AW_HOOK_BIT(3)) /* WH_GETMESSAGE sees the message last and may change it */
        aw_hook_call(3, HC_ACTION, remove ? PM_REMOVE : 0, (LPARAM)m);
    return drop;
}

/* CWPSTRUCT / CWPRETSTRUCT */
typedef struct {
    LPARAM lParam;
    WPARAM wParam;
    UINT message;
    HWND hwnd;
} AW_CWPSTRUCT;
typedef struct {
    LRESULT lResult;
    LPARAM lParam;
    WPARAM wParam;
    UINT message;
    HWND hwnd;
} AW_CWPRETSTRUCT;

void aw_hooks_callwnd(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    AW_CWPSTRUCT c = {lp, wp, msg, h};
    aw_hook_call(4, HC_ACTION, 1 /* sent by the current thread */, (LPARAM)&c);
}

void aw_hooks_callwndret(HWND h, UINT msg, WPARAM wp, LPARAM lp, LRESULT res)
{
    AW_CWPRETSTRUCT c = {res, lp, wp, msg, h};
    aw_hook_call(12, HC_ACTION, 1, (LPARAM)&c);
}

/* ---- low-level hooks, called for the X events before they become messages ---------------- */
typedef struct {
    DWORD vk, scan, flags, time;
    ULONG_PTR extra;
} AW_KBDLLHOOKSTRUCT;
typedef struct {
    POINT pt;
    DWORD data, flags, time;
    ULONG_PTR extra;
} AW_MSLLHOOKSTRUCT;

#define LLKHF_INJECTED 0x10
#define LLMHF_INJECTED 0x01

static int ll_key(const aw_plat_event *ev, int injected, ULONG_PTR extra)
{
    int down = ev->type == PEV_KEYDOWN;
    int sys = (ev->mods & AW_MOD_ALT) || ev->vk == 0x79 /* VK_F10 */;
    AW_KBDLLHOOKSTRUCT k;
    k.vk = (DWORD)ev->vk;
    k.scan = (DWORD)(ev->scancode & 0xFF);
    k.flags = ((ev->scancode & 0x100) ? 0x01 : 0) | ((ev->mods & AW_MOD_ALT) ? 0x20 : 0) | (down ? 0 : 0x80) |
              (injected ? LLKHF_INJECTED : 0);
    k.time = ev->time;
    k.extra = extra;
    UINT msg = down ? (sys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (sys ? WM_SYSKEYUP : WM_KEYUP);
    return aw_hook_call(13, HC_ACTION, msg, (LPARAM)&k) != 0;
}

int aw_hooks_ll_key(const aw_plat_event *ev) { return ll_key(ev, 0, 0); }
int aw_hooks_ll_key_injected(const aw_plat_event *ev, ULONG_PTR extra)
{
    return (aw_hook_mask & AW_HOOK_BIT(13)) && ll_key(ev, 1, extra);
}

static int ll_mouse(const aw_plat_event *ev, int injected, ULONG_PTR extra)
{
    UINT msg;
    DWORD data = 0;
    switch (ev->type) {
    case PEV_MOTION: msg = WM_MOUSEMOVE; break;
    case PEV_WHEEL:
        msg = ev->wheel_horizontal ? 0x020E /* WM_MOUSEHWHEEL */ : WM_MOUSEWHEEL;
        data = (DWORD)((int32_t)ev->wheel_delta << 16);
        break;
    case PEV_BUTTONDOWN:
    case PEV_BUTTONUP: {
        int down = ev->type == PEV_BUTTONDOWN;
        switch (ev->button) {
        case 1: msg = down ? WM_LBUTTONDOWN : WM_LBUTTONUP; break;
        case 2: msg = down ? WM_MBUTTONDOWN : WM_MBUTTONUP; break;
        case 3: msg = down ? WM_RBUTTONDOWN : WM_RBUTTONUP; break;
        default:
            msg = down ? WM_XBUTTONDOWN : WM_XBUTTONUP;
            data = (DWORD)((ev->button == 4 ? 1 : 2) << 16);
            break;
        }
        break;
    }
    default: return 0;
    }
    AW_MSLLHOOKSTRUCT m;
    m.pt.x = ev->root_x;
    m.pt.y = ev->root_y;
    m.data = data;
    m.flags = injected ? LLMHF_INJECTED : 0;
    m.time = ev->time;
    m.extra = extra;
    return aw_hook_call(14, HC_ACTION, msg, (LPARAM)&m) != 0;
}

int aw_hooks_ll_mouse(const aw_plat_event *ev) { return ll_mouse(ev, 0, 0); }
int aw_hooks_ll_mouse_injected(const aw_plat_event *ev, ULONG_PTR extra)
{
    return (aw_hook_mask & AW_HOOK_BIT(14)) && ll_mouse(ev, 1, extra);
}
