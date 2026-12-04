/* steamclient64: the Steam client behind a game's own steam_api64.dll, forwarded to the native
 * Linux steamclient.so.
 *
 * The game keeps the steam_api64.dll it ships (embedded like any other DLL), so every export,
 * the flat C API, callback and call-result dispatch and the interface versions the game was
 * built against are Valve's own code. That DLL finds the client through the registry
 * (HKCU\Software\Valve\Steam\ActiveProcess: SteamClientDll64, and pid for "is Steam running")
 * and loads it with LoadLibrary; this module is that client. Nothing here synthesizes an
 * ownership, identity or language value: every answer comes from the running native client.
 *
 * An interface the client returns is wrapped in a shim whose vtable is a set of static
 * trampolines. A call lands in steam_dispatch() with the Windows argument registers and stack,
 * which uses the tables generated from the Steamworks SDK headers (steam_abi_gen.h, by
 * tools/steam/gen_steam_abi.py) to rebuild the call for the SysV method:
 *   - the native vtable slot: MSVC lays overloaded methods out in reverse declaration order;
 *   - floating-point arguments: Windows passes them by position, SysV packs them;
 *   - struct returns: MSVC returns every struct from an instance method through a hidden
 *     pointer after `this`, SysV returns small ones in registers;
 *   - CGameID: by value on Windows, by invisible reference with GCC;
 *   - struct layouts: Windows packs the Steam structs to 8 bytes, Linux to 4, so pointers to
 *     them, callbacks and call results are converted between the two layouts;
 *   - returned interfaces are wrapped in turn; function pointers and objects the game hands to
 *     the client get SysV wrappers that call the game's code; paths are converted.
 *
 * The client exists only as a host shared library, so this module is linked only into a program
 * relinked with --steam (a dynamic ELF; see AGENTS.md). A static ELF has no dlopen: the client
 * then reports that it cannot start and the game continues without Steam. */
#include "aw.h"
#include "modules.h"
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#include <unistd.h>

#pragma weak dlopen
#pragma weak dlsym
#pragma weak dlerror
#pragma weak _DYNAMIC
extern char _DYNAMIC[] __attribute__((weak));

#define MS __attribute__((ms_abi))

/* ---- generated tables ---------------------------------------------------- */
struct steam_copy {
    uint16_t woff, uoff, len;
};
struct steam_struct {
    uint16_t wsize, usize, first, count;
};
struct steam_callback {
    int32_t id;
    uint16_t wsize, usize, conv;
};
struct steam_param {
    uint8_t index, kind;
    uint16_t data, data2;
};
struct steam_method {
    uint16_t native, sig, params;
    uint8_t ret, retinfo;
    uint16_t retsize, retconv;
    uint8_t manual;
};
struct steam_iface_abi {
    const char *version;
    uint32_t first;
    uint16_t count;
};
enum {
    STEAM_PARAM_END,
    STEAM_PARAM_SIN,        /* const struct pointer: Windows layout converted to Linux before */
    STEAM_PARAM_SINOUT,     /* struct pointer: converted before and back after */
    STEAM_PARAM_BYVAL_MEM,  /* struct by value: by reference on Windows, in the stack with SysV */
    STEAM_PARAM_PATH_IN,    /* Windows path in */
    STEAM_PARAM_PATH_OUT,   /* path written into a buffer: data = length argument */
    STEAM_PARAM_FN,         /* function pointer the client calls: data = STEAM_FN_* */
    STEAM_PARAM_RESPONSE,   /* object the client calls back: data = response class */
    STEAM_PARAM_NETMSG_IN,  /* SteamNetworkingMessage_t *const *: data = count arg | freedata<<8 */
    STEAM_PARAM_NETMSG_OUT, /* SteamNetworkingMessage_t **: data = freedata, data2 = release */
};
enum {
    STEAM_RET_INT,     /* rax (also void, bool, pointers) */
    STEAM_RET_FP,      /* xmm0 */
    STEAM_RET_REG,     /* Windows hidden pointer <- SysV registers (retinfo: classes) */
    STEAM_RET_MEM,     /* Windows hidden pointer <- SysV hidden pointer */
    STEAM_RET_IFACE,   /* an interface: wrapped (retinfo: version argument + 1, or retsize) */
    STEAM_RET_PATH,    /* a client-owned path */
    STEAM_RET_NETMSG,  /* SteamNetworkingMessage_t * (retsize: freedata, retconv: release) */
    STEAM_RET_CONVPTR, /* pointer to a client-owned struct with another layout */
};
enum {
    STEAM_FN_WARNING,
    STEAM_FN_CHECK_CALLBACK,
    STEAM_FN_POST_RESULT,
    STEAM_FN_VOID,
    STEAM_FN_NET_DEBUG,
    STEAM_FN_INPUT_ACTION,
    STEAM_FN_COUNT
};
#include "steam_abi_gen.h"

#define NELEM(a) (sizeof(a) / sizeof((a)[0]))

/* ---- the native client ---------------------------------------------------- */
typedef void *(*CreateInterfaceFn)(const char *, int *);
typedef int (*BGetCallbackFn)(int, void *, int *);
typedef int (*FreeLastCallbackFn)(int);
typedef int (*GetAPICallResultFn)(int, uint64_t, void *, int, int, uint8_t *);
typedef void (*ReleaseThreadLocalMemoryFn)(int);
typedef int (*IsKnownInterfaceFn)(const char *);
typedef void (*NotifyMissingInterfaceFn)(int, const char *);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_lib;
static int g_load_failed;
static CreateInterfaceFn p_CreateInterface;
static BGetCallbackFn p_BGetCallback;
static FreeLastCallbackFn p_FreeLastCallback;
static GetAPICallResultFn p_GetAPICallResult;
static ReleaseThreadLocalMemoryFn p_ReleaseThreadLocalMemory;
static IsKnownInterfaceFn p_IsKnownInterface;
static NotifyMissingInterfaceFn p_NotifyMissingInterface;

extern DWORD WINAPI __aw_kernel32_GetEnvironmentVariableA(const char *, char *, DWORD);

/* The client reads the app id from its environment; steam_api64.dll may have set it in the
 * program's (Windows) environment, from steam_appid.txt or the Steam launch. */
static void export_env(const char *name)
{
    char v[256];
    DWORD n = __aw_kernel32_GetEnvironmentVariableA(name, v, sizeof v);
    if (n && n < sizeof v)
        setenv(name, v, 1);
}

static int load_client(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_lib || g_load_failed) {
        int ok = g_lib != NULL;
        pthread_mutex_unlock(&g_lock);
        return ok;
    }
    if (!_DYNAMIC || !dlopen || !dlsym) {
        aw_log("steam: this program is a static ELF and cannot load the Steam client; relink "
               "with --steam and without --static");
        g_load_failed = 1;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    export_env("SteamAppId");
    export_env("SteamGameId");
    char p[4][4096];
    const char *c[6];
    int n = 0;
    const char *over = getenv("ANYWIN_STEAMCLIENT");
    const char *home = getenv("HOME");
    if (over && *over)
        c[n++] = over;
    if (home) {
        snprintf(p[0], sizeof p[0], "%s/.steam/sdk64/steamclient.so", home);
        snprintf(p[1], sizeof p[1], "%s/.local/share/Steam/linux64/steamclient.so", home);
        snprintf(p[2], sizeof p[2], "%s/.steam/steam/linux64/steamclient.so", home);
        c[n++] = p[0];
        c[n++] = p[1];
        c[n++] = p[2];
    }
    c[n++] = "steamclient.so";
    for (int i = 0; i < n && !g_lib; i++) {
        g_lib = dlopen(c[i], RTLD_NOW | RTLD_LOCAL);
        if (g_lib)
            TRACE("steam: loaded %s", c[i]);
        else
            TRACE("steam: %s: %s", c[i], dlerror ? dlerror() : "dlopen failed");
    }
    if (g_lib) {
        p_CreateInterface = (CreateInterfaceFn)dlsym(g_lib, "CreateInterface");
        p_BGetCallback = (BGetCallbackFn)dlsym(g_lib, "Steam_BGetCallback");
        p_FreeLastCallback = (FreeLastCallbackFn)dlsym(g_lib, "Steam_FreeLastCallback");
        p_GetAPICallResult = (GetAPICallResultFn)dlsym(g_lib, "Steam_GetAPICallResult");
        p_ReleaseThreadLocalMemory =
            (ReleaseThreadLocalMemoryFn)dlsym(g_lib, "Steam_ReleaseThreadLocalMemory");
        p_IsKnownInterface = (IsKnownInterfaceFn)dlsym(g_lib, "Steam_IsKnownInterface");
        p_NotifyMissingInterface = (NotifyMissingInterfaceFn)dlsym(g_lib, "Steam_NotifyMissingInterface");
        if (!p_CreateInterface) {
            aw_log("steam: the Steam client library has no CreateInterface");
            g_lib = NULL;
        }
    } else {
        aw_log("steam: the Steam client (steamclient.so) was not found; is Steam installed?");
    }
    if (!g_lib)
        g_load_failed = 1;
    int ok = g_lib != NULL;
    pthread_mutex_unlock(&g_lock);
    return ok;
}

/* Windows code called from a thread the client created needs a TEB of its own. */
static void ensure_win_thread(void)
{
    unsigned long gs = 0;
    if (syscall(SYS_arch_prctl, ARCH_GET_GS, &gs) == 0 && gs)
        return;
    pthread_attr_t attr;
    void *stack = NULL;
    size_t size = 0;
    if (!pthread_getattr_np(pthread_self(), &attr)) {
        pthread_attr_getstack(&attr, &stack, &size);
        pthread_attr_destroy(&attr);
    }
    aw_teb_create((uint8_t *)stack + size, size);
}

/* ---- struct layouts --------------------------------------------------------- */
static void conv_u2w(unsigned id, const void *u, void *w)
{
    const struct steam_struct *st = &steam_structs[id];
    memset(w, 0, st->wsize);
    for (unsigned k = 0; k < st->count; k++) {
        const struct steam_copy *c = &steam_copies[st->first + k];
        memcpy((char *)w + c->woff, (const char *)u + c->uoff, c->len);
    }
}

static void conv_w2u(unsigned id, const void *w, void *u)
{
    const struct steam_struct *st = &steam_structs[id];
    memset(u, 0, st->usize);
    for (unsigned k = 0; k < st->count; k++) {
        const struct steam_copy *c = &steam_copies[st->first + k];
        memcpy((char *)u + c->uoff, (const char *)w + c->woff, c->len);
    }
}

static int cb_cmp(const void *key, const void *elem)
{
    int id = *(const int *)key;
    const struct steam_callback *c = elem;
    return id < c->id ? -1 : id > c->id;
}

/* The callback struct versions with this id: [*first, *first + *n). */
static int cb_range(int id, const struct steam_callback **first)
{
    const struct steam_callback *c =
        bsearch(&id, steam_callbacks, NELEM(steam_callbacks), sizeof *c, cb_cmp);
    if (!c)
        return 0;
    while (c > steam_callbacks && c[-1].id == id)
        c--;
    int n = 0;
    while (c + n < steam_callbacks + NELEM(steam_callbacks) && c[n].id == id)
        n++;
    *first = c;
    return n;
}

/* The version of callback `id` the client sent in `usize` bytes. A struct the tables do not know
 * (a client newer than the headers) is matched by its longest known prefix. */
static const struct steam_callback *cb_by_usize(int id, int usize)
{
    const struct steam_callback *c, *best = NULL;
    int n = cb_range(id, &c);
    for (int i = 0; i < n; i++) {
        if (c[i].usize == usize)
            return &c[i];
        if (c[i].usize < usize && (!best || c[i].usize > best->usize))
            best = &c[i];
    }
    return best;
}

/* The version of callback `id` the game expects in `wsize` bytes. */
static const struct steam_callback *cb_by_wsize(int id, int wsize)
{
    const struct steam_callback *c, *best = NULL;
    int n = cb_range(id, &c);
    for (int i = 0; i < n; i++) {
        if (c[i].wsize == wsize)
            return &c[i];
        if (c[i].wsize < wsize && (!best || c[i].wsize > best->wsize))
            best = &c[i];
    }
    return best;
}

/* Windows copy of a callback struct the client produced; NULL when the layouts agree and the
 * original can be used. *wlen receives the Windows size. */
static void *cb_to_win(int id, const void *u, int ulen, int *wlen)
{
    const struct steam_callback *cb = cb_by_usize(id, ulen);
    *wlen = ulen;
    if (!cb || !cb->conv)
        return NULL;
    const struct steam_struct *st = &steam_structs[cb->conv];
    int extra = ulen - st->usize; /* bytes of a newer struct beyond the known prefix */
    *wlen = st->wsize + extra;
    char *w = malloc((size_t)*wlen);
    if (!w)
        return NULL;
    conv_u2w(cb->conv, u, w);
    if (extra > 0)
        memcpy(w + st->wsize, (const char *)u + st->usize, (size_t)extra);
    return w;
}

/* ---- paths ---------------------------------------------------------------- */
struct path_entry {
    char *unix_path, *win;
    struct path_entry *next;
};
static struct path_entry *g_paths;

/* A stable Windows form of a client-owned Unix path (controller glyphs). */
static const char *win_path_cached(const char *u)
{
    if (!u || !*u)
        return u;
    pthread_mutex_lock(&g_lock);
    for (struct path_entry *e = g_paths; e; e = e->next)
        if (!strcmp(e->unix_path, u)) {
            pthread_mutex_unlock(&g_lock);
            return e->win;
        }
    struct path_entry *e = calloc(1, sizeof *e);
    const char *ret = u;
    if (e && (e->unix_path = strdup(u)) && (e->win = aw_win_path(u))) {
        e->next = g_paths;
        g_paths = e;
        ret = e->win;
    } else if (e) {
        free(e->unix_path);
        free(e);
    }
    pthread_mutex_unlock(&g_lock);
    return ret;
}

/* ---- function pointers the client calls --------------------------------- */
static void *_Atomic g_fn[STEAM_FN_COUNT];

static void fn_warning(int severity, const char *msg)
{
    void (MS *f)(int, const char *) = atomic_load(&g_fn[STEAM_FN_WARNING]);
    if (f) {
        ensure_win_thread();
        f(severity, msg);
    }
}

/* The client asks whether anyone listens for a callback before posting it. Answering "yes"
 * delivers every callback through Steam_BGetCallback, where steam_api64.dll filters them: the
 * client may ask from its own threads, and calling the game there is not worth the risk. */
static uint32_t fn_check_callback(int id)
{
    (void)id;
    return 1;
}

/* In-process call results are not used by the client steam_api64.dll talks to; results come
 * through Steam_GetAPICallResult. */
static void fn_post_result(uint64_t call, void *data, uint32_t size, int id)
{
    (void)call, (void)data, (void)size, (void)id;
}

static void fn_void(void) {}

static void fn_net_debug(int type, const char *msg)
{
    void (MS *f)(int, const char *) = atomic_load(&g_fn[STEAM_FN_NET_DEBUG]);
    if (f) {
        ensure_win_thread();
        f(type, msg);
    }
}

static void fn_input_action(void *event)
{
    void (MS *f)(void *) = atomic_load(&g_fn[STEAM_FN_INPUT_ACTION]);
    if (!f)
        return;
    ensure_win_thread();
#if STEAM_CONV_INPUT_ACTION_EVENT
    char w[steam_structs[STEAM_CONV_INPUT_ACTION_EVENT].wsize];
    conv_u2w(STEAM_CONV_INPUT_ACTION_EVENT, event, w);
    f(w);
#else
    f(event);
#endif
}

static void *const g_fn_wrappers[STEAM_FN_COUNT] = {
    [STEAM_FN_WARNING] = (void *)fn_warning,
    [STEAM_FN_CHECK_CALLBACK] = (void *)fn_check_callback,
    [STEAM_FN_POST_RESULT] = (void *)fn_post_result,
    [STEAM_FN_VOID] = (void *)fn_void,
    [STEAM_FN_NET_DEBUG] = (void *)fn_net_debug,
    [STEAM_FN_INPUT_ACTION] = (void *)fn_input_action,
};

static uint64_t wrap_fn(unsigned kind, uint64_t win)
{
    if (!win || kind >= STEAM_FN_COUNT)
        return 0;
    atomic_store(&g_fn[kind], (void *)(uintptr_t)win);
    return (uint64_t)(uintptr_t)g_fn_wrappers[kind];
}

/* ---- matchmaking response objects ----------------------------------------- */
/* The game implements ISteamMatchmaking{ServerList,Ping,Players,Rules}Response (MSVC vtables,
 * no overloads, so declaration order) and the client calls them with SysV. Every method takes
 * integers or pointers, except AddPlayerToList's float; older SDKs have one argument fewer,
 * which forwarding two integer arguments covers. */
struct mm_proxy {
    void **vtable;
    void *win;
    struct mm_proxy *next;
};
static struct mm_proxy *g_proxies;

typedef void(MS *mm_fn)(void *, uint64_t, uint64_t);
#define MM_CALL(p, slot, a, b)                                                                     \
    do {                                                                                           \
        ensure_win_thread();                                                                       \
        ((mm_fn)(*(void ***)(p)->win)[slot])((p)->win, (a), (b));                                  \
    } while (0)

static void mm0(struct mm_proxy *p, uint64_t a, uint64_t b) { MM_CALL(p, 0, a, b); }
static void mm1(struct mm_proxy *p, uint64_t a, uint64_t b) { MM_CALL(p, 1, a, b); }
static void mm2(struct mm_proxy *p, uint64_t a, uint64_t b) { MM_CALL(p, 2, a, b); }

static void mm_ping_responded(struct mm_proxy *p, void *server)
{
    ensure_win_thread();
#if STEAM_CONV_GAMESERVERITEM
    char w[steam_structs[STEAM_CONV_GAMESERVERITEM].wsize];
    conv_u2w(STEAM_CONV_GAMESERVERITEM, server, w);
    server = w;
#endif
    ((void(MS *)(void *, void *))(*(void ***)p->win)[0])(p->win, server);
}

static void mm_add_player(struct mm_proxy *p, const char *name, int score, float played)
{
    ensure_win_thread();
    ((void(MS *)(void *, const char *, int, float))(*(void ***)p->win)[0])(p->win, name, score, played);
}

static void *g_mm_vtables[4][3] = {
    {(void *)mm0, (void *)mm1, (void *)mm2},              /* ServerList */
    {(void *)mm_ping_responded, (void *)mm1, (void *)mm2}, /* Ping */
    {(void *)mm_add_player, (void *)mm1, (void *)mm2},     /* Players */
    {(void *)mm0, (void *)mm1, (void *)mm2},              /* Rules */
};

static uint64_t wrap_response(unsigned kind, uint64_t win)
{
    if (!win || kind >= 4)
        return win;
    pthread_mutex_lock(&g_lock);
    struct mm_proxy *p = g_proxies;
    while (p && !(p->win == (void *)(uintptr_t)win && p->vtable == g_mm_vtables[kind]))
        p = p->next;
    if (!p && (p = calloc(1, sizeof *p))) {
        p->vtable = g_mm_vtables[kind];
        p->win = (void *)(uintptr_t)win;
        p->next = g_proxies;
        g_proxies = p;
    }
    pthread_mutex_unlock(&g_lock);
    return p ? (uint64_t)(uintptr_t)p : 0;
}

/* ---- SteamNetworkingMessage_t ---------------------------------------------- */
/* The game releases a message with the inline Release(), an ms_abi call through m_pfnRelease;
 * the client calls m_pfnRelease and m_pfnFreeData with SysV. A message the client hands out gets
 * a Windows wrapper in m_pfnRelease; one the game hands back (SendMessages, or Release() through
 * the wrapper) gets the client's function again, and a m_pfnFreeData the game set gets a SysV
 * wrapper that calls it. The offsets are the same in every SDK version (from the tables). */
#define NET_FN_MAX 8
static void *g_net_release[NET_FN_MAX];   /* the client's m_pfnRelease functions */
static void *g_net_freedata[NET_FN_MAX];  /* the client's own m_pfnFreeData functions */
static int g_net_nrelease, g_net_nfreedata;
static unsigned g_net_fd_off, g_net_rel_off;

static void net_to_native(void *msg, unsigned fd_off, unsigned rel_off);

#define NET_RELEASE_WRAPPER(k)                                                                     \
    static MS void net_release_##k(void *msg)                                                      \
    {                                                                                              \
        net_to_native(msg, g_net_fd_off, g_net_rel_off);                                           \
        ((void (*)(void *))g_net_release[k])(msg);                                                 \
    }
NET_RELEASE_WRAPPER(0)
NET_RELEASE_WRAPPER(1)
NET_RELEASE_WRAPPER(2)
NET_RELEASE_WRAPPER(3)
NET_RELEASE_WRAPPER(4)
NET_RELEASE_WRAPPER(5)
NET_RELEASE_WRAPPER(6)
NET_RELEASE_WRAPPER(7)
static void *const g_net_release_win[NET_FN_MAX] = {
    (void *)net_release_0, (void *)net_release_1, (void *)net_release_2, (void *)net_release_3,
    (void *)net_release_4, (void *)net_release_5, (void *)net_release_6, (void *)net_release_7,
};

struct net_free {
    void *msg, *win;
    struct net_free *next;
};
#define NET_FREE_BUCKETS 256
static struct net_free *g_net_free[NET_FREE_BUCKETS];

static unsigned net_bucket(const void *msg) { return (unsigned)(((uintptr_t)msg >> 4) % NET_FREE_BUCKETS); }

static void net_free_data(void *msg)
{
    void *win = NULL;
    pthread_mutex_lock(&g_lock);
    for (struct net_free **pp = &g_net_free[net_bucket(msg)]; *pp; pp = &(*pp)->next)
        if ((*pp)->msg == msg) {
            struct net_free *e = *pp;
            win = e->win;
            *pp = e->next;
            free(e);
            break;
        }
    pthread_mutex_unlock(&g_lock);
    if (win) {
        ensure_win_thread();
        ((void(MS *)(void *))win)(msg);
    }
}

/* index of fn in set[0, *n), added when absent; -1 when the set is full */
static int net_fn_index(void **set, int *n, void *fn)
{
    int k = 0;
    while (k < *n && set[k] != fn)
        k++;
    if (k == *n) {
        if (k == NET_FN_MAX)
            return -1;
        set[(*n)++] = fn;
    }
    return k;
}

static void net_from_native(void *msg, unsigned fd_off, unsigned rel_off)
{
    if (!msg)
        return;
    void **rel = (void **)((char *)msg + rel_off);
    void **fd = (void **)((char *)msg + fd_off);
    pthread_mutex_lock(&g_lock);
    g_net_fd_off = fd_off;
    g_net_rel_off = rel_off;
    int k = *rel ? net_fn_index(g_net_release, &g_net_nrelease, *rel) : -2;
    if (*fd && *fd != (void *)net_free_data)
        net_fn_index(g_net_freedata, &g_net_nfreedata, *fd);
    pthread_mutex_unlock(&g_lock);
    if (k >= 0)
        *rel = g_net_release_win[k];
    else if (k == -1)
        aw_log("steam: too many SteamNetworkingMessage_t release functions");
}

static void net_to_native(void *msg, unsigned fd_off, unsigned rel_off)
{
    if (!msg)
        return;
    void **rel = (void **)((char *)msg + rel_off);
    for (int k = 0; k < NET_FN_MAX; k++)
        if (*rel == g_net_release_win[k]) {
            *rel = g_net_release[k];
            break;
        }
    void **fd = (void **)((char *)msg + fd_off);
    if (!*fd || *fd == (void *)net_free_data)
        return;
    pthread_mutex_lock(&g_lock);
    int native = 0;
    for (int k = 0; k < g_net_nfreedata; k++)
        native |= g_net_freedata[k] == *fd;
    struct net_free *e = native ? NULL : malloc(sizeof *e);
    if (e) { /* the game's own function */
        e->msg = msg;
        e->win = *fd;
        e->next = g_net_free[net_bucket(msg)];
        g_net_free[net_bucket(msg)] = e;
        *fd = (void *)net_free_data;
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- interface shims ------------------------------------------------------- */
typedef struct steam_shim {
    void **vtable; /* what the game calls: the trampolines */
    void *native;
    const struct steam_iface_abi *abi; /* NULL: a version newer than the tables */
    char *version;
    struct steam_shim *next;
} steam_shim;

static steam_shim *g_shims;
extern char steam_trampolines[];
static void *g_tramp_vtable[STEAM_MAX_SLOTS + 64];

static int iface_cmp(const void *key, const void *elem)
{
    return strcmp((const char *)key, ((const struct steam_iface_abi *)elem)->version);
}

static void *wrap_native(void *native, const char *version)
{
    if (!native || !version)
        return native;
    pthread_mutex_lock(&g_lock);
    for (steam_shim *s = g_shims; s; s = s->next)
        if (s->native == native && !strcmp(s->version, version)) {
            pthread_mutex_unlock(&g_lock);
            return s;
        }
    if (!g_tramp_vtable[0])
        for (size_t i = 0; i < NELEM(g_tramp_vtable); i++)
            g_tramp_vtable[i] = steam_trampolines + 16 * i;
    steam_shim *s = calloc(1, sizeof *s);
    if (!s || !(s->version = strdup(version))) {
        free(s);
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    s->vtable = g_tramp_vtable;
    s->native = native;
    s->abi = bsearch(version, steam_ifaces, NELEM(steam_ifaces), sizeof steam_ifaces[0], iface_cmp);
    if (!s->abi)
        aw_log("steam: interface %s is newer than the known Steamworks SDKs; forwarding it slot "
               "by slot with integer arguments", version);
    s->next = g_shims;
    g_shims = s;
    pthread_mutex_unlock(&g_lock);
    TRACE("steam: interface %s -> %p", version, native);
    return s;
}

/* Static trampolines: slot i loads i and joins the common entry. Each is 16 bytes. */
__asm__(".text\n"
        ".p2align 4\n"
        ".globl steam_trampolines\n"
        "steam_trampolines:\n"
        ".set steam_slot, 0\n"
        ".rept " AW_STR(STEAM_MAX_SLOTS + 64) "\n"
        "    movl $steam_slot, %eax\n"
        "    jmp steam_win_entry\n"
        "    .p2align 4\n"
        "    .set steam_slot, steam_slot + 1\n"
        ".endr\n");

struct steam_ret {
    uint64_t rax;
    double xmm0;
};
struct steam_ret steam_dispatch(unsigned slot, const uint64_t *regs, const uint64_t *stack);

/* ms_abi entry: save what Windows expects preserved (rdi, rsi, xmm6-xmm15), hand the argument
 * registers and the caller's argument area to steam_dispatch (SysV), return its rax/xmm0. */
__asm__(".text\n"
        ".p2align 4\n"
        "steam_win_entry:\n"
        "    sub $0xf8, %rsp\n"
        "    mov %rdi, 0x00(%rsp)\n"
        "    mov %rsi, 0x08(%rsp)\n"
        "    movdqu %xmm6, 0x10(%rsp)\n"
        "    movdqu %xmm7, 0x20(%rsp)\n"
        "    movdqu %xmm8, 0x30(%rsp)\n"
        "    movdqu %xmm9, 0x40(%rsp)\n"
        "    movdqu %xmm10, 0x50(%rsp)\n"
        "    movdqu %xmm11, 0x60(%rsp)\n"
        "    movdqu %xmm12, 0x70(%rsp)\n"
        "    movdqu %xmm13, 0x80(%rsp)\n"
        "    movdqu %xmm14, 0x90(%rsp)\n"
        "    movdqu %xmm15, 0xa0(%rsp)\n"
        "    mov %rcx, 0xb0(%rsp)\n"
        "    mov %rdx, 0xb8(%rsp)\n"
        "    mov %r8, 0xc0(%rsp)\n"
        "    mov %r9, 0xc8(%rsp)\n"
        "    movq %xmm0, 0xd0(%rsp)\n"
        "    movq %xmm1, 0xd8(%rsp)\n"
        "    movq %xmm2, 0xe0(%rsp)\n"
        "    movq %xmm3, 0xe8(%rsp)\n"
        "    mov %eax, %edi\n"
        "    lea 0xb0(%rsp), %rsi\n"
        "    lea 0x100(%rsp), %rdx\n" /* entry rsp + 8: argument position p is at [rdx + 8p] */
        "    movabs $steam_dispatch, %rax\n"
        "    call *%rax\n"
        "    mov 0x00(%rsp), %rdi\n"
        "    mov 0x08(%rsp), %rsi\n"
        "    movdqu 0x10(%rsp), %xmm6\n"
        "    movdqu 0x20(%rsp), %xmm7\n"
        "    movdqu 0x30(%rsp), %xmm8\n"
        "    movdqu 0x40(%rsp), %xmm9\n"
        "    movdqu 0x50(%rsp), %xmm10\n"
        "    movdqu 0x60(%rsp), %xmm11\n"
        "    movdqu 0x70(%rsp), %xmm12\n"
        "    movdqu 0x80(%rsp), %xmm13\n"
        "    movdqu 0x90(%rsp), %xmm14\n"
        "    movdqu 0xa0(%rsp), %xmm15\n"
        "    add $0xf8, %rsp\n"
        "    ret\n");

/* Call fn with the SysV convention: six integer registers, eight vector registers and nstack
 * stack words; out receives rax, rdx, xmm0, xmm1. */
void steam_sysv_call(void *fn, const uint64_t *gpr, const uint64_t *xmm, const uint64_t *stack,
                     size_t nstack, uint64_t *out);
__asm__(".text\n"
        ".p2align 4\n"
        "steam_sysv_call:\n"
        "    push %rbp\n"
        "    mov %rsp, %rbp\n"
        "    push %rbx\n"
        "    push %r12\n"
        "    mov %rdi, %r11\n"
        "    mov %rsi, %rbx\n"
        "    mov %r9, %r12\n"
        "    lea 15(,%r8,8), %rax\n"
        "    and $-16, %rax\n"
        "    sub %rax, %rsp\n"
        "    xor %r10, %r10\n"
        "1:  cmp %r8, %r10\n"
        "    jae 2f\n"
        "    mov (%rcx,%r10,8), %rax\n"
        "    mov %rax, (%rsp,%r10,8)\n"
        "    inc %r10\n"
        "    jmp 1b\n"
        "2:  movq 0x00(%rdx), %xmm0\n"
        "    movq 0x08(%rdx), %xmm1\n"
        "    movq 0x10(%rdx), %xmm2\n"
        "    movq 0x18(%rdx), %xmm3\n"
        "    movq 0x20(%rdx), %xmm4\n"
        "    movq 0x28(%rdx), %xmm5\n"
        "    movq 0x30(%rdx), %xmm6\n"
        "    movq 0x38(%rdx), %xmm7\n"
        "    mov 0x00(%rbx), %rdi\n"
        "    mov 0x08(%rbx), %rsi\n"
        "    mov 0x10(%rbx), %rdx\n"
        "    mov 0x18(%rbx), %rcx\n"
        "    mov 0x20(%rbx), %r8\n"
        "    mov 0x28(%rbx), %r9\n"
        "    mov $8, %eax\n"
        "    call *%r11\n"
        "    mov %rax, 0x00(%r12)\n"
        "    mov %rdx, 0x08(%r12)\n"
        "    movq %xmm0, 0x10(%r12)\n"
        "    movq %xmm1, 0x18(%r12)\n"
        "    lea -16(%rbp), %rsp\n"
        "    pop %r12\n"
        "    pop %rbx\n"
        "    pop %rbp\n"
        "    ret\n");

#define MAX_ARGS 24
#define MAX_STACK 64

struct sysv_args {
    uint64_t gpr[6], xmm[8], stack[MAX_STACK];
    int ng, nx, ns;
};

static void push_int(struct sysv_args *a, uint64_t v)
{
    if (a->ng < 6)
        a->gpr[a->ng++] = v;
    else if (a->ns < MAX_STACK)
        a->stack[a->ns++] = v;
}

static void push_fp(struct sysv_args *a, uint64_t v)
{
    if (a->nx < 8)
        a->xmm[a->nx++] = v;
    else if (a->ns < MAX_STACK)
        a->stack[a->ns++] = v;
}

static void push_mem(struct sysv_args *a, const void *p, size_t size)
{
    size_t words = (size + 7) / 8;
    if (a->ns + words > MAX_STACK)
        return;
    memset(&a->stack[a->ns], 0, words * 8);
    memcpy(&a->stack[a->ns], p, size);
    a->ns += (int)words;
}

/* Windows argument at position pos (0 is `this`). */
static uint64_t warg(const uint64_t *regs, const uint64_t *stack, int pos, int fp)
{
    if (pos < 4)
        return fp ? regs[4 + pos] : regs[pos];
    return stack[pos];
}

/* ---- call results ---------------------------------------------------------- */
/* Fetch a call result the game expects in its layout (`wlen` bytes) from the client. */
static int api_call_result(void *native_fn, void *self, int pipe, uint64_t call, void *wbuf,
                           int wlen, int id, uint8_t *failed)
{
    const struct steam_callback *cb = cb_by_wsize(id, wlen);
    int ulen = wlen;
    void *ubuf = wbuf;
    if (cb && cb->conv) {
        const struct steam_struct *st = &steam_structs[cb->conv];
        ulen = st->usize + (wlen - st->wsize);
        if (!(ubuf = malloc((size_t)ulen)))
            return 0;
    }
    int ok;
    if (self) { /* ISteamUtils::GetAPICallResult(call, buf, len, id, failed) */
        uint64_t gpr[6] = {(uint64_t)(uintptr_t)self, call, (uint64_t)(uintptr_t)ubuf, (uint64_t)ulen,
                           (uint64_t)id, (uint64_t)(uintptr_t)failed};
        uint64_t xmm[8] = {0}, out[4];
        steam_sysv_call(native_fn, gpr, xmm, NULL, 0, out);
        ok = (uint8_t)out[0];
    } else {
        ok = ((GetAPICallResultFn)native_fn)(pipe, call, ubuf, ulen, id, failed) & 0xff;
    }
    if (ubuf != wbuf) {
        if (ok) {
            const struct steam_struct *st = &steam_structs[cb->conv];
            conv_u2w(cb->conv, ubuf, wbuf);
            if (ulen > st->usize)
                memcpy((char *)wbuf + st->wsize, (char *)ubuf + st->usize, (size_t)(ulen - st->usize));
        }
        free(ubuf);
    }
    return ok;
}

/* ---- dispatch -------------------------------------------------------------- */
/* ESteamNetworkingConfigValue callbacks (function pointers set with SetConfigValue). */
enum { NET_CFG_FIRST_CALLBACK = 201, NET_CFG_LAST_CALLBACK = 207, NET_CFG_PTR = 5 };
static void *_Atomic g_net_cfg_fn[NET_CFG_LAST_CALLBACK - NET_CFG_FIRST_CALLBACK + 1];
static const int g_net_cfg_cbid[] = {1221, 1222, 1281, 1251, 1252, 0, 1223};

#define NET_CFG_WRAPPER(n)                                                                         \
    static void net_cfg_##n(void *data)                                                            \
    {                                                                                              \
        void(MS * f)(void *) = atomic_load(&g_net_cfg_fn[n]);                                     \
        if (!f)                                                                                    \
            return;                                                                                \
        ensure_win_thread();                                                                       \
        const struct steam_callback *c, *best = NULL;                                              \
        int k = cb_range(g_net_cfg_cbid[n], &c);                                                   \
        for (int i = 0; i < k; i++)                                                                \
            if (!best || c[i].usize > best->usize)                                                 \
                best = &c[i];                                                                      \
        if (best && best->conv) {                                                                  \
            char w[steam_structs[best->conv].wsize];                                               \
            conv_u2w(best->conv, data, w);                                                         \
            f(w);                                                                                  \
        } else {                                                                                   \
            f(data);                                                                               \
        }                                                                                          \
    }
NET_CFG_WRAPPER(0)
NET_CFG_WRAPPER(1)
NET_CFG_WRAPPER(2)
NET_CFG_WRAPPER(3)
NET_CFG_WRAPPER(4)
NET_CFG_WRAPPER(6)
static void *const g_net_cfg_wrappers[] = {(void *)net_cfg_0, (void *)net_cfg_1, (void *)net_cfg_2,
                                           (void *)net_cfg_3, (void *)net_cfg_4, NULL,
                                           (void *)net_cfg_6};

struct steam_ret steam_dispatch(unsigned slot, const uint64_t *regs, const uint64_t *stack)
{
    struct steam_ret r = {0, 0};
    steam_shim *s = (steam_shim *)(uintptr_t)regs[0];
    void **nvt = *(void ***)s->native;
    static const struct steam_method unknown = {0, 0, 0, STEAM_RET_INT, 0, 0, 0, STEAM_MANUAL_NONE};
    const struct steam_method *m;
    const char *sig;
    unsigned native;
    if (s->abi) {
        if (slot >= s->abi->count) {
            aw_log("steam: %s has no method %u", s->version, slot);
            return r;
        }
        m = &steam_methods[s->abi->first + slot];
        sig = steam_strings + m->sig;
        native = m->native;
    } else {
        m = &unknown;
        sig = "iiiiiiii";
        native = slot;
    }
    if (m->manual == STEAM_MANUAL_DTOR)
        return r;
    if (m->manual == STEAM_MANUAL_UNSUPPORTED) {
        aw_log("steam: %s method %u is not supported", s->version, slot);
        return r;
    }
    void *fn = nvt[native];
    int nargs = (int)strlen(sig);
    if (nargs > MAX_ARGS)
        nargs = MAX_ARGS;
    int base = (m->ret == STEAM_RET_REG || m->ret == STEAM_RET_MEM) ? 2 : 1;
    void *wret = base == 2 ? (void *)(uintptr_t)warg(regs, stack, 1, 0) : NULL;
    uint64_t w[MAX_ARGS], orig[MAX_ARGS];
    for (int i = 0; i < nargs; i++)
        orig[i] = w[i] = warg(regs, stack, base + i, sig[i] == 'f');

    if (m->manual == STEAM_MANUAL_API_CALL_RESULT) {
        /* GetAPICallResult(SteamAPICall_t, void *, int, int, bool *) */
        r.rax = (uint64_t)api_call_result(fn, s->native, 0, w[0], (void *)(uintptr_t)w[1], (int)w[2],
                                          (int)w[3], (uint8_t *)(uintptr_t)w[4]);
        return r;
    }
    if (m->manual == STEAM_MANUAL_NET_CONFIG) {
        /* SetConfigValue(eValue, eScope, scopeObj, eDataType, const void *pArg) */
        int value = (int)w[0];
        if ((int)w[3] == NET_CFG_PTR && value >= NET_CFG_FIRST_CALLBACK &&
            value <= NET_CFG_LAST_CALLBACK && w[4]) {
            int n = value - NET_CFG_FIRST_CALLBACK;
            void *winfn = *(void **)(uintptr_t)w[4];
            if (!g_net_cfg_wrappers[n] && winfn) {
                aw_log("steam: networking config callback %d is not supported", value);
                return r;
            }
            atomic_store(&g_net_cfg_fn[n], winfn);
            static void *wrapper_slot[NELEM(g_net_cfg_wrappers)];
            wrapper_slot[n] = winfn ? g_net_cfg_wrappers[n] : NULL;
            w[4] = (uint64_t)(uintptr_t)&wrapper_slot[n];
        }
    }

    /* temporaries for converted arguments */
    void *tmp[MAX_ARGS] = {0};
    uint64_t gameid[MAX_ARGS];
    struct sysv_args a;
    a.ng = a.nx = a.ns = 0;
    const struct steam_param *pl = m->params ? &steam_params[m->params] : NULL;
    for (const struct steam_param *p = pl; p && p->kind != STEAM_PARAM_END; p++) {
        int i = p->index;
        if (i >= nargs)
            continue;
        switch (p->kind) {
        case STEAM_PARAM_SIN:
        case STEAM_PARAM_SINOUT: {
            if (!w[i])
                break;
            const struct steam_struct *st = &steam_structs[p->data];
            size_t n = p->data2 ? (size_t)(uint32_t)w[p->data2 - 1] : 1;
            char *u = calloc(n ? n : 1, st->usize);
            if (!u)
                break;
            for (size_t k = 0; k < n; k++)
                conv_w2u(p->data, (char *)(uintptr_t)w[i] + k * st->wsize, u + k * st->usize);
            tmp[i] = u;
            w[i] = (uint64_t)(uintptr_t)u;
            break;
        }
        case STEAM_PARAM_BYVAL_MEM: {
            const struct steam_struct *st = &steam_structs[p->data];
            char *u = calloc(1, st->usize);
            if (u && w[i])
                conv_w2u(p->data, (void *)(uintptr_t)w[i], u);
            tmp[i] = u;
            break;
        }
        case STEAM_PARAM_PATH_IN:
            if (w[i]) {
                tmp[i] = aw_unix_path((const char *)(uintptr_t)w[i]);
                if (tmp[i])
                    w[i] = (uint64_t)(uintptr_t)tmp[i];
            }
            break;
        case STEAM_PARAM_PATH_OUT: {
            uint32_t len = (uint32_t)w[p->data];
            if (w[i] && len && (tmp[i] = calloc(1, len)))
                w[i] = (uint64_t)(uintptr_t)tmp[i];
            break;
        }
        case STEAM_PARAM_FN:
            w[i] = wrap_fn(p->data, w[i]);
            break;
        case STEAM_PARAM_RESPONSE:
            w[i] = wrap_response(p->data, w[i]);
            break;
        case STEAM_PARAM_NETMSG_IN: {
            void **msgs = (void **)(uintptr_t)w[i];
            int count = (int)w[p->data & 0xff];
            for (int k = 0; msgs && k < count; k++)
                net_to_native(msgs[k], p->data >> 8, p->data2);
            break;
        }
        }
    }

    /* the SysV call */
    void *uret = NULL;
    if (m->ret == STEAM_RET_MEM) {
        if (m->retconv)
            uret = calloc(1, steam_structs[m->retconv].usize);
        push_int(&a, (uint64_t)(uintptr_t)(uret ? uret : wret));
    }
    push_int(&a, (uint64_t)(uintptr_t)s->native);
    for (int i = 0; i < nargs; i++)
        switch (sig[i]) {
        case 'f':
            push_fp(&a, w[i]);
            break;
        case 'g': /* CGameID: by invisible reference */
            gameid[i] = w[i];
            push_int(&a, (uint64_t)(uintptr_t)&gameid[i]);
            break;
        case 'm': {
            const struct steam_param *p = pl;
            while (p && p->kind != STEAM_PARAM_END && !(p->index == i && p->kind == STEAM_PARAM_BYVAL_MEM))
                p++;
            if (p && p->kind == STEAM_PARAM_BYVAL_MEM && tmp[i])
                push_mem(&a, tmp[i], steam_structs[p->data].usize);
            break;
        }
        default:
            push_int(&a, w[i]);
        }
    uint64_t out[4];
    steam_sysv_call(fn, a.gpr, a.xmm, a.stack, (size_t)a.ns, out);

    /* arguments after the call */
    for (const struct steam_param *p = pl; p && p->kind != STEAM_PARAM_END; p++) {
        int i = p->index;
        if (i >= nargs)
            continue;
        switch (p->kind) {
        case STEAM_PARAM_SINOUT:
            if (tmp[i]) {
                const struct steam_struct *st = &steam_structs[p->data];
                size_t n = p->data2 ? (size_t)(uint32_t)orig[p->data2 - 1] : 1;
                for (size_t k = 0; k < n; k++)
                    conv_u2w(p->data, (char *)tmp[i] + k * st->usize, (char *)(uintptr_t)orig[i] + k * st->wsize);
            }
            break;
        case STEAM_PARAM_PATH_OUT:
            if (tmp[i]) {
                uint32_t len = (uint32_t)orig[p->data];
                char *unix_path = tmp[i];
                char *win = unix_path[0] ? aw_win_path(unix_path) : NULL;
                const char *res = win ? win : unix_path;
                snprintf((char *)(uintptr_t)orig[i], len, "%s", res);
                if (p->data2 && (int32_t)out[0] > 0) /* GetAppInstallDir returns the length */
                    out[0] = (uint64_t)(uint32_t)((int32_t)out[0] + (int32_t)strlen(res) -
                                                  (int32_t)strlen(unix_path));
                free(win);
            }
            break;
        case STEAM_PARAM_NETMSG_OUT: {
            void **msgs = (void **)(uintptr_t)orig[i];
            int count = (int)(int32_t)out[0];
            for (int k = 0; msgs && k < count; k++)
                net_from_native(msgs[k], p->data, p->data2);
            break;
        }
        }
    }
    for (int i = 0; i < nargs; i++)
        free(tmp[i]);

    switch (m->ret) {
    case STEAM_RET_INT:
        r.rax = out[0];
        break;
    case STEAM_RET_FP:
        memcpy(&r.xmm0, &out[2], sizeof r.xmm0);
        break;
    case STEAM_RET_REG: {
        uint64_t eb[2] = {0, 0};
        int ni = 0, nsse = 0, n = (m->retinfo >> 4) & 3;
        for (int k = 0; k < n && k < 2; k++)
            eb[k] = (m->retinfo >> k & 1) ? out[2 + nsse++] : out[ni++];
        if (m->retconv)
            conv_u2w(m->retconv, eb, wret);
        else
            memcpy(wret, eb, m->retsize);
        r.rax = (uint64_t)(uintptr_t)wret;
        break;
    }
    case STEAM_RET_MEM:
        if (uret) {
            conv_u2w(m->retconv, uret, wret);
            free(uret);
        }
        r.rax = (uint64_t)(uintptr_t)wret;
        break;
    case STEAM_RET_IFACE: {
        const char *version = m->retinfo ? (const char *)(uintptr_t)orig[m->retinfo - 1]
                                         : steam_strings + m->retsize;
        r.rax = (uint64_t)(uintptr_t)wrap_native((void *)(uintptr_t)out[0], version);
        break;
    }
    case STEAM_RET_PATH:
        r.rax = (uint64_t)(uintptr_t)win_path_cached((const char *)(uintptr_t)out[0]);
        break;
    case STEAM_RET_NETMSG:
        net_from_native((void *)(uintptr_t)out[0], m->retsize, m->retconv);
        r.rax = out[0];
        break;
    case STEAM_RET_CONVPTR: {
        /* a client-owned struct: hand out a Windows copy that stays valid as long as the
         * client's (refreshed on every call) */
        void *u = (void *)(uintptr_t)out[0];
        if (!u)
            break;
        static struct conv_copy {
            void *u, *w;
            struct conv_copy *next;
        } *copies;
        pthread_mutex_lock(&g_lock);
        struct conv_copy *c = copies;
        while (c && c->u != u)
            c = c->next;
        if (!c && (c = calloc(1, sizeof *c)) && (c->w = malloc(steam_structs[m->retconv].wsize))) {
            c->u = u;
            c->next = copies;
            copies = c;
        }
        if (c && c->w)
            conv_u2w(m->retconv, u, c->w);
        pthread_mutex_unlock(&g_lock);
        r.rax = (uint64_t)(uintptr_t)(c ? c->w : NULL);
        break;
    }
    }
    return r;
}

/* ---- steamclient64 exports --------------------------------------------------- */
API(steamclient64, void *, CreateInterface, (const char *name, int *rc))
{
    if (rc)
        *rc = 1;
    if (!name || !load_client())
        return NULL;
    void *native = p_CreateInterface(name, rc);
    TRACE("steam: CreateInterface(%s) -> %p", name, native);
    return wrap_native(native, name);
}

/* CallbackMsg_t: HSteamUser, callback id, payload, size (pack 8 on Windows, 4 on Linux: the
 * offsets agree, only the trailing padding differs). */
struct callback_msg {
    int32_t user;
    int32_t id;
    uint8_t *param;
    int32_t size;
};

#define MAX_PIPES 8
static struct {
    int pipe;
    void *buf;
} g_cb_bufs[MAX_PIPES];

static void **cb_buf_slot(int pipe)
{
    int free_slot = -1;
    for (int i = 0; i < MAX_PIPES; i++) {
        if (g_cb_bufs[i].pipe == pipe)
            return &g_cb_bufs[i].buf;
        if (free_slot < 0 && !g_cb_bufs[i].pipe)
            free_slot = i;
    }
    if (free_slot < 0)
        return NULL;
    g_cb_bufs[free_slot].pipe = pipe;
    return &g_cb_bufs[free_slot].buf;
}

/* SteamAPICallCompleted_t: the result's size, which is the client's layout. */
#define CALL_COMPLETED_ID 703
struct call_completed {
    uint64_t call;
    int32_t id;
    uint32_t size;
};

API(steamclient64, int, Steam_BGetCallback, (int pipe, struct callback_msg *msg, int *call))
{
    if (!p_BGetCallback || !msg)
        return 0;
    struct callback_msg u;
    if (!(p_BGetCallback(pipe, &u, call) & 0xff))
        return 0;
    *msg = u;
    int wlen;
    void *w = cb_to_win(u.id, u.param, u.size, &wlen);
    if (u.id == CALL_COMPLETED_ID && u.size >= (int)sizeof(struct call_completed)) {
        /* the game sizes its Steam_GetAPICallResult buffer from this: give it its own layout */
        if (!w && (w = malloc((size_t)u.size)))
            memcpy(w, u.param, (size_t)u.size);
        if (w) {
            struct call_completed *cc = w;
            const struct steam_callback *cb = cb_by_usize(cc->id, (int)cc->size);
            if (cb && cb->conv)
                cc->size = steam_structs[cb->conv].wsize + (cc->size - steam_structs[cb->conv].usize);
            wlen = u.size;
        }
    }
    if (w) {
        pthread_mutex_lock(&g_lock);
        void **slot = cb_buf_slot(pipe);
        if (slot) {
            free(*slot);
            *slot = w;
        }
        pthread_mutex_unlock(&g_lock);
        if (slot) {
            msg->param = w;
            msg->size = wlen;
        } else {
            free(w);
        }
    }
    return 1;
}

API(steamclient64, int, Steam_FreeLastCallback, (int pipe))
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_PIPES; i++)
        if (g_cb_bufs[i].pipe == pipe) {
            free(g_cb_bufs[i].buf);
            g_cb_bufs[i].buf = NULL;
        }
    pthread_mutex_unlock(&g_lock);
    return p_FreeLastCallback ? p_FreeLastCallback(pipe) & 0xff : 0;
}

API(steamclient64, int, Steam_GetAPICallResult,
    (int pipe, uint64_t call, void *buf, int len, int id, uint8_t *failed))
{
    if (!p_GetAPICallResult)
        return 0;
    return api_call_result((void *)p_GetAPICallResult, NULL, pipe, call, buf, len, id, failed);
}

API(steamclient64, void, Steam_ReleaseThreadLocalMemory, (int thread_exit))
{
    if (p_ReleaseThreadLocalMemory)
        p_ReleaseThreadLocalMemory(thread_exit);
}

API(steamclient64, int, Steam_IsKnownInterface, (const char *version))
{
    return p_IsKnownInterface && version ? p_IsKnownInterface(version) & 0xff : 0;
}

API(steamclient64, void, Steam_NotifyMissingInterface, (int pipe, const char *version))
{
    if (p_NotifyMissingInterface)
        p_NotifyMissingInterface(pipe, version);
}

/* Crash reporting into Valve's minidump service: not forwarded. */
API(steamclient64, void, Breakpad_SteamMiniDumpInit, (uint32_t a, const char *b, const char *c)) {}
API(steamclient64, void, Breakpad_SteamSetAppID, (uint32_t appid)) {}
API(steamclient64, void, Breakpad_SteamSetSteamID, (uint64_t id)) {}
API(steamclient64, void, Breakpad_SteamWriteMiniDumpSetComment, (const char *comment)) {}
API(steamclient64, void, Breakpad_SteamWriteMiniDumpUsingExceptionInfoWithBuildId, (uint32_t a, uint32_t b)) {}

/* ---- advertising the client ----------------------------------------------- */
/* steam_api64.dll checks HKCU\Software\Valve\Steam\ActiveProcess: pid must be a running process
 * ("is Steam running") and SteamClientDll64 is the client it loads. The pid is the native Steam
 * client's, so a game started while Steam is closed is told so, as on Windows. */
#define HKEY_CURRENT_USER ((HKEY)(uintptr_t)0x80000001)
extern LONG WINAPI __aw_advapi32_RegCreateKeyExA(HKEY, const char *, DWORD, char *, DWORD, DWORD,
                                                 void *, HKEY *, DWORD *);
extern LONG WINAPI __aw_advapi32_RegSetValueExA(HKEY, const char *, DWORD, DWORD, const BYTE *, DWORD);
extern LONG WINAPI __aw_advapi32_RegCloseKey(HKEY);

static DWORD steam_pid(void)
{
    const char *home = getenv("HOME");
    char path[4096];
    if (!home)
        return 0;
    snprintf(path, sizeof path, "%s/.steam/steam.pid", home);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    long pid = 0;
    if (fscanf(f, "%ld", &pid) != 1)
        pid = 0;
    fclose(f);
    return pid > 0 && kill((pid_t)pid, 0) == 0 ? (DWORD)pid : 0;
}

static void set_sz(HKEY k, const char *name, const char *v)
{
    __aw_advapi32_RegSetValueExA(k, name, 0, 1 /* REG_SZ */, (const BYTE *)v, (DWORD)strlen(v) + 1);
}

static void steam_publish(void)
{
    HKEY k;
    DWORD pid = steam_pid();
    if (!_DYNAMIC)
        pid = 0; /* a static ELF cannot load the client: Steam is "not running" for it */
    if (!__aw_advapi32_RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", 0, NULL, 0,
                                       0xf003f, NULL, &k, NULL)) {
        set_sz(k, "SteamPath", "C:\\Program Files (x86)\\Steam");
        set_sz(k, "SteamExe", "C:\\Program Files (x86)\\Steam\\steam.exe");
        __aw_advapi32_RegCloseKey(k);
    }
    if (!__aw_advapi32_RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", 0,
                                       NULL, 0, 0xf003f, NULL, &k, NULL)) {
        set_sz(k, "SteamClientDll64", "C:\\Program Files (x86)\\Steam\\steamclient64.dll");
        set_sz(k, "SteamClientDll", "C:\\Program Files (x86)\\Steam\\steamclient.dll");
        set_sz(k, "Universe", "Public");
        __aw_advapi32_RegSetValueExA(k, "pid", 0, 4 /* REG_DWORD */, (const BYTE *)&pid, sizeof pid);
        __aw_advapi32_RegCloseKey(k);
    }
    TRACE("steam: advertised the client, Steam pid %u", (unsigned)pid);
}
AW_PROCESS_INIT(steam_publish)
