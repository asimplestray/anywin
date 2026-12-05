/* vulkan_1 namespace (vulkan-1.dll): the Windows Vulkan loader on top of the host's libvulkan.so.1.
 *
 * Vulkan structures have the same layout on Win64 and x86-64 Linux, so almost every command is passed
 * through unchanged by a generated ms_abi -> SysV thunk (vulkan_thunks.c, tools/gen_vk_thunks.py) that
 * jumps through vk_slot[i].  On x86 (PE32) the thunks are stdcall -> cdecl and convert the structures
 * whose layout differs (Win32 aligns 64-bit members to 8, the host's i386 libvulkan to 4): see
 * vulkan_conv32.c, and vulkan_x86.c for the x86-only commands and callbacks.  This file holds what is not
 * a plain pass-through:
 *  - vkGetInstanceProcAddr / vkGetDeviceProcAddr: name -> thunk, filling vk_slot[] from the host;
 *  - the window system: VK_KHR_win32_surface is offered to the program and backed by the host's
 *    VK_KHR_xcb_surface.  vkCreateWin32SurfaceKHR gives the HWND an X child window covering its client
 *    area inside the top-level X window (created by the runtime's own X client; aw_vk_sync() keeps it in
 *    step with the HWND) and creates the host surface on it through a libxcb connection;
 *  - extensions whose structures carry ms_abi callbacks the host would call (debug utils / report,
 *    device memory report, direct driver loading) and the Linux window-system extensions are hidden;
 *    pAllocator is replaced by NULL in every thunk.
 *
 * The host libraries are dlopened (libvulkan.so.1, libxcb.so.1), which only works in a dynamically linked
 * executable: the relinker links programs that refer to vulkan-1.dll dynamically (the GPU driver exists
 * only as a shared library; see AGENTS.md).  In a static executable or without a Vulkan driver every
 * entry point fails cleanly (VK_ERROR_INITIALIZATION_FAILED / NULL / 0 extensions), as on a Windows
 * machine without a Vulkan driver. */
#include "user32_int.h"
#include <dlfcn.h>
#include <pthread.h>
#if AW_X86
#include "vulkan_conv.h"
/* the host can call the program's allocation callbacks (converted to cdecl); on x86-64 pAllocator is NULL */
#define VK_ALLOC(a) aw_vk_alloc_conv(a)
#else
#define VK_ALLOC(a) ((void)(a), (const void *)NULL)
#endif

#if AW_X86
/* The host's i386 libraries assume a 16-byte aligned stack at their entry; a Windows x86 caller gives 4.
 * -mstackrealign alone realigns only the functions that need it themselves, so every function that calls
 * into the host is marked to realign (the generated thunks do the same). */
#define VKA __attribute__((force_align_arg_pointer))
#else
#define VKA
#endif

#pragma weak dlopen
#pragma weak dlsym
extern char _DYNAMIC[] __attribute__((weak));

/* ------------------------------------------------------------------ the Vulkan types used here */
typedef int32_t VkResult;
typedef uint32_t VkBool32;
typedef void *VkInstance, *VkPhysicalDevice, *VkDevice;
typedef uint64_t VkSurfaceKHR;
typedef void (*PFN_void)(void);
#define VK_SUCCESS 0
#define VK_INCOMPLETE 5
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_ERROR_EXTENSION_NOT_PRESENT (-7)
#define VK_ERROR_NATIVE_WINDOW_IN_USE_KHR (-1000000001)
#define ST_INSTANCE_CREATE_INFO 1
#define ST_XCB_SURFACE_CREATE_INFO 1000005000
#define ST_DEBUG_REPORT_CALLBACK_CREATE_INFO 1000011000
#define ST_DEBUG_UTILS_MESSENGER_CREATE_INFO 1000128004
#define ST_DEVICE_DEVICE_MEMORY_REPORT_CREATE_INFO 1000284001
#define ST_DIRECT_DRIVER_LOADING_LIST 1000459001

typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} VkExtensionProperties;
typedef struct {
    int32_t sType;
    const void *pNext;
} VkBase;
typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    const void *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;
typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t queueCreateInfoCount;
    const void *pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo;
typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    HINSTANCE hinstance;
    HWND hwnd;
} VkWin32SurfaceCreateInfoKHR;
typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    void *connection;
    uint32_t window;
} VkXcbSurfaceCreateInfoKHR;

/* generated table (vulkan_thunks.c) */
extern const int vk_ncmds;
extern void *vk_slot[];
extern const char *const vk_names[];
extern const unsigned char vk_level[];
extern void *const vk_stub[];
extern const int vk_next;
extern const char *const vk_ext_names[];
#if AW_X86
extern const unsigned char vk_cmd_ok[];                 /* commands that can be converted */
extern const char *const vk_x86_hidden_ext[];           /* extensions that cannot */
extern const char *const vk_x86_extra_ext[];            /* callback extensions that can */
#endif

/* ------------------------------------------------------------------ host side (SysV) */
typedef PFN_void (*pfn_gipa)(VkInstance, const char *);
typedef PFN_void (*pfn_gdpa)(VkDevice, const char *);
typedef VkResult (*pfn_create_instance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef VkResult (*pfn_enum_inst_ext)(const char *, uint32_t *, VkExtensionProperties *);
typedef VkResult (*pfn_enum_dev_ext)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);
typedef VkResult (*pfn_enum_layers)(uint32_t *, void *);
typedef VkResult (*pfn_enum_version)(uint32_t *);
typedef VkResult (*pfn_create_xcb)(VkInstance, const VkXcbSurfaceCreateInfoKHR *, const void *, VkSurfaceKHR *);
typedef VkBool32 (*pfn_xcb_support)(VkPhysicalDevice, uint32_t, void *, uint32_t);
typedef void (*pfn_destroy_surface)(VkInstance, VkSurfaceKHR, const void *);
typedef VkResult (*pfn_create_device)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);

static struct {
    pthread_once_t once;
    int ok, has_xcb;
    void *lib, *xcb_lib;
    pfn_gipa gipa;
    pfn_create_instance create_instance;
    pfn_enum_inst_ext enum_inst_ext;
    pfn_enum_layers enum_layers;
    pfn_enum_version enum_version;
    /* libxcb, opened on the first surface */
    pthread_mutex_t xcb_mu;
    void *conn;
    void *(*xcb_connect)(const char *, int *);
    int (*xcb_connection_has_error)(void *);
} V = {.once = PTHREAD_ONCE_INIT, .xcb_mu = PTHREAD_MUTEX_INITIALIZER};

static VkInstance g_instance; /* last instance created: device-level trampolines come from it */

/* Extensions the program sees: only those in the generated list (vk_ext_names: every command they add
 * has a thunk; the ones whose structures carry callbacks the host would call with the SysV ABI, such as
 * debug utils, are left out by the generator) and none of the Linux window systems, whose handles the
 * program does not have. */
static const char *const hidden_ext[] = {"VK_KHR_xlib_surface", "VK_KHR_xcb_surface", "VK_KHR_wayland_surface",
                                         "VK_EXT_acquire_xlib_display", NULL};
/* commands of those extensions: vkGet*ProcAddr returns NULL for them */
static const char *const blocked_cmds[] = {
    "vkCreateXlibSurfaceKHR", "vkGetPhysicalDeviceXlibPresentationSupportKHR", "vkCreateXcbSurfaceKHR",
    "vkGetPhysicalDeviceXcbPresentationSupportKHR", "vkCreateWaylandSurfaceKHR",
    "vkGetPhysicalDeviceWaylandPresentationSupportKHR", "vkAcquireXlibDisplayEXT", "vkGetRandROutputDisplayEXT",
#if !AW_X86 /* x86 wraps the callbacks (vulkan_x86.c) */
    "vkCreateDebugUtilsMessengerEXT", "vkDestroyDebugUtilsMessengerEXT", "vkSubmitDebugUtilsMessageEXT",
    "vkCreateDebugReportCallbackEXT", "vkDestroyDebugReportCallbackEXT", "vkDebugReportMessageEXT",
#endif
    NULL};

static int in_list(const char *const *l, const char *s)
{
    for (; *l; l++)
        if (!strcmp(*l, s))
            return 1;
    return 0;
}

static int sorted_index(const char *const *tab, int n, const char *name)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(name, tab[mid]);
        if (!c)
            return mid;
        if (c < 0)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return -1;
}

static int cmd_index(const char *name) { return sorted_index(vk_names, vk_ncmds, name); }
int aw_vk_cmd_index(const char *name) { return cmd_index(name); }

/* a command that the program may be given (x86: one the thunks can convert) */
static int cmd_offered(int i)
{
#if AW_X86
    return vk_cmd_ok[i];
#else
    (void)i;
    return 1;
#endif
}

static int ext_visible(const char *name)
{
#if AW_X86
    if (in_list(vk_x86_hidden_ext, name))
        return 0;
#endif
#if AW_X86
    if (in_list(vk_x86_extra_ext, name))
        return 1;
#endif
    return sorted_index(vk_ext_names, vk_next, name) >= 0 && !in_list(hidden_ext, name);
}

void aw_vk_scale_install(void);

static void init_once(void)
{
    if (!_DYNAMIC || !dlopen || !dlsym)
        return;
    V.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!V.lib)
        V.lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!V.lib) {
        TRACE("vulkan: no libvulkan.so.1 on the host");
        return;
    }
    V.gipa = (pfn_gipa)dlsym(V.lib, "vkGetInstanceProcAddr");
    if (!V.gipa)
        return;
    V.create_instance = (pfn_create_instance)V.gipa(NULL, "vkCreateInstance");
    V.enum_inst_ext = (pfn_enum_inst_ext)V.gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    V.enum_layers = (pfn_enum_layers)V.gipa(NULL, "vkEnumerateInstanceLayerProperties");
    V.enum_version = (pfn_enum_version)V.gipa(NULL, "vkEnumerateInstanceVersion");
    if (!V.create_instance || !V.enum_inst_ext)
        return;
    /* commands the program may import from vulkan-1.dll directly: the loader's exported trampolines
     * dispatch on the handle, so they are right for every instance and device */
    for (int i = 0; i < vk_ncmds; i++)
        if (!vk_slot[i])
            vk_slot[i] = dlsym(V.lib, vk_names[i]);
    uint32_t n = 0;
    if (V.enum_inst_ext(NULL, &n, NULL) == VK_SUCCESS && n) {
        VkExtensionProperties *p = calloc(n, sizeof *p);
        if (p && V.enum_inst_ext(NULL, &n, p) >= 0)
            for (uint32_t i = 0; i < n; i++)
                if (!strcmp(p[i].extensionName, "VK_KHR_xcb_surface"))
                    V.has_xcb = 1;
        free(p);
    }
    aw_vk_scale_install(); /* vulkan_scale.c: swap chains of windows shown scaled */
    V.ok = 1;
    TRACE("vulkan: host loader ready%s", V.has_xcb ? ", xcb surfaces" : ", no window system");
}

static int vk_init(void)
{
    pthread_once(&V.once, init_once);
    return V.ok;
}

/* the libxcb connection the host driver presents through (one per process) */
static void *xcb_conn(void)
{
    pthread_mutex_lock(&V.xcb_mu);
    if (!V.conn && !V.xcb_lib) {
        V.xcb_lib = dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
        if (V.xcb_lib) {
            V.xcb_connect = (void *(*)(const char *, int *))dlsym(V.xcb_lib, "xcb_connect");
            V.xcb_connection_has_error = (int (*)(void *))dlsym(V.xcb_lib, "xcb_connection_has_error");
        }
        if (V.xcb_connect && V.xcb_connection_has_error) {
            void *c = V.xcb_connect(NULL, NULL);
            if (c && !V.xcb_connection_has_error(c))
                V.conn = c;
            else
                TRACE("vulkan: xcb_connect failed");
        }
    }
    void *c = V.conn;
    pthread_mutex_unlock(&V.xcb_mu);
    return c;
}

/* ------------------------------------------------------------------ per-HWND X child windows */
struct vkwin {
    struct vkwin *next;
    HWND hwnd;
    uint32_t xid;
    int refs;
};
struct vksurf {
    struct vksurf *next;
    VkSurfaceKHR s;
    HWND hwnd;
};
static struct vkwin *g_wins;
static struct vksurf *g_surfs;
static volatile int g_nwins;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* the child's place: top-level X window, client-area origin inside it, size, visibility */
static int win_geom(HWND h, uint32_t *parent, int *x, int *y, int *w, int *hh, int *vis)
{
    aw_win *aw = aw_win_from_hwnd(h);
    if (!aw || aw->destroyed || aw->is_message)
        return 0;
    aw_win *top = aw_top_ancestor(aw);
    if (!top || !top->xwin)
        return 0;
    aw_win_client_origin(aw, x, y);
    *w = aw->client.right - aw->client.left;
    *hh = aw->client.bottom - aw->client.top;
    *parent = top->xwin;
    *vis = aw_is_visible(aw);
    return 1;
}

static struct vkwin *win_find_l(HWND h)
{
    for (struct vkwin *g = g_wins; g; g = g->next)
        if (g->hwnd == h)
            return g;
    return NULL;
}

/* More than one GPU in the machine (a laptop's integrated + discrete pair): Vulkan may render on a
 * GPU that does not drive the X screen (PRIME render offload). A fullscreen window that the
 * compositor unredirects is then no longer updated on screen with the NVIDIA driver (the frame
 * freezes while the window has focus), so such windows ask the compositor never to unredirect
 * them (_NET_WM_BYPASS_COMPOSITOR = 2). ANYWIN_UNREDIRECT=1 leaves the choice to the compositor,
 * ANYWIN_UNREDIRECT=0 asks for compositing on any machine. */
static int keep_composited(void)
{
    static int v = -1;
    if (v >= 0)
        return v;
    const char *e = getenv("ANYWIN_UNREDIRECT");
    if (e && *e)
        return v = (*e == '0');
    char seen[8][256];
    int n = 0;
    for (int i = 0; i < 16 && n < 8; i++) {
        char link[64], real[256];
        snprintf(link, sizeof link, "/sys/class/drm/card%d/device", i);
        if (!realpath(link, real))
            continue;
        int dup = 0;
        for (int j = 0; j < n; j++)
            dup |= !strcmp(seen[j], real);
        if (!dup)
            snprintf(seen[n++], sizeof seen[0], "%s", real);
    }
    return v = n > 1;
}

/* a reference to h's child window (created on first use), 0 when h has no X window */
static uint32_t win_ref(HWND h)
{
    pthread_mutex_lock(&g_mu);
    struct vkwin *g = win_find_l(h);
    if (!g) {
        uint32_t parent;
        int x, y, w, hh, vis;
        if (!win_geom(h, &parent, &x, &y, &w, &hh, &vis)) {
            pthread_mutex_unlock(&g_mu);
            return 0;
        }
        uint32_t xid = plat_child_create(parent, x, y, w, hh, vis);
        if (!xid) {
            pthread_mutex_unlock(&g_mu);
            return 0;
        }
        if (keep_composited())
            plat_window_bypass_compositor(parent, 2);
        plat_sync(); /* created before the driver's connection refers to it */
        g = calloc(1, sizeof *g);
        g->hwnd = h;
        g->xid = xid;
        g->next = g_wins;
        g_wins = g;
        __atomic_add_fetch(&g_nwins, 1, __ATOMIC_SEQ_CST);
    }
    g->refs++;
    uint32_t xid = g->xid;
    pthread_mutex_unlock(&g_mu);
    return xid;
}

static void win_unref_l(HWND h, int all)
{
    struct vkwin **pp = &g_wins;
    while (*pp && (*pp)->hwnd != h)
        pp = &(*pp)->next;
    struct vkwin *g = *pp;
    if (!g || (--g->refs > 0 && !all))
        return;
    *pp = g->next;
    __atomic_sub_fetch(&g_nwins, 1, __ATOMIC_SEQ_CST);
    plat_window_destroy(g->xid);
    plat_flush();
    free(g);
}

/* user32 hooks: geometry / visibility changes and window destruction */
void aw_vk_sync(HWND any)
{
    (void)any;
    if (!__atomic_load_n(&g_nwins, __ATOMIC_SEQ_CST))
        return;
    pthread_mutex_lock(&g_mu);
    for (struct vkwin *g = g_wins; g; g = g->next) {
        uint32_t parent;
        int x, y, w, hh, vis;
        if (win_geom(g->hwnd, &parent, &x, &y, &w, &hh, &vis))
            plat_child_configure(g->xid, x, y, w, hh, vis);
    }
    pthread_mutex_unlock(&g_mu);
}

void aw_vk_window_free(HWND h)
{
    if (!__atomic_load_n(&g_nwins, __ATOMIC_SEQ_CST))
        return;
    pthread_mutex_lock(&g_mu);
    win_unref_l(h, 1);
    pthread_mutex_unlock(&g_mu);
}

/* ------------------------------------------------------------------ extension lists */
/* the host's list with hidden entries removed and, for the instance, VK_KHR_win32_surface added;
 * then the usual count / VK_INCOMPLETE protocol */
static VkResult ext_reply(VkExtensionProperties *all, uint32_t n, int add_win32, uint32_t *count,
                          VkExtensionProperties *props)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++)
        if (ext_visible(all[i].extensionName))
            all[k++] = all[i];
    if (add_win32) {
        memset(&all[k], 0, sizeof all[k]);
        strcpy(all[k].extensionName, "VK_KHR_win32_surface");
        all[k].specVersion = 6;
        k++;
    }
    if (!props) {
        *count = k;
        return VK_SUCCESS;
    }
    uint32_t c = *count < k ? *count : k;
    memcpy(props, all, c * sizeof *props);
    *count = c;
    return c < k ? VK_INCOMPLETE : VK_SUCCESS;
}

API(vulkan_1, VKA VkResult, vkEnumerateInstanceExtensionProperties,
    (const char *layer, uint32_t *count, VkExtensionProperties *props))
{
    if (!count)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!vk_init()) {
        if (layer)
            return -6; /* VK_ERROR_LAYER_NOT_PRESENT */
        *count = 0;
        return VK_SUCCESS;
    }
    for (int tries = 0; tries < 4; tries++) {
        uint32_t n = 0;
        VkResult r = V.enum_inst_ext(layer, &n, NULL);
        if (r < 0)
            return r;
        VkExtensionProperties *all = calloc(n + 1, sizeof *all);
        if (!all)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        r = V.enum_inst_ext(layer, &n, all);
        if (r == VK_INCOMPLETE) { /* the list grew in between */
            free(all);
            continue;
        }
        if (r < 0) {
            free(all);
            return r;
        }
        r = ext_reply(all, n, !layer && V.has_xcb, count, props);
        free(all);
        return r;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
}

API(vulkan_1, VKA VkResult, vkEnumerateDeviceExtensionProperties,
    (VkPhysicalDevice pd, const char *layer, uint32_t *count, VkExtensionProperties *props))
{
    pfn_enum_dev_ext fn = (pfn_enum_dev_ext)vk_slot[cmd_index("vkEnumerateDeviceExtensionProperties")];
    if (!count || !fn)
        return VK_ERROR_INITIALIZATION_FAILED;
    for (int tries = 0; tries < 4; tries++) {
        uint32_t n = 0;
        VkResult r = fn(pd, layer, &n, NULL);
        if (r < 0)
            return r;
        VkExtensionProperties *all = calloc(n + 1, sizeof *all);
        if (!all)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        r = fn(pd, layer, &n, all);
        if (r == VK_INCOMPLETE) {
            free(all);
            continue;
        }
        if (r < 0) {
            free(all);
            return r;
        }
        r = ext_reply(all, n, 0, count, props);
        free(all);
        return r;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
}

API(vulkan_1, VKA VkResult, vkEnumerateInstanceLayerProperties, (uint32_t *count, void *props))
{
    if (!count)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!vk_init() || !V.enum_layers) {
        *count = 0;
        return VK_SUCCESS;
    }
    return V.enum_layers(count, props);
}

API(vulkan_1, VKA VkResult, vkEnumerateInstanceVersion, (uint32_t *version))
{
    if (!version)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (vk_init() && V.enum_version)
        return V.enum_version(version);
    *version = 1u << 22; /* 1.0.0 */
    return VK_SUCCESS;
}

/* ------------------------------------------------------------------ instance and device */
/* unlinks the nodes of sType in `drop` from a pNext chain for the duration of a call; the chain is
 * the program's (const) memory, restored by chain_restore */
struct unlinked {
    VkBase *prev;
    const void *node;
};
static int chain_strip(const void *head, const int32_t *drop, int ndrop, struct unlinked *u, int max)
{
    int n = 0;
    VkBase *prev = (VkBase *)head;
    while (prev && prev->pNext && n < max) {
        const VkBase *cur = prev->pNext;
        int hit = 0;
        for (int i = 0; i < ndrop; i++)
            hit |= cur->sType == drop[i];
        if (hit) {
            u[n].prev = prev;
            u[n].node = cur;
            n++;
            prev->pNext = cur->pNext;
        } else
            prev = (VkBase *)cur;
    }
    return n;
}
static void chain_restore(struct unlinked *u, int n)
{
    while (n-- > 0)
        u[n].prev->pNext = u[n].node;
}

static VkResult create_instance(const VkInstanceCreateInfo *ci, const void *alloc, VkInstance *out)
{
    const void *host_alloc = VK_ALLOC(alloc); /* x86-64: the host cannot call ms_abi allocation callbacks */
    if (!vk_init())
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!ci || !out)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkInstanceCreateInfo c = *ci;
    const char **ext = calloc(ci->enabledExtensionCount + 1, sizeof *ext);
    if (!ext)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *e = ci->ppEnabledExtensionNames[i];
        if (!strcmp(e, "VK_KHR_win32_surface")) {
            if (!V.has_xcb) {
                free(ext);
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            }
            e = "VK_KHR_xcb_surface";
        } else if (!ext_visible(e)) {
            free(ext);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        ext[i] = e;
    }
    c.ppEnabledExtensionNames = ext;
#if AW_X86 /* the debug callbacks are wrapped; the host would call a driver loading callback with cdecl */
    static const int32_t drop[] = {ST_DIRECT_DRIVER_LOADING_LIST};
#else
    static const int32_t drop[] = {ST_DEBUG_REPORT_CALLBACK_CREATE_INFO, ST_DEBUG_UTILS_MESSENGER_CREATE_INFO,
                                   ST_DIRECT_DRIVER_LOADING_LIST};
#endif
    struct unlinked u[8];
    int nu = chain_strip(&c, drop, (int)(sizeof drop / sizeof *drop), u, 8);
    VkResult r = V.create_instance(&c, host_alloc, out);
    chain_restore(u, nu);
    free(ext);
    if (r == VK_SUCCESS)
        __atomic_store_n(&g_instance, *out, __ATOMIC_SEQ_CST);
    TRACE("vulkan: vkCreateInstance -> %d", r);
    return r;
}

API(vulkan_1, VKA VkResult, vkCreateInstance, (const VkInstanceCreateInfo *ci, const void *alloc, VkInstance *out))
{
#if AW_X86
    /* the structures of the pNext chain (and the application info) in the host's layout */
    struct vkc_arena A;
    vkc_init(&A);
    const struct vkc_desc *d = vkc_find(ST_INSTANCE_CREATE_INFO);
    VkResult r = create_instance(ci && d ? vkc_in(&A, d - vkc_descs, ci, 1) : ci, alloc, out);
    vkc_done(&A);
    return r;
#else
    return create_instance(ci, alloc, out);
#endif
}

/* ------------------------------------------------------------------ for vulkan_scale.c */
/* a host command from the last instance (the loader's trampoline) */
void *aw_vk_host_proc(const char *name)
{
    VkInstance inst = __atomic_load_n(&g_instance, __ATOMIC_SEQ_CST);
    return vk_init() && inst ? (void *)V.gipa(inst, name) : NULL;
}

/* 1 when the surface's window is shown scaled: *vw x *vh is its client area as the program sees it,
 * *xw x *xh the size of its X window */
int aw_vk_surface_scale(VkSurfaceKHR surface, uint32_t *vw, uint32_t *vh, uint32_t *xw, uint32_t *xh)
{
    HWND h = NULL;
    pthread_mutex_lock(&g_mu);
    for (struct vksurf *s = g_surfs; s; s = s->next)
        if (s->s == surface) {
            h = s->hwnd;
            break;
        }
    uint32_t parent;
    int x, y, w = 0, hh = 0, vis, sx = 0, sy = 0;
    int ok = h && win_geom(h, &parent, &x, &y, &w, &hh, &vis) && w > 0 && hh > 0 && plat_scaled_size(w, hh, &sx, &sy) &&
             (sx != w || sy != hh);
    pthread_mutex_unlock(&g_mu);
    if (!ok)
        return 0;
    *vw = (uint32_t)w, *vh = (uint32_t)hh, *xw = (uint32_t)sx, *xh = (uint32_t)sy;
    return 1;
}

/* ------------------------------------------------------------------ surfaces */
API(vulkan_1, VKA VkResult, vkCreateWin32SurfaceKHR,
    (VkInstance inst, const VkWin32SurfaceCreateInfoKHR *ci, const void *alloc, VkSurfaceKHR *out))
{
    pfn_create_xcb create = vk_init() && V.gipa ? (pfn_create_xcb)V.gipa(inst, "vkCreateXcbSurfaceKHR") : NULL;
    if (!ci || !out || !create)
        return VK_ERROR_INITIALIZATION_FAILED;
    void *conn = xcb_conn();
    if (!conn)
        return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t xid = win_ref(ci->hwnd);
    if (!xid)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkXcbSurfaceCreateInfoKHR x = {ST_XCB_SURFACE_CREATE_INFO, NULL, 0, conn, xid};
    VkResult r = create(inst, &x, VK_ALLOC(alloc), out);
    pthread_mutex_lock(&g_mu);
    if (r == VK_SUCCESS) {
        struct vksurf *s = calloc(1, sizeof *s);
        s->s = *out;
        s->hwnd = ci->hwnd;
        s->next = g_surfs;
        g_surfs = s;
    } else
        win_unref_l(ci->hwnd, 0);
    pthread_mutex_unlock(&g_mu);
    TRACE("vulkan: vkCreateWin32SurfaceKHR(hwnd %p) -> X window 0x%x, %d", ci->hwnd, xid, r);
    return r;
}

API(vulkan_1, VKA void, vkDestroySurfaceKHR, (VkInstance inst, VkSurfaceKHR surface, const void *alloc))
{
    pfn_destroy_surface fn = vk_init() ? (pfn_destroy_surface)V.gipa(inst, "vkDestroySurfaceKHR") : NULL;
    if (fn && surface)
        fn(inst, surface, VK_ALLOC(alloc));
    pthread_mutex_lock(&g_mu);
    for (struct vksurf **pp = &g_surfs; *pp; pp = &(*pp)->next)
        if ((*pp)->s == surface) {
            struct vksurf *s = *pp;
            *pp = s->next;
            win_unref_l(s->hwnd, 0);
            free(s);
            break;
        }
    pthread_mutex_unlock(&g_mu);
}

API(vulkan_1, VKA VkBool32, vkGetPhysicalDeviceWin32PresentationSupportKHR, (VkPhysicalDevice pd, uint32_t family))
{
    pfn_xcb_support fn =
        vk_init() && g_instance ? (pfn_xcb_support)V.gipa(g_instance, "vkGetPhysicalDeviceXcbPresentationSupportKHR")
                                : NULL;
    void *conn = fn ? xcb_conn() : NULL;
    uint32_t vis = plat_root_visual();
    if (!conn || !vis)
        return 0;
    return fn(pd, family, conn, vis);
}

/* ------------------------------------------------------------------ proc addresses */
/* the hand-written commands: their thunk is the API function itself, the slot stays unused */
static int custom_cmd(const char *name)
{
    static const char *const custom[] = {
        "vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkCreateInstance", "vkEnumerateInstanceVersion",
        "vkEnumerateInstanceExtensionProperties", "vkEnumerateInstanceLayerProperties",
        "vkEnumerateDeviceExtensionProperties", "vkCreateWin32SurfaceKHR",
        "vkGetPhysicalDeviceWin32PresentationSupportKHR", "vkDestroySurfaceKHR", NULL};
    return in_list(custom, name);
}

API(vulkan_1, VKA PFN_void, vkGetInstanceProcAddr, (VkInstance inst, const char *name))
{
    if (!name || !vk_init())
        return NULL;
    int i = cmd_index(name);
    if (i < 0 || in_list(blocked_cmds, name) || !cmd_offered(i)) {
        TRACE("vulkan: vkGetInstanceProcAddr(%s): %s", name, i < 0 ? "unknown command" : "hidden");
        return NULL;
    }
    if (!inst) /* global commands only */
        return vk_level[i] == 0 || !strcmp(name, "vkGetInstanceProcAddr") ? (PFN_void)vk_stub[i] : NULL;
    if (custom_cmd(name)) {
        if (!strcmp(name, "vkCreateWin32SurfaceKHR") || !strcmp(name, "vkGetPhysicalDeviceWin32PresentationSupportKHR"))
            return V.has_xcb ? (PFN_void)vk_stub[i] : NULL;
        if (!strcmp(name, "vkDestroySurfaceKHR") && !V.gipa(inst, name))
            return NULL;
        return (PFN_void)vk_stub[i];
    }
    void *p = (void *)V.gipa(inst, name);
    if (!p) {
        TRACE("vulkan: vkGetInstanceProcAddr(%s): not available", name);
        return NULL;
    }
    void *expected = NULL;
    __atomic_compare_exchange_n(&vk_slot[i], &expected, p, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return (PFN_void)vk_stub[i];
}

API(vulkan_1, VKA PFN_void, vkGetDeviceProcAddr, (VkDevice dev, const char *name))
{
    if (!name || !dev || !vk_init())
        return NULL;
    int i = cmd_index(name);
    if (i < 0 || in_list(blocked_cmds, name) || !cmd_offered(i))
        return NULL;
    if (custom_cmd(name))
        return !strcmp(name, "vkGetDeviceProcAddr") ? (PFN_void)vk_stub[i] : NULL;
    static pfn_gdpa gdpa;
    if (!gdpa)
        gdpa = (pfn_gdpa)V.gipa(__atomic_load_n(&g_instance, __ATOMIC_SEQ_CST), "vkGetDeviceProcAddr");
    void *p = gdpa ? (void *)gdpa(dev, name) : NULL;
    if (!p) {
        TRACE("vulkan: vkGetDeviceProcAddr(%s): not available", name);
        return NULL;
    }
    if (!__atomic_load_n(&vk_slot[i], __ATOMIC_SEQ_CST)) {
        /* prefer the loader's trampoline (dispatches on the handle: right for every device) */
        VkInstance inst = __atomic_load_n(&g_instance, __ATOMIC_SEQ_CST);
        void *t = inst ? (void *)V.gipa(inst, name) : NULL;
        void *expected = NULL;
        __atomic_compare_exchange_n(&vk_slot[i], &expected, t ? t : p, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    return (PFN_void)vk_stub[i];
}
