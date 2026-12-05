/* vulkan_1: presentation into a window shown scaled (the virtual display mode of x11.c).
 *
 * After ChangeDisplaySettings to a mode smaller than the X screen, a window keeps its Windows size (the
 * mode's) while its X window, and so the host surface, has the X screen's pixels. Windows programs size
 * their swap chain and their drawing from the window's client area (DXVK presents into the client rect),
 * so for such a surface the program is given what it would get on Windows and the runtime scales:
 *  - vkGetPhysicalDeviceSurfaceCapabilities(2)KHR report the client size as the current extent;
 *  - vkCreateSwapchainKHR creates the host swap chain at the X window's size (with TRANSFER_DST usage)
 *    and, for the program, one image of the client size per swap chain image;
 *  - vkGetSwapchainImagesKHR returns the program's images;
 *  - vkQueuePresentKHR blits each presented image (linear filter) into the host image on the present
 *    queue, after the program's wait semaphores, and presents that.
 * The swap chain handle is the host's, so every other swap chain command passes through unchanged.
 * Surfaces of windows that are not scaled are not touched.
 *
 * These functions sit in vk_slot[] behind the generated thunks: they see the host's structure layout on
 * x86-64 and on x86 (after vulkan_conv32.c), and call the host through the loader's trampolines. */
#include "aw.h"
#include <pthread.h>

#if AW_X86
#define VKA __attribute__((force_align_arg_pointer))
#else
#define VKA
#endif

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint64_t VkDeviceSize;
typedef void *VkPhysicalDevice, *VkDevice, *VkQueue, *VkCommandBuffer;
typedef uint64_t VkSurfaceKHR, VkSwapchainKHR, VkImage, VkDeviceMemory, VkCommandPool, VkSemaphore, VkFence;
typedef void (*PFN_void)(void);

#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define ST_SUBMIT_INFO 4
#define ST_MEMORY_ALLOCATE_INFO 5
#define ST_FENCE_CREATE_INFO 8
#define ST_SEMAPHORE_CREATE_INFO 9
#define ST_IMAGE_CREATE_INFO 14
#define ST_COMMAND_POOL_CREATE_INFO 39
#define ST_COMMAND_BUFFER_ALLOCATE_INFO 40
#define ST_COMMAND_BUFFER_BEGIN_INFO 42
#define ST_IMAGE_MEMORY_BARRIER 45
#define ST_IMAGE_FORMAT_LIST_CREATE_INFO 1000147000
#define LAYOUT_UNDEFINED 0
#define LAYOUT_TRANSFER_SRC 6
#define LAYOUT_TRANSFER_DST 7
#define LAYOUT_PRESENT_SRC 1000001002
#define USAGE_TRANSFER_SRC 0x1u
#define USAGE_TRANSFER_DST 0x2u
#define ACCESS_TRANSFER_READ 0x800u
#define ACCESS_TRANSFER_WRITE 0x1000u
#define ACCESS_MEMORY_WRITE 0x10000u
#define STAGE_TRANSFER 0x1000u
#define STAGE_BOTTOM_OF_PIPE 0x2000u
#define STAGE_ALL_COMMANDS 0x10000u
#define QUEUE_FAMILY_IGNORED 0xffffffffu
#define SWAPCHAIN_MUTABLE_FORMAT 0x4u
#define IMAGE_MUTABLE_FORMAT 0x8u
#define MEMORY_DEVICE_LOCAL 0x1u
#define MAX_IMAGES 16

typedef struct { int32_t sType; const void *pNext; } VkBase;
typedef struct { uint32_t width, height; } VkExtent2D;
typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct { int32_t x, y, z; } VkOffset3D;
typedef struct {
    uint32_t minImageCount, maxImageCount;
    VkExtent2D currentExtent, minImageExtent, maxImageExtent;
    uint32_t maxImageArrayLayers;
    VkFlags supportedTransforms, currentTransform, supportedCompositeAlpha, supportedUsageFlags;
} VkSurfaceCapabilitiesKHR;
typedef struct { int32_t sType; const void *pNext; VkSurfaceKHR surface; } VkPhysicalDeviceSurfaceInfo2KHR;
typedef struct { int32_t sType; void *pNext; VkSurfaceCapabilitiesKHR surfaceCapabilities; } VkSurfaceCapabilities2KHR;
typedef struct {
    int32_t sType;
    const void *pNext;
    VkFlags flags;
    VkSurfaceKHR surface;
    uint32_t minImageCount;
    int32_t imageFormat, imageColorSpace;
    VkExtent2D imageExtent;
    uint32_t imageArrayLayers;
    VkFlags imageUsage;
    int32_t imageSharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    int32_t preTransform, compositeAlpha, presentMode;
    uint32_t clipped;
    VkSwapchainKHR oldSwapchain;
} VkSwapchainCreateInfoKHR;
typedef struct {
    int32_t sType;
    const void *pNext;
    VkFlags flags;
    int32_t imageType, format;
    VkExtent3D extent;
    uint32_t mipLevels, arrayLayers;
    int32_t samples, tiling;
    VkFlags usage;
    int32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    int32_t initialLayout;
} VkImageCreateInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t viewFormatCount; const int32_t *pViewFormats; } VkImageFormatListCreateInfo;
typedef struct { VkDeviceSize size, alignment; uint32_t memoryTypeBits; } VkMemoryRequirements;
typedef struct { int32_t sType; const void *pNext; VkDeviceSize allocationSize; uint32_t memoryTypeIndex; } VkMemoryAllocateInfo;
typedef struct {
    uint32_t memoryTypeCount;
    struct { VkFlags propertyFlags; uint32_t heapIndex; } memoryTypes[32];
    uint32_t memoryHeapCount;
    struct { VkDeviceSize size; VkFlags flags; } memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkCommandPool commandPool; int32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo; } VkCommandBufferBeginInfo;
typedef struct { VkFlags aspectMask; uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount; } VkImageSubresourceRange;
typedef struct {
    int32_t sType;
    const void *pNext;
    VkFlags srcAccessMask, dstAccessMask;
    int32_t oldLayout, newLayout;
    uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkImage image;
    VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;
typedef struct { VkFlags aspectMask; uint32_t mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;
typedef struct {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
} VkImageBlit;
typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore *pWaitSemaphores;
    const VkFlags *pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;
typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore *pWaitSemaphores;
    uint32_t swapchainCount;
    const VkSwapchainKHR *pSwapchains;
    const uint32_t *pImageIndices;
    VkResult *pResults;
} VkPresentInfoKHR;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; } VkSimpleCreateInfo; /* semaphore, fence */
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex, queueIndex; } VkDeviceQueueInfo2;

/* vulkan_1.c */
void *aw_vk_host_proc(const char *name);
int aw_vk_cmd_index(const char *name);
int aw_vk_surface_scale(VkSurfaceKHR s, uint32_t *vw, uint32_t *vh, uint32_t *xw, uint32_t *xh);
extern void *vk_slot[];

/* ------------------------------------------------------------------ host commands */
#define HOST(ret, name, args) static ret(*h_##name) args
HOST(VkResult, vkGetPhysicalDeviceSurfaceCapabilitiesKHR, (VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR *));
HOST(VkResult, vkGetPhysicalDeviceSurfaceCapabilities2KHR, (VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR *, VkSurfaceCapabilities2KHR *));
HOST(VkResult, vkCreateSwapchainKHR, (VkDevice, const VkSwapchainCreateInfoKHR *, const void *, VkSwapchainKHR *));
HOST(void, vkDestroySwapchainKHR, (VkDevice, VkSwapchainKHR, const void *));
HOST(VkResult, vkGetSwapchainImagesKHR, (VkDevice, VkSwapchainKHR, uint32_t *, VkImage *));
HOST(VkResult, vkQueuePresentKHR, (VkQueue, const VkPresentInfoKHR *));
HOST(VkResult, vkCreateDevice, (VkPhysicalDevice, const void *, const void *, VkDevice *));
HOST(void, vkGetDeviceQueue, (VkDevice, uint32_t, uint32_t, VkQueue *));
HOST(void, vkGetDeviceQueue2, (VkDevice, const VkDeviceQueueInfo2 *, VkQueue *));
HOST(VkResult, vkCreateImage, (VkDevice, const VkImageCreateInfo *, const void *, VkImage *));
HOST(void, vkDestroyImage, (VkDevice, VkImage, const void *));
HOST(void, vkGetImageMemoryRequirements, (VkDevice, VkImage, VkMemoryRequirements *));
HOST(void, vkGetPhysicalDeviceMemoryProperties, (VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *));
HOST(VkResult, vkAllocateMemory, (VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *));
HOST(void, vkFreeMemory, (VkDevice, VkDeviceMemory, const void *));
HOST(VkResult, vkBindImageMemory, (VkDevice, VkImage, VkDeviceMemory, VkDeviceSize));
HOST(VkResult, vkCreateCommandPool, (VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *));
HOST(void, vkDestroyCommandPool, (VkDevice, VkCommandPool, const void *));
HOST(VkResult, vkAllocateCommandBuffers, (VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *));
HOST(VkResult, vkBeginCommandBuffer, (VkCommandBuffer, const VkCommandBufferBeginInfo *));
HOST(VkResult, vkEndCommandBuffer, (VkCommandBuffer));
HOST(void, vkCmdPipelineBarrier, (VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *));
HOST(void, vkCmdBlitImage, (VkCommandBuffer, VkImage, int32_t, VkImage, int32_t, uint32_t, const VkImageBlit *, int32_t));
HOST(VkResult, vkCreateSemaphore, (VkDevice, const VkSimpleCreateInfo *, const void *, VkSemaphore *));
HOST(void, vkDestroySemaphore, (VkDevice, VkSemaphore, const void *));
HOST(VkResult, vkCreateFence, (VkDevice, const VkSimpleCreateInfo *, const void *, VkFence *));
HOST(void, vkDestroyFence, (VkDevice, VkFence, const void *));
HOST(VkResult, vkWaitForFences, (VkDevice, uint32_t, const VkFence *, uint32_t, uint64_t));
HOST(VkResult, vkResetFences, (VkDevice, uint32_t, const VkFence *));
HOST(VkResult, vkQueueSubmit, (VkQueue, uint32_t, const VkSubmitInfo *, VkFence));

static pthread_once_t host_once = PTHREAD_ONCE_INIT;
static int host_ok;
static void host_load(void)
{
#define LOAD(name) host_ok &= (*(void **)&h_##name = h_##name ? (void *)h_##name : aw_vk_host_proc(#name)) != NULL
    host_ok = 1;
    LOAD(vkCreateImage);
    LOAD(vkDestroyImage);
    LOAD(vkGetImageMemoryRequirements);
    LOAD(vkGetPhysicalDeviceMemoryProperties);
    LOAD(vkAllocateMemory);
    LOAD(vkFreeMemory);
    LOAD(vkBindImageMemory);
    LOAD(vkCreateCommandPool);
    LOAD(vkDestroyCommandPool);
    LOAD(vkAllocateCommandBuffers);
    LOAD(vkBeginCommandBuffer);
    LOAD(vkEndCommandBuffer);
    LOAD(vkCmdPipelineBarrier);
    LOAD(vkCmdBlitImage);
    LOAD(vkCreateSemaphore);
    LOAD(vkDestroySemaphore);
    LOAD(vkCreateFence);
    LOAD(vkDestroyFence);
    LOAD(vkWaitForFences);
    LOAD(vkResetFences);
    LOAD(vkQueueSubmit);
    LOAD(vkGetSwapchainImagesKHR);
    LOAD(vkDestroySwapchainKHR);
#undef LOAD
}
static int host(void)
{
    pthread_once(&host_once, host_load);
    return host_ok;
}
/* a hooked command's host function (the loader trampoline in the slot, or from the instance) */
#define REAL(name) (h_##name ? h_##name : (*(void **)&h_##name = aw_vk_host_proc(#name), h_##name))

/* ------------------------------------------------------------------ devices and queues */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static struct { VkDevice dev; VkPhysicalDevice pd; } devs[8];
static struct { VkQueue q; uint32_t family; } queues[64];

static VkPhysicalDevice dev_pd(VkDevice d)
{
    for (int i = 0; i < 8; i++)
        if (devs[i].dev == d) return devs[i].pd;
    return NULL;
}
static void queue_add(VkQueue q, uint32_t family)
{
    pthread_mutex_lock(&mu);
    for (int i = 0; i < 64; i++)
        if (!queues[i].q || queues[i].q == q) {
            queues[i].q = q;
            queues[i].family = family;
            break;
        }
    pthread_mutex_unlock(&mu);
}
static int queue_family(VkQueue q, uint32_t *family)
{
    for (int i = 0; i < 64; i++)
        if (queues[i].q == q) {
            *family = queues[i].family;
            return 1;
        }
    return 0;
}

static VKA VkResult w_vkCreateDevice(VkPhysicalDevice pd, const void *ci, const void *alloc, VkDevice *out)
{
    VkResult r = REAL(vkCreateDevice)(pd, ci, alloc, out);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&mu);
        int slot = 0;
        for (int i = 0; i < 8; i++)
            if (!devs[i].dev) { slot = i; break; }
        devs[slot].dev = *out;
        devs[slot].pd = pd;
        pthread_mutex_unlock(&mu);
    }
    return r;
}
static VKA void w_vkGetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue *q)
{
    REAL(vkGetDeviceQueue)(d, family, index, q);
    if (q && *q) queue_add(*q, family);
}
static VKA void w_vkGetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2 *info, VkQueue *q)
{
    REAL(vkGetDeviceQueue2)(d, info, q);
    if (info && q && *q) queue_add(*q, info->queueFamilyIndex);
}

/* ------------------------------------------------------------------ surface capabilities */
static void caps_scale(VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c)
{
    uint32_t vw, vh, xw, xh;
    if (!c || !aw_vk_surface_scale(s, &vw, &vh, &xw, &xh)) return;
    c->currentExtent = c->minImageExtent = c->maxImageExtent = (VkExtent2D){vw, vh};
}
static VKA VkResult w_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice pd, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c)
{
    VkResult r = REAL(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(pd, s, c);
    if (r == VK_SUCCESS) caps_scale(s, c);
    return r;
}
static VKA VkResult w_vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *si,
                                                               VkSurfaceCapabilities2KHR *c)
{
    VkResult r = REAL(vkGetPhysicalDeviceSurfaceCapabilities2KHR)(pd, si, c);
    if (r == VK_SUCCESS && si && c) caps_scale(si->surface, &c->surfaceCapabilities);
    return r;
}

/* ------------------------------------------------------------------ scaled swap chains */
struct ssc {
    struct ssc *next;
    VkDevice dev;
    VkSwapchainKHR sc;
    uint32_t n, vw, vh, xw, xh, layers;
    VkImage host[MAX_IMAGES], img[MAX_IMAGES];
    VkDeviceMemory mem[MAX_IMAGES];
    VkSemaphore sem[MAX_IMAGES];
    VkFence fence[MAX_IMAGES];
    VkCommandBuffer cmd[MAX_IMAGES];
    int recorded[MAX_IMAGES];
    VkCommandPool pool;
    uint32_t pool_family;
};
static struct ssc *sscs;

static struct ssc *ssc_find(VkSwapchainKHR sc)
{
    for (struct ssc *s = sscs; s; s = s->next)
        if (s->sc == sc) return s;
    return NULL;
}

static void ssc_free(struct ssc *s)
{
    if (s->n) h_vkWaitForFences(s->dev, s->n, s->fence, 1, UINT64_MAX);
    for (uint32_t i = 0; i < s->n; i++) {
        if (s->img[i]) h_vkDestroyImage(s->dev, s->img[i], NULL);
        if (s->mem[i]) h_vkFreeMemory(s->dev, s->mem[i], NULL);
        if (s->sem[i]) h_vkDestroySemaphore(s->dev, s->sem[i], NULL);
        if (s->fence[i]) h_vkDestroyFence(s->dev, s->fence[i], NULL);
    }
    if (s->pool) h_vkDestroyCommandPool(s->dev, s->pool, NULL);
    free(s);
}

static const void *find_chain(const void *p, int32_t sType)
{
    for (const VkBase *b = p; b; b = b->pNext)
        if (b->sType == sType) return b;
    return NULL;
}

static VKA VkResult w_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const void *alloc, VkSwapchainKHR *out)
{
    uint32_t vw, vh, xw, xh;
    if (!ci || !out || !aw_vk_surface_scale(ci->surface, &vw, &vh, &xw, &xh) || !host() || !dev_pd(d))
        return REAL(vkCreateSwapchainKHR)(d, ci, alloc, out);
    VkSurfaceCapabilitiesKHR hc; /* the host surface's own size, which the host swap chain must have */
    if (REAL(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(dev_pd(d), ci->surface, &hc) == VK_SUCCESS &&
        hc.currentExtent.width != UINT32_MAX && hc.currentExtent.width && hc.currentExtent.height)
        xw = hc.currentExtent.width, xh = hc.currentExtent.height;
    VkSwapchainCreateInfoKHR h = *ci;
    h.imageExtent = (VkExtent2D){xw, xh};
    h.imageUsage |= USAGE_TRANSFER_DST;
    VkResult r = REAL(vkCreateSwapchainKHR)(d, &h, alloc, out);
    if (r != VK_SUCCESS) return r;
    struct ssc *s = calloc(1, sizeof *s);
    if (!s) goto fail;
    s->dev = d;
    s->sc = *out;
    s->vw = vw, s->vh = vh, s->xw = xw, s->xh = xh;
    s->layers = ci->imageArrayLayers ? ci->imageArrayLayers : 1;
    s->n = MAX_IMAGES;
    r = h_vkGetSwapchainImagesKHR(d, *out, &s->n, s->host);
    if (r < 0 || !s->n) goto fail;

    VkPhysicalDeviceMemoryProperties mp;
    h_vkGetPhysicalDeviceMemoryProperties(dev_pd(d), &mp);
    const VkImageFormatListCreateInfo *fl = find_chain(ci->pNext, ST_IMAGE_FORMAT_LIST_CREATE_INFO);
    VkImageFormatListCreateInfo flc;
    if (fl) flc = *fl, flc.pNext = NULL;
    VkImageCreateInfo ic = {ST_IMAGE_CREATE_INFO, fl ? &flc : NULL,
                            (ci->flags & SWAPCHAIN_MUTABLE_FORMAT) ? IMAGE_MUTABLE_FORMAT : 0,
                            1 /* 2D */, ci->imageFormat, {vw, vh, 1}, 1, s->layers, 1 /* 1 sample */, 0 /* optimal */,
                            ci->imageUsage | USAGE_TRANSFER_SRC, ci->imageSharingMode, ci->queueFamilyIndexCount,
                            ci->pQueueFamilyIndices, LAYOUT_UNDEFINED};
    VkSimpleCreateInfo semci = {ST_SEMAPHORE_CREATE_INFO, NULL, 0}, fci = {ST_FENCE_CREATE_INFO, NULL, 1 /* signaled */};
    for (uint32_t i = 0; i < s->n; i++) {
        if (h_vkCreateImage(d, &ic, NULL, &s->img[i]) != VK_SUCCESS) goto fail;
        VkMemoryRequirements req;
        h_vkGetImageMemoryRequirements(d, s->img[i], &req);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
            if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & MEMORY_DEVICE_LOCAL)) {
                type = t;
                break;
            }
        for (uint32_t t = 0; type == UINT32_MAX && t < mp.memoryTypeCount; t++)
            if (req.memoryTypeBits & (1u << t)) type = t;
        VkMemoryAllocateInfo ai = {ST_MEMORY_ALLOCATE_INFO, NULL, req.size, type};
        if (type == UINT32_MAX || h_vkAllocateMemory(d, &ai, NULL, &s->mem[i]) != VK_SUCCESS ||
            h_vkBindImageMemory(d, s->img[i], s->mem[i], 0) != VK_SUCCESS ||
            h_vkCreateSemaphore(d, &semci, NULL, &s->sem[i]) != VK_SUCCESS ||
            h_vkCreateFence(d, &fci, NULL, &s->fence[i]) != VK_SUCCESS)
            goto fail;
    }
    pthread_mutex_lock(&mu);
    s->next = sscs;
    sscs = s;
    pthread_mutex_unlock(&mu);
    TRACE("vulkan: swap chain %dx%d shown scaled to %dx%d (%u images)", vw, vh, xw, xh, s->n);
    return VK_SUCCESS;
fail:
    if (s) ssc_free(s);
    h_vkDestroySwapchainKHR(d, *out, alloc);
    *out = 0;
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

static VKA void w_vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const void *alloc)
{
    pthread_mutex_lock(&mu);
    struct ssc *s = NULL;
    for (struct ssc **pp = &sscs; *pp; pp = &(*pp)->next)
        if ((*pp)->sc == sc && sc) {
            s = *pp;
            *pp = s->next;
            break;
        }
    pthread_mutex_unlock(&mu);
    if (s) ssc_free(s);
    REAL(vkDestroySwapchainKHR)(d, sc, alloc);
}

static VKA VkResult w_vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t *count, VkImage *images)
{
    pthread_mutex_lock(&mu);
    struct ssc *s = ssc_find(sc);
    pthread_mutex_unlock(&mu);
    if (!s) return REAL(vkGetSwapchainImagesKHR)(d, sc, count, images);
    if (!images) {
        *count = s->n;
        return VK_SUCCESS;
    }
    uint32_t n = *count < s->n ? *count : s->n;
    memcpy(images, s->img, n * sizeof *images);
    *count = n;
    return n < s->n ? 5 /* VK_INCOMPLETE */ : VK_SUCCESS;
}

/* the command buffer of image i: the program's image scaled into the host's */
static int record(struct ssc *s, uint32_t i, uint32_t family)
{
    if (!s->pool || s->pool_family != family) {
        if (s->pool) {
            h_vkWaitForFences(s->dev, s->n, s->fence, 1, UINT64_MAX);
            h_vkDestroyCommandPool(s->dev, s->pool, NULL);
            s->pool = 0;
        }
        VkCommandPoolCreateInfo pci = {ST_COMMAND_POOL_CREATE_INFO, NULL, 0, family};
        if (h_vkCreateCommandPool(s->dev, &pci, NULL, &s->pool) != VK_SUCCESS) return 0;
        VkCommandBufferAllocateInfo cai = {ST_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, 0, s->n};
        if (h_vkAllocateCommandBuffers(s->dev, &cai, s->cmd) != VK_SUCCESS) {
            h_vkDestroyCommandPool(s->dev, s->pool, NULL);
            s->pool = 0;
            return 0;
        }
        s->pool_family = family;
        memset(s->recorded, 0, sizeof s->recorded);
    }
    if (s->recorded[i]) return 1;
    VkCommandBuffer cb = s->cmd[i];
    VkCommandBufferBeginInfo bi = {ST_COMMAND_BUFFER_BEGIN_INFO, NULL, 0, NULL};
    if (h_vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return 0;
    VkImageSubresourceRange range = {1 /* color */, 0, 1, 0, s->layers};
    VkImageMemoryBarrier pre[2] = {
        {ST_IMAGE_MEMORY_BARRIER, NULL, ACCESS_MEMORY_WRITE, ACCESS_TRANSFER_READ, LAYOUT_PRESENT_SRC, LAYOUT_TRANSFER_SRC,
         QUEUE_FAMILY_IGNORED, QUEUE_FAMILY_IGNORED, s->img[i], range},
        {ST_IMAGE_MEMORY_BARRIER, NULL, 0, ACCESS_TRANSFER_WRITE, LAYOUT_UNDEFINED, LAYOUT_TRANSFER_DST, QUEUE_FAMILY_IGNORED,
         QUEUE_FAMILY_IGNORED, s->host[i], range}};
    h_vkCmdPipelineBarrier(cb, STAGE_ALL_COMMANDS, STAGE_TRANSFER, 0, 0, NULL, 0, NULL, 2, pre);
    VkImageBlit blit = {{1, 0, 0, s->layers}, {{0, 0, 0}, {(int32_t)s->vw, (int32_t)s->vh, 1}},
                        {1, 0, 0, s->layers}, {{0, 0, 0}, {(int32_t)s->xw, (int32_t)s->xh, 1}}};
    h_vkCmdBlitImage(cb, s->img[i], LAYOUT_TRANSFER_SRC, s->host[i], LAYOUT_TRANSFER_DST, 1, &blit, 1 /* linear */);
    VkImageMemoryBarrier post[2] = {
        {ST_IMAGE_MEMORY_BARRIER, NULL, ACCESS_TRANSFER_READ, 0, LAYOUT_TRANSFER_SRC, LAYOUT_PRESENT_SRC, QUEUE_FAMILY_IGNORED,
         QUEUE_FAMILY_IGNORED, s->img[i], range},
        {ST_IMAGE_MEMORY_BARRIER, NULL, ACCESS_TRANSFER_WRITE, 0, LAYOUT_TRANSFER_DST, LAYOUT_PRESENT_SRC,
         QUEUE_FAMILY_IGNORED, QUEUE_FAMILY_IGNORED, s->host[i], range}};
    h_vkCmdPipelineBarrier(cb, STAGE_TRANSFER, STAGE_BOTTOM_OF_PIPE, 0, 0, NULL, 0, NULL, 2, post);
    if (h_vkEndCommandBuffer(cb) != VK_SUCCESS) return 0;
    s->recorded[i] = 1;
    return 1;
}

#include <time.h>
static double ms_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static VkResult present_impl(VkQueue q, const VkPresentInfoKHR *pi);
static VKA VkResult w_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi)
{
    double t0 = aw_itrace_on ? ms_now() : 0;
    VkResult r = present_impl(q, pi);
    ITRACE("vulkan: present -> %d image %u, %.2f ms", r, pi && pi->pImageIndices ? pi->pImageIndices[0] : 0, ms_now() - t0);
    return r;
}

static VkResult present_impl(VkQueue q, const VkPresentInfoKHR *pi)
{
    if (!pi || !sscs) return REAL(vkQueuePresentKHR)(q, pi);
    uint32_t n = pi->swapchainCount, family = 0;
    if (n > 8) return REAL(vkQueuePresentKHR)(q, pi);
    struct ssc *sc[8];
    int any = 0;
    pthread_mutex_lock(&mu);
    for (uint32_t i = 0; i < n; i++) {
        sc[i] = ssc_find(pi->pSwapchains[i]);
        any |= sc[i] != NULL;
    }
    int have_family = any && queue_family(q, &family);
    pthread_mutex_unlock(&mu);
    if (!any) return REAL(vkQueuePresentKHR)(q, pi);
    if (!have_family) return VK_ERROR_INITIALIZATION_FAILED;

    VkSemaphore waits[8];
    uint32_t nw = 0;
    VkFlags stages[64];
    for (uint32_t i = 0; i < 64; i++) stages[i] = STAGE_ALL_COMMANDS;
    int first = 1;
    for (uint32_t i = 0; i < n; i++) {
        if (!sc[i]) continue;
        uint32_t idx = pi->pImageIndices[i];
        if (idx >= sc[i]->n) return VK_ERROR_INITIALIZATION_FAILED;
        h_vkWaitForFences(sc[i]->dev, 1, &sc[i]->fence[idx], 1, UINT64_MAX);
        if (!record(sc[i], idx, family)) return VK_ERROR_INITIALIZATION_FAILED;
        h_vkResetFences(sc[i]->dev, 1, &sc[i]->fence[idx]);
        /* the first blit waits for the program's semaphores (each can be waited on once); the present
         * then waits for every blit, which orders it after them too */
        uint32_t nwait = first && pi->waitSemaphoreCount <= 64 ? pi->waitSemaphoreCount : 0;
        VkSubmitInfo si = {ST_SUBMIT_INFO, NULL, nwait, pi->pWaitSemaphores, stages, 1, &sc[i]->cmd[idx], 1, &sc[i]->sem[idx]};
        VkResult r = h_vkQueueSubmit(q, 1, &si, sc[i]->fence[idx]);
        if (r != VK_SUCCESS) return r;
        first = 0;
        waits[nw++] = sc[i]->sem[idx];
    }
    VkPresentInfoKHR p = *pi;
    p.waitSemaphoreCount = nw;
    p.pWaitSemaphores = waits;
    return REAL(vkQueuePresentKHR)(q, &p);
}

/* ------------------------------------------------------------------ installation */
static const struct { const char *name; void *wrap; void **real; } hooks[] = {
#define H(n) {#n, (void *)w_##n, (void **)&h_##n}
    H(vkGetPhysicalDeviceSurfaceCapabilitiesKHR),
    H(vkGetPhysicalDeviceSurfaceCapabilities2KHR),
    H(vkCreateSwapchainKHR),
    H(vkDestroySwapchainKHR),
    H(vkGetSwapchainImagesKHR),
    H(vkQueuePresentKHR),
    H(vkCreateDevice),
    H(vkGetDeviceQueue),
    H(vkGetDeviceQueue2),
#undef H
};

/* vulkan_1.c, once the slots hold the loader's trampolines: the hooked commands go through here */
void aw_vk_scale_install(void)
{
    for (size_t k = 0; k < sizeof hooks / sizeof *hooks; k++) {
        int i = aw_vk_cmd_index(hooks[k].name);
        if (i < 0) continue;
        *hooks[k].real = vk_slot[i]; /* NULL: resolved from the instance on first use (REAL) */
        vk_slot[i] = hooks[k].wrap;
    }
}
