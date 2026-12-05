/* vulkan_1 on x86 (PE32 programs): what the generated stdcall -> cdecl thunks of vulkan_thunks.c cannot do
 * by converting structures alone.
 *  - VkAllocationCallbacks: the program's callbacks are stdcall, the host calls cdecl; a host-callable
 *    wrapper per distinct set of callbacks forwards to them (aw_vk_alloc_conv);
 *  - descriptor update templates: the data a template reads (VkDescriptorImageInfo ...) is in the program's
 *    layout, which the host does not know; the template's entries are remembered and the data converted
 *    when it is used (vkUpdateDescriptorSetWithTemplate, vkCmdPushDescriptorSetWithTemplate[2]). */
#include "aw.h"
#include <pthread.h>
#include "vulkan_conv.h"

#if !AW_X86
#error vulkan_x86.c is the x86 runtime only
#endif

/* the host's i386 libraries assume a 16-byte aligned stack at entry, a Windows caller gives 4 (see vulkan_1.c) */
#define VKA __attribute__((force_align_arg_pointer))

typedef int32_t VkResult;
typedef void *VkDevice, *VkCommandBuffer;
typedef uint64_t VkDescriptorUpdateTemplate;

extern void *vk_slot[];
int aw_vk_cmd_index(const char *name);

/* the host function of a command, as the thunks found it for the program */
static void *host_fn(const char *name)
{
    int i = aw_vk_cmd_index(name);
    return i < 0 ? NULL : __atomic_load_n(&vk_slot[i], __ATOMIC_SEQ_CST);
}

/* ------------------------------------------------------------------ allocation callbacks */
typedef struct {
    void *pUserData;
    void *pfnAllocation, *pfnReallocation, *pfnFree, *pfnInternalAllocation, *pfnInternalFree;
} VkAllocationCallbacks;

struct vkalloc {
    struct vkalloc *next;
    VkAllocationCallbacks win;  /* the program's */
    VkAllocationCallbacks host; /* what the host gets: pUserData is this structure */
};

static void *vka_alloc(void *ud, size_t size, size_t align, int scope)
{
    struct vkalloc *a = ud;
    return ((void *(WINAPI *)(void *, size_t, size_t, int))a->win.pfnAllocation)(a->win.pUserData, size, align, scope);
}

static void *vka_realloc(void *ud, void *orig, size_t size, size_t align, int scope)
{
    struct vkalloc *a = ud;
    return ((void *(WINAPI *)(void *, void *, size_t, size_t, int))a->win.pfnReallocation)(a->win.pUserData, orig, size,
                                                                                           align, scope);
}

static void vka_free(void *ud, void *mem)
{
    struct vkalloc *a = ud;
    ((void(WINAPI *)(void *, void *))a->win.pfnFree)(a->win.pUserData, mem);
}

static void vka_inotify(void *ud, size_t size, int type, int scope)
{
    struct vkalloc *a = ud;
    ((void(WINAPI *)(void *, size_t, int, int))a->win.pfnInternalAllocation)(a->win.pUserData, size, type, scope);
}

static void vka_ifree(void *ud, size_t size, int type, int scope)
{
    struct vkalloc *a = ud;
    ((void(WINAPI *)(void *, size_t, int, int))a->win.pfnInternalFree)(a->win.pUserData, size, type, scope);
}

static struct vkalloc *g_allocs;
static pthread_mutex_t g_alloc_mu = PTHREAD_MUTEX_INITIALIZER;

/* The host keeps the pointer it was given with an object (to free with later), so a wrapper lives for the
 * rest of the process; the same callbacks always get the same one. */
const void *aw_vk_alloc_conv(const void *win)
{
    if (!win)
        return NULL;
    const VkAllocationCallbacks *w = win;
    pthread_mutex_lock(&g_alloc_mu);
    struct vkalloc *a = g_allocs;
    while (a && memcmp(&a->win, w, sizeof *w))
        a = a->next;
    if (!a) {
        a = calloc(1, sizeof *a);
        if (a) {
            a->win = *w;
            a->host.pUserData = a;
            a->host.pfnAllocation = w->pfnAllocation ? (void *)vka_alloc : NULL;
            a->host.pfnReallocation = w->pfnReallocation ? (void *)vka_realloc : NULL;
            a->host.pfnFree = w->pfnFree ? (void *)vka_free : NULL;
            a->host.pfnInternalAllocation = w->pfnInternalAllocation ? (void *)vka_inotify : NULL;
            a->host.pfnInternalFree = w->pfnInternalFree ? (void *)vka_ifree : NULL;
            a->next = g_allocs;
            g_allocs = a;
        }
    }
    pthread_mutex_unlock(&g_alloc_mu);
    return a ? &a->host : NULL;
}

/* ------------------------------------------------------------------ descriptor update templates */
typedef struct {
    uint32_t dstBinding, dstArrayElement, descriptorCount;
    int32_t descriptorType;
    size_t offset, stride;
} VkDescriptorUpdateTemplateEntry;
typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t flags, entryCount;
    const VkDescriptorUpdateTemplateEntry *pEntries;
} TemplateInfoHead; /* the start of VkDescriptorUpdateTemplateCreateInfo (the same in both layouts) */

/* the descriptor structures the data holds, in the program's layout */
typedef struct {
    ULONGLONG sampler, imageView; /* 8-aligned: 24 bytes */
    int32_t imageLayout;
} WinImageInfo;
typedef struct {
    uint64_t sampler, imageView; /* 4-aligned: 20 bytes */
    int32_t imageLayout;
} HostImageInfo;

struct vktmpl {
    struct vktmpl *next;
    VkDescriptorUpdateTemplate handle;
    uint32_t n;
    VkDescriptorUpdateTemplateEntry *e;
    size_t size; /* bytes of data the template reads in the host layout */
};
static struct vktmpl *g_tmpls;
static pthread_mutex_t g_tmpl_mu = PTHREAD_MUTEX_INITIALIZER;

enum { DT_IMAGE, DT_VIEW8, DT_BUFFER, DT_INLINE, DT_RAW8 };
static int desc_class(int32_t t)
{
    switch (t) {
    case 0: case 1: case 2: case 3: case 10: case 1000440000: case 1000440001:
        return DT_IMAGE; /* VkDescriptorImageInfo */
    case 4: case 5:
        return DT_VIEW8; /* VkBufferView */
    case 6: case 7: case 8: case 9:
        return DT_BUFFER; /* VkDescriptorBufferInfo: 24 bytes in both layouts */
    case 1000138000:
        return DT_INLINE; /* descriptorCount bytes */
    default:
        return DT_RAW8; /* acceleration structures: one 64-bit handle */
    }
}

static size_t host_elem(int cls)
{
    return cls == DT_IMAGE ? sizeof(HostImageInfo) : cls == DT_BUFFER ? 24 : cls == DT_INLINE ? 1 : 8;
}

static struct vktmpl *tmpl_find(VkDescriptorUpdateTemplate h)
{
    pthread_mutex_lock(&g_tmpl_mu);
    struct vktmpl *t = g_tmpls;
    while (t && t->handle != h)
        t = t->next;
    pthread_mutex_unlock(&g_tmpl_mu);
    return t; /* entries are immutable; the template lives until it is destroyed */
}

static void tmpl_add(VkDescriptorUpdateTemplate h, const TemplateInfoHead *ci)
{
    struct vktmpl *t = calloc(1, sizeof *t);
    if (!t)
        return;
    t->handle = h;
    t->n = ci->entryCount;
    t->e = calloc(t->n ? t->n : 1, sizeof *t->e);
    if (!t->e) {
        free(t);
        return;
    }
    memcpy(t->e, ci->pEntries, t->n * sizeof *t->e);
    for (uint32_t i = 0; i < t->n; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &t->e[i];
        int cls = desc_class(e->descriptorType);
        size_t end = e->offset + (cls == DT_INLINE ? e->descriptorCount
                                  : e->descriptorCount ? (e->descriptorCount - 1) * e->stride + host_elem(cls) : 0);
        if (end > t->size)
            t->size = end;
    }
    pthread_mutex_lock(&g_tmpl_mu);
    t->next = g_tmpls;
    g_tmpls = t;
    pthread_mutex_unlock(&g_tmpl_mu);
}

static void tmpl_remove(VkDescriptorUpdateTemplate h)
{
    pthread_mutex_lock(&g_tmpl_mu);
    for (struct vktmpl **pp = &g_tmpls; *pp; pp = &(*pp)->next)
        if ((*pp)->handle == h) {
            struct vktmpl *t = *pp;
            *pp = t->next;
            free(t->e);
            free(t);
            break;
        }
    pthread_mutex_unlock(&g_tmpl_mu);
}

/* the program's template data in the host layout (same entry offsets and strides), or the program's
 * pointer for an unknown template; *tmp is what the caller frees */
static const void *tmpl_data(VkDescriptorUpdateTemplate h, const void *win, void **tmp)
{
    *tmp = NULL;
    struct vktmpl *t = tmpl_find(h);
    if (!t || !win)
        return win;
    char *host = calloc(1, t->size ? t->size : 1);
    if (!host)
        return win;
    for (uint32_t i = 0; i < t->n; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &t->e[i];
        int cls = desc_class(e->descriptorType);
        if (cls == DT_INLINE) {
            memcpy(host + e->offset, (const char *)win + e->offset, e->descriptorCount);
            continue;
        }
        for (uint32_t j = 0; j < e->descriptorCount; j++) {
            const char *s = (const char *)win + e->offset + j * e->stride;
            char *d = host + e->offset + j * e->stride;
            if (cls == DT_IMAGE) {
                const WinImageInfo *w = (const WinImageInfo *)s;
                HostImageInfo *hi = (HostImageInfo *)d;
                hi->sampler = w->sampler;
                hi->imageView = w->imageView;
                hi->imageLayout = w->imageLayout;
            } else
                memcpy(d, s, host_elem(cls));
        }
    }
    *tmp = host;
    return host;
}

#define VKT_API(ret, name, args) VKA ret WINAPI __aw_vulkan_1_##name args
#define VKT_EXPORT(name) AW_EXPORT_ENTRY(vulkan_1, #name, __aw_vulkan_1_##name)

VKT_API(VkResult, vkCreateDescriptorUpdateTemplate, (VkDevice dev, const void *ci, const void *alloc, VkDescriptorUpdateTemplate *out))
{
    VkResult (*fn)(VkDevice, const void *, const void *, VkDescriptorUpdateTemplate *) =
        host_fn("vkCreateDescriptorUpdateTemplate");
    if (!fn)
        fn = host_fn("vkCreateDescriptorUpdateTemplateKHR");
    if (!fn || !ci || !out)
        return -3; /* VK_ERROR_INITIALIZATION_FAILED */
    struct vkc_arena A;
    vkc_init(&A);
    const struct vkc_desc *d = vkc_find(1000085000); /* VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO */
    VkResult r = fn(dev, d ? vkc_in(&A, d - vkc_descs, ci, 1) : ci, aw_vk_alloc_conv(alloc), out);
    vkc_done(&A);
    if (r == 0)
        tmpl_add(*out, ci);
    return r;
}
VKT_API(VkResult, vkCreateDescriptorUpdateTemplateKHR, (VkDevice dev, const void *ci, const void *alloc, VkDescriptorUpdateTemplate *out))
{
    return __aw_vulkan_1_vkCreateDescriptorUpdateTemplate(dev, ci, alloc, out);
}

VKT_API(void, vkDestroyDescriptorUpdateTemplate, (VkDevice dev, VkDescriptorUpdateTemplate t, const void *alloc))
{
    void (*fn)(VkDevice, VkDescriptorUpdateTemplate, const void *) = host_fn("vkDestroyDescriptorUpdateTemplate");
    if (!fn)
        fn = host_fn("vkDestroyDescriptorUpdateTemplateKHR");
    if (fn)
        fn(dev, t, aw_vk_alloc_conv(alloc));
    tmpl_remove(t);
}
VKT_API(void, vkDestroyDescriptorUpdateTemplateKHR, (VkDevice dev, VkDescriptorUpdateTemplate t, const void *alloc))
{
    __aw_vulkan_1_vkDestroyDescriptorUpdateTemplate(dev, t, alloc);
}

VKT_API(void, vkUpdateDescriptorSetWithTemplate, (VkDevice dev, uint64_t set, VkDescriptorUpdateTemplate t, const void *data))
{
    void (*fn)(VkDevice, uint64_t, VkDescriptorUpdateTemplate, const void *) =
        host_fn("vkUpdateDescriptorSetWithTemplate");
    if (!fn)
        fn = host_fn("vkUpdateDescriptorSetWithTemplateKHR");
    if (!fn)
        return;
    void *tmp;
    fn(dev, set, t, tmpl_data(t, data, &tmp));
    free(tmp);
}
VKT_API(void, vkUpdateDescriptorSetWithTemplateKHR, (VkDevice dev, uint64_t set, VkDescriptorUpdateTemplate t, const void *data))
{
    __aw_vulkan_1_vkUpdateDescriptorSetWithTemplate(dev, set, t, data);
}

VKT_API(void, vkCmdPushDescriptorSetWithTemplate, (VkCommandBuffer cb, VkDescriptorUpdateTemplate t, uint64_t layout, uint32_t set, const void *data))
{
    void (*fn)(VkCommandBuffer, VkDescriptorUpdateTemplate, uint64_t, uint32_t, const void *) =
        host_fn("vkCmdPushDescriptorSetWithTemplate");
    if (!fn)
        fn = host_fn("vkCmdPushDescriptorSetWithTemplateKHR");
    if (!fn)
        return;
    void *tmp;
    fn(cb, t, layout, set, tmpl_data(t, data, &tmp));
    free(tmp);
}
VKT_API(void, vkCmdPushDescriptorSetWithTemplateKHR, (VkCommandBuffer cb, VkDescriptorUpdateTemplate t, uint64_t layout, uint32_t set, const void *data))
{
    __aw_vulkan_1_vkCmdPushDescriptorSetWithTemplate(cb, t, layout, set, data);
}

/* VkPushDescriptorSetWithTemplateInfo: sType, pNext, template, layout, set, pData (the same in both
 * layouts apart from pNext's chain) */
typedef struct {
    int32_t sType;
    const void *pNext;
    ULONGLONG descriptorUpdateTemplate, layout;
    uint32_t set;
    const void *pData;
} PushTemplateInfo;

VKT_API(void, vkCmdPushDescriptorSetWithTemplate2, (VkCommandBuffer cb, const PushTemplateInfo *info))
{
    void (*fn)(VkCommandBuffer, const void *) = host_fn("vkCmdPushDescriptorSetWithTemplate2");
    if (!fn)
        fn = host_fn("vkCmdPushDescriptorSetWithTemplate2KHR");
    if (!fn || !info)
        return;
    struct vkc_arena A;
    vkc_init(&A);
    PushTemplateInfo host = *info;
    const struct vkc_desc *d = vkc_find(1000080000); /* VK_STRUCTURE_TYPE_PUSH_DESCRIPTOR_SET_WITH_TEMPLATE_INFO */
    if (d)
        host.pNext = ((const PushTemplateInfo *)vkc_in(&A, d - vkc_descs, info, 1))->pNext;
    void *tmp;
    host.pData = tmpl_data(info->descriptorUpdateTemplate, info->pData, &tmp);
    fn(cb, &host);
    free(tmp);
    vkc_done(&A);
}
VKT_API(void, vkCmdPushDescriptorSetWithTemplate2KHR, (VkCommandBuffer cb, const PushTemplateInfo *info))
{
    __aw_vulkan_1_vkCmdPushDescriptorSetWithTemplate2(cb, info);
}

/* exported from vulkan-1.dll (core 1.1 / 1.4 commands); the KHR names are device/instance level only */
VKT_EXPORT(vkCreateDescriptorUpdateTemplate)
VKT_EXPORT(vkDestroyDescriptorUpdateTemplate)
VKT_EXPORT(vkUpdateDescriptorSetWithTemplate)
VKT_EXPORT(vkCmdPushDescriptorSetWithTemplate)
VKT_EXPORT(vkCmdPushDescriptorSetWithTemplate2)
