/* anywin runtime - comctl32 window subclassing: SetWindowSubclass, GetWindowSubclass,
 * RemoveWindowSubclass and DefSubclassProc (ordinals 410..413 of comctl32 v6).
 *
 * A subclassed window has one chain of (proc, id, refdata) records and its window procedure is
 * replaced by subclass_wndproc, which calls the most recently installed record first.
 * DefSubclassProc passes the message to the next record and, past the last one, to the window
 * procedure the window had before the first subclass was installed. Records are called with the
 * id and refdata they were installed with.
 *
 * Reentrancy: a message sent to the window from inside a subclass procedure starts a new walk of
 * the chain, and a procedure may remove itself or another record while it runs. A record that is
 * removed while any walk is in progress is only marked dead and is skipped; the memory goes when
 * the last walk has returned, so a walk holding a pointer into the chain never reads freed memory.
 * The walk's position lives in a per-thread stack of contexts (a window belongs to one thread, and
 * so does every walk over its chain), which is how DefSubclassProc finds the record that called it.
 *
 * Removing the last record puts the original window procedure back, unless the program has
 * replaced the window procedure again on top of ours; then the empty chain stays and passes
 * messages straight to the original procedure. WM_NCDESTROY takes the whole chain down: when it
 * reaches the original procedure the original is called, restored and the chain freed. */
#include "aw.h"
#include <pthread.h>

#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_INVALID_WINDOW_HANDLE 1400
#define WM_NCDESTROY_L 0x0082
#define GWLP_WNDPROC_L (-4)

typedef LRESULT(WINAPI *SUBCLASSPROC)(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

LONG_PTR WINAPI __aw_user32_SetWindowLongPtrW(HWND h, int idx, LONG_PTR v);
LONG_PTR WINAPI __aw_user32_GetWindowLongPtrW(HWND h, int idx);
LRESULT WINAPI __aw_user32_CallWindowProcW(WNDPROC proc, HWND h, UINT msg, WPARAM wp, LPARAM lp);
LRESULT WINAPI __aw_user32_DefWindowProcW(HWND h, UINT msg, WPARAM wp, LPARAM lp);
BOOL WINAPI __aw_user32_IsWindow(HWND h);
DWORD WINAPI __aw_user32_GetWindowThreadProcessId(HWND h, DWORD *pid);

struct sub {
    struct sub *next; /* towards the original procedure */
    SUBCLASSPROC proc;
    UINT_PTR id;
    DWORD_PTR ref;
    int dead;
};

struct chain {
    struct chain *next;
    HWND hwnd;
    WNDPROC orig;
    struct sub *head;
    int walks;      /* walks in progress over this chain */
    int unhooked;   /* the original procedure has been put back (or the window is gone) */
};

/* position of one walk: the record whose procedure is running */
struct ctx {
    struct ctx *prev;
    struct chain *chain;
    struct sub *cur;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct chain *chains;
static __thread struct ctx *ctx_top;

static LRESULT WINAPI subclass_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp);

static struct chain *chain_find(HWND h)
{
    for (struct chain *c = chains; c; c = c->next)
        if (c->hwnd == h)
            return c;
    return NULL;
}

static struct sub *sub_find(struct chain *c, SUBCLASSPROC proc, UINT_PTR id)
{
    for (struct sub *s = c->head; s; s = s->next)
        if (!s->dead && s->proc == proc && s->id == id)
            return s;
    return NULL;
}

static struct sub *first_live(struct sub *s)
{
    while (s && s->dead)
        s = s->next;
    return s;
}

/* frees the dead records and, once unhooked, the chain; called with the lock held */
static void chain_reap(struct chain *c)
{
    if (c->walks)
        return;
    struct sub **pp = &c->head;
    while (*pp) {
        struct sub *s = *pp;
        if (s->dead) {
            *pp = s->next;
            free(s);
        } else
            pp = &s->next;
    }
    if (c->unhooked) /* already out of the table when unhooked; no walk holds it any more */
        free(c);
}

static void chain_unlink(struct chain *c)
{
    for (struct chain **pp = &chains; *pp; pp = &(*pp)->next)
        if (*pp == c) {
            *pp = c->next;
            return;
        }
}

/* calls the original window procedure of the chain */
static LRESULT call_orig(struct chain *c, HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT r = c->orig ? __aw_user32_CallWindowProcW(c->orig, h, msg, wp, lp)
                        : __aw_user32_DefWindowProcW(h, msg, wp, lp);
    if (msg == WM_NCDESTROY_L) {
        /* the window is going away: put the original back and drop the whole chain */
        pthread_mutex_lock(&lock);
        if (!c->unhooked) {
            if (__aw_user32_GetWindowLongPtrW(h, GWLP_WNDPROC_L) == (LONG_PTR)subclass_wndproc)
                __aw_user32_SetWindowLongPtrW(h, GWLP_WNDPROC_L, (LONG_PTR)c->orig);
            for (struct sub *s = c->head; s; s = s->next)
                s->dead = 1;
            chain_unlink(c);
            c->unhooked = 1;
        }
        pthread_mutex_unlock(&lock);
    }
    return r;
}

/* runs record `s` (or the original procedure when there is none) for one message */
static LRESULT run_from(struct chain *c, struct sub *s, HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!s)
        return call_orig(c, h, msg, wp, lp);
    struct ctx cx = {ctx_top, c, s};
    ctx_top = &cx;
    LRESULT r = s->proc(h, msg, wp, lp, s->id, s->ref);
    ctx_top = cx.prev;
    return r;
}

static LRESULT WINAPI subclass_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    pthread_mutex_lock(&lock);
    struct chain *c = chain_find(h);
    struct sub *s = NULL;
    if (c) {
        c->walks++;
        s = first_live(c->head);
    }
    pthread_mutex_unlock(&lock);
    if (!c) /* the chain is gone but the procedure is still installed: nothing to forward to */
        return __aw_user32_DefWindowProcW(h, msg, wp, lp);
    LRESULT r = run_from(c, s, h, msg, wp, lp);
    pthread_mutex_lock(&lock);
    c->walks--;
    chain_reap(c);
    pthread_mutex_unlock(&lock);
    return r;
}

API(comctl32, BOOL, SetWindowSubclass, (HWND h, SUBCLASSPROC proc, UINT_PTR id, DWORD_PTR ref))
{
    if (!proc) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!__aw_user32_IsWindow(h)) {
        aw_set_last_error(ERR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    if (__aw_user32_GetWindowThreadProcessId(h, NULL) != aw_current_tid()) {
        aw_set_last_error(ERR_ACCESS_DENIED); /* a window is subclassed from its own thread */
        return FALSE;
    }
    pthread_mutex_lock(&lock);
    struct chain *c = chain_find(h);
    if (c) {
        struct sub *old = sub_find(c, proc, id);
        if (old) { /* the same (proc, id) again only replaces the reference data */
            old->ref = ref;
            pthread_mutex_unlock(&lock);
            return TRUE;
        }
    }
    struct sub *s = calloc(1, sizeof *s);
    if (!s) {
        pthread_mutex_unlock(&lock);
        aw_set_last_error(ERR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    if (!c) {
        c = calloc(1, sizeof *c);
        if (!c) {
            pthread_mutex_unlock(&lock);
            free(s);
            aw_set_last_error(ERR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        c->hwnd = h;
        c->orig = (WNDPROC)__aw_user32_GetWindowLongPtrW(h, GWLP_WNDPROC_L);
        c->next = chains;
        chains = c;
        __aw_user32_SetWindowLongPtrW(h, GWLP_WNDPROC_L, (LONG_PTR)subclass_wndproc);
    } else if (__aw_user32_GetWindowLongPtrW(h, GWLP_WNDPROC_L) != (LONG_PTR)subclass_wndproc) {
        /* the program put its own procedure on top of ours: take the top position back so
         * that the chain sees the messages again; the other procedure becomes the one we call last */
        c->orig = (WNDPROC)__aw_user32_GetWindowLongPtrW(h, GWLP_WNDPROC_L);
        __aw_user32_SetWindowLongPtrW(h, GWLP_WNDPROC_L, (LONG_PTR)subclass_wndproc);
    }
    s->proc = proc;
    s->id = id;
    s->ref = ref;
    s->next = c->head;
    c->head = s; /* the newest record is called first */
    pthread_mutex_unlock(&lock);
    return TRUE;
}

API(comctl32, BOOL, GetWindowSubclass, (HWND h, SUBCLASSPROC proc, UINT_PTR id, DWORD_PTR *ref))
{
    pthread_mutex_lock(&lock);
    struct chain *c = chain_find(h);
    struct sub *s = c ? sub_find(c, proc, id) : NULL;
    if (s && ref)
        *ref = s->ref;
    pthread_mutex_unlock(&lock);
    return s != NULL;
}

API(comctl32, BOOL, RemoveWindowSubclass, (HWND h, SUBCLASSPROC proc, UINT_PTR id))
{
    pthread_mutex_lock(&lock);
    struct chain *c = chain_find(h);
    struct sub *s = c ? sub_find(c, proc, id) : NULL;
    if (!s) {
        pthread_mutex_unlock(&lock);
        return FALSE;
    }
    s->dead = 1;
    if (!first_live(c->head)) {
        /* the last record is gone: the original procedure goes back if ours is still the top one;
         * if the program installed its own on top, the empty chain stays as a pass-through */
        if (__aw_user32_GetWindowLongPtrW(h, GWLP_WNDPROC_L) == (LONG_PTR)subclass_wndproc) {
            __aw_user32_SetWindowLongPtrW(h, GWLP_WNDPROC_L, (LONG_PTR)c->orig);
            chain_unlink(c);
            c->unhooked = 1;
        }
    }
    chain_reap(c);
    pthread_mutex_unlock(&lock);
    return TRUE;
}

API(comctl32, LRESULT, DefSubclassProc, (HWND h, UINT msg, WPARAM wp, LPARAM lp))
{
    struct ctx *cx = ctx_top;
    while (cx && cx->chain->hwnd != h)
        cx = cx->prev; /* the walk of this window (an outer walk of another window may be between) */
    if (!cx) { /* not called from a subclass procedure */
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    struct chain *c = cx->chain;
    pthread_mutex_lock(&lock);
    struct sub *next = first_live(cx->cur->next);
    pthread_mutex_unlock(&lock);
    if (!next) {
        return call_orig(c, h, msg, wp, lp);
    }
    struct ctx inner = {ctx_top, c, next};
    ctx_top = &inner;
    LRESULT r = next->proc(h, msg, wp, lp, next->id, next->ref);
    ctx_top = inner.prev;
    return r;
}
