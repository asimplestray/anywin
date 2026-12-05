/* vulkan-1.dll probe: the Windows Vulkan loader of the runtime on top of the host's libvulkan.
 *
 * Loads vulkan-1.dll the way D3D runtimes do (LoadLibrary + GetProcAddress), checks the instance extension
 * list (VK_KHR_win32_surface offered, Linux window systems and callback extensions hidden), creates an
 * instance and a device with a pAllocator the host must never call, renders with transfer commands that
 * go through every thunk class (up to 4, 5-6 and 7+ arguments, float arguments) and reads the result back,
 * checks that a call preserves the Windows callee-saved registers (rsi, rdi, xmm6-15 ...), then creates a
 * Win32 surface on a window, a swap chain on it, clears and presents images, resizes the window and checks
 * that the surface follows the client area.  Prints "ok" / "FAIL" lines and a summary; driven by
 * tests/vulkan_1.sh.  The few Vulkan types used are declared here (mingw has no Vulkan headers); their
 * layout is the same on Windows x64 and Linux.
 *
 * Built for x86-64 and for x86 (PE32, i686 MinGW).  On x86 the Vulkan calls are stdcall and the callbacks
 * are stdcall too, the host calls the program's allocation callbacks (the runtime wraps them; on x86-64
 * pAllocator is not passed on), and the debug extensions are offered; the structures used here have the same
 * layout in both ABIs (tests/vulkan_conv_probe.c covers those that do not).  ANYWIN_VK_NEED_PRESENT=1: the
 * display must present (an X server without DRI3 cannot): otherwise the swap chain checks are skipped when
 * the driver says so. */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int checks, failures;
#define CHECK(cond, ...)                                                                              \
    do {                                                                                              \
        checks++;                                                                                     \
        if (cond)                                                                                     \
            printf("ok   ");                                                                          \
        else {                                                                                        \
            failures++;                                                                               \
            printf("FAIL (line %d) ", __LINE__);                                                      \
        }                                                                                             \
        printf(__VA_ARGS__);                                                                          \
        printf("\n");                                                                                 \
    } while (0)

/* ------------------------------------------------------------------ Vulkan declarations */
typedef int32_t VkResult;
typedef uint32_t VkBool32, VkFlags;
typedef void *VkInstance, *VkPhysicalDevice, *VkDevice, *VkQueue, *VkCommandBuffer;
typedef uint64_t VkImage, VkBuffer, VkDeviceMemory, VkCommandPool, VkFence, VkSemaphore, VkSurfaceKHR, VkSwapchainKHR;
typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction(WINAPI *PFN_gipa)(VkInstance, const char *);

typedef struct { uint32_t width, height; } VkExtent2D;
typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct { int32_t x, y, z; } VkOffset3D;
typedef struct { char extensionName[256]; uint32_t specVersion; } VkExtensionProperties;
typedef struct { int32_t sType; const void *pNext; const char *pApplicationName; uint32_t applicationVersion;
                 const char *pEngineName; uint32_t engineVersion, apiVersion; } VkApplicationInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; const VkApplicationInfo *pApplicationInfo;
                 uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
                 uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames; } VkInstanceCreateInfo;
typedef struct { void *pUserData; void *(WINAPI *pfnAllocation)(void *, size_t, size_t, int);
                 void *(WINAPI *pfnReallocation)(void *, void *, size_t, size_t, int);
                 void (WINAPI *pfnFree)(void *, void *); void *pfnInternalAllocation, *pfnInternalFree; } VkAllocationCallbacks;
typedef struct { VkFlags queueFlags; uint32_t queueCount, timestampValidBits; VkExtent3D granularity; } VkQueueFamilyProperties;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex, queueCount;
                 const float *pQueuePriorities; } VkDeviceQueueCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t queueCreateInfoCount;
                 const VkDeviceQueueCreateInfo *pQueueCreateInfos; uint32_t enabledLayerCount;
                 const char *const *ppEnabledLayerNames; uint32_t enabledExtensionCount;
                 const char *const *ppEnabledExtensionNames; const void *pEnabledFeatures; } VkDeviceCreateInfo;
typedef struct { VkFlags propertyFlags; uint32_t heapIndex; } VkMemoryType;
typedef struct { uint64_t size; VkFlags flags; } VkMemoryHeap;
typedef struct { uint32_t memoryTypeCount; VkMemoryType memoryTypes[32]; uint32_t memoryHeapCount;
                 VkMemoryHeap memoryHeaps[16]; } VkPhysicalDeviceMemoryProperties;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; int32_t imageType, format; VkExtent3D extent;
                 uint32_t mipLevels, arrayLayers; int32_t samples, tiling; VkFlags usage; int32_t sharingMode;
                 uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; int32_t initialLayout; } VkImageCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint64_t size; VkFlags usage; int32_t sharingMode;
                 uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; } VkBufferCreateInfo;
typedef struct { uint64_t size, alignment; uint32_t memoryTypeBits; } VkMemoryRequirements;
typedef struct { int32_t sType; const void *pNext; uint64_t allocationSize; uint32_t memoryTypeIndex; } VkMemoryAllocateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkCommandPool commandPool; int32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo; } VkCommandBufferBeginInfo;
typedef struct { VkFlags aspectMask; uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount; } VkImageSubresourceRange;
typedef struct { VkFlags aspectMask; uint32_t mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;
typedef struct { int32_t sType; const void *pNext; VkFlags srcAccessMask, dstAccessMask; int32_t oldLayout, newLayout;
                 uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex; VkImage image; VkImageSubresourceRange subresourceRange; } VkImageMemoryBarrier;
typedef struct { float float32[4]; } VkClearColorValue;
typedef struct { VkImageSubresourceLayers srcSubresource; VkOffset3D srcOffsets[2]; VkImageSubresourceLayers dstSubresource;
                 VkOffset3D dstOffsets[2]; } VkImageBlit;
typedef struct { uint64_t bufferOffset; uint32_t bufferRowLength, bufferImageHeight; VkImageSubresourceLayers imageSubresource;
                 VkOffset3D imageOffset; VkExtent3D imageExtent; } VkBufferImageCopy;
typedef struct { int32_t sType; const void *pNext; uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores;
                 const VkFlags *pWaitDstStageMask; uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers;
                 uint32_t signalSemaphoreCount; const VkSemaphore *pSignalSemaphores; } VkSubmitInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; } VkSimpleCreateInfo; /* fence, semaphore */
typedef struct { int32_t sType; const void *pNext; VkFlags flags; HINSTANCE hinstance; HWND hwnd; } VkWin32SurfaceCreateInfoKHR;
typedef struct { uint32_t minImageCount, maxImageCount; VkExtent2D currentExtent, minImageExtent, maxImageExtent;
                 uint32_t maxImageArrayLayers; VkFlags supportedTransforms; int32_t currentTransform;
                 VkFlags supportedCompositeAlpha, supportedUsageFlags; } VkSurfaceCapabilitiesKHR;
typedef struct { int32_t format, colorSpace; } VkSurfaceFormatKHR;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; VkSurfaceKHR surface; uint32_t minImageCount;
                 int32_t imageFormat, imageColorSpace; VkExtent2D imageExtent; uint32_t imageArrayLayers;
                 VkFlags imageUsage; int32_t imageSharingMode; uint32_t queueFamilyIndexCount;
                 const uint32_t *pQueueFamilyIndices; int32_t preTransform, compositeAlpha, presentMode;
                 VkBool32 clipped; VkSwapchainKHR oldSwapchain; } VkSwapchainCreateInfoKHR;
typedef struct { int32_t sType; const void *pNext; uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores;
                 uint32_t swapchainCount; const VkSwapchainKHR *pSwapchains; const uint32_t *pImageIndices;
                 VkResult *pResults; } VkPresentInfoKHR;

#define WINVK WINAPI /* VKAPI_CALL on Windows */
#define FN(ret, name, args) static ret(WINVK *name) args
FN(VkResult, vkEnumerateInstanceExtensionProperties, (const char *, uint32_t *, VkExtensionProperties *));
FN(VkResult, vkEnumerateInstanceVersion, (uint32_t *));
FN(VkResult, vkCreateInstance, (const VkInstanceCreateInfo *, const VkAllocationCallbacks *, VkInstance *));
FN(void, vkDestroyInstance, (VkInstance, const VkAllocationCallbacks *));
FN(VkResult, vkEnumeratePhysicalDevices, (VkInstance, uint32_t *, VkPhysicalDevice *));
FN(void, vkGetPhysicalDeviceProperties, (VkPhysicalDevice, void *));
FN(void, vkGetPhysicalDeviceQueueFamilyProperties, (VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *));
FN(void, vkGetPhysicalDeviceMemoryProperties, (VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *));
FN(VkBool32, vkGetPhysicalDeviceWin32PresentationSupportKHR, (VkPhysicalDevice, uint32_t));
FN(VkResult, vkCreateDevice, (VkPhysicalDevice, const VkDeviceCreateInfo *, const VkAllocationCallbacks *, VkDevice *));
FN(PFN_vkVoidFunction, vkGetDeviceProcAddr, (VkDevice, const char *));
FN(void, vkDestroyDevice, (VkDevice, const VkAllocationCallbacks *));
FN(void, vkGetDeviceQueue, (VkDevice, uint32_t, uint32_t, VkQueue *));
FN(VkResult, vkCreateImage, (VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *));
FN(void, vkDestroyImage, (VkDevice, VkImage, const VkAllocationCallbacks *));
FN(VkResult, vkCreateBuffer, (VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *));
FN(void, vkDestroyBuffer, (VkDevice, VkBuffer, const VkAllocationCallbacks *));
FN(void, vkGetImageMemoryRequirements, (VkDevice, VkImage, VkMemoryRequirements *));
FN(void, vkGetBufferMemoryRequirements, (VkDevice, VkBuffer, VkMemoryRequirements *));
FN(VkResult, vkAllocateMemory, (VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *));
FN(void, vkFreeMemory, (VkDevice, VkDeviceMemory, const VkAllocationCallbacks *));
FN(VkResult, vkBindImageMemory, (VkDevice, VkImage, VkDeviceMemory, uint64_t));
FN(VkResult, vkBindBufferMemory, (VkDevice, VkBuffer, VkDeviceMemory, uint64_t));
FN(VkResult, vkMapMemory, (VkDevice, VkDeviceMemory, uint64_t, uint64_t, VkFlags, void **));
FN(void, vkUnmapMemory, (VkDevice, VkDeviceMemory));
FN(VkResult, vkCreateCommandPool, (VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *));
FN(void, vkDestroyCommandPool, (VkDevice, VkCommandPool, const VkAllocationCallbacks *));
FN(VkResult, vkAllocateCommandBuffers, (VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *));
FN(VkResult, vkBeginCommandBuffer, (VkCommandBuffer, const VkCommandBufferBeginInfo *));
FN(VkResult, vkEndCommandBuffer, (VkCommandBuffer));
FN(VkResult, vkResetCommandBuffer, (VkCommandBuffer, VkFlags));
FN(void, vkCmdPipelineBarrier, (VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t,
                                const void *, uint32_t, const VkImageMemoryBarrier *));
FN(void, vkCmdClearColorImage, (VkCommandBuffer, VkImage, int32_t, const VkClearColorValue *, uint32_t,
                                const VkImageSubresourceRange *));
FN(void, vkCmdBlitImage, (VkCommandBuffer, VkImage, int32_t, VkImage, int32_t, uint32_t, const VkImageBlit *, int32_t));
FN(void, vkCmdCopyImageToBuffer, (VkCommandBuffer, VkImage, int32_t, VkBuffer, uint32_t, const VkBufferImageCopy *));
FN(void, vkCmdSetLineWidth, (VkCommandBuffer, float));
FN(void, vkCmdSetDepthBias, (VkCommandBuffer, float, float, float));
FN(VkResult, vkQueueSubmit, (VkQueue, uint32_t, const VkSubmitInfo *, VkFence));
FN(VkResult, vkCreateFence, (VkDevice, const VkSimpleCreateInfo *, const VkAllocationCallbacks *, VkFence *));
FN(void, vkDestroyFence, (VkDevice, VkFence, const VkAllocationCallbacks *));
FN(VkResult, vkWaitForFences, (VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t));
FN(VkResult, vkResetFences, (VkDevice, uint32_t, const VkFence *));
FN(VkResult, vkCreateSemaphore, (VkDevice, const VkSimpleCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *));
FN(void, vkDestroySemaphore, (VkDevice, VkSemaphore, const VkAllocationCallbacks *));
FN(VkResult, vkDeviceWaitIdle, (VkDevice));
FN(VkResult, vkCreateWin32SurfaceKHR, (VkInstance, const VkWin32SurfaceCreateInfoKHR *, const VkAllocationCallbacks *, VkSurfaceKHR *));
FN(void, vkDestroySurfaceKHR, (VkInstance, VkSurfaceKHR, const VkAllocationCallbacks *));
FN(VkResult, vkGetPhysicalDeviceSurfaceSupportKHR, (VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32 *));
FN(VkResult, vkGetPhysicalDeviceSurfaceCapabilitiesKHR, (VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR *));
FN(VkResult, vkGetPhysicalDeviceSurfaceFormatsKHR, (VkPhysicalDevice, VkSurfaceKHR, uint32_t *, VkSurfaceFormatKHR *));
FN(VkResult, vkCreateSwapchainKHR, (VkDevice, const VkSwapchainCreateInfoKHR *, const VkAllocationCallbacks *, VkSwapchainKHR *));
FN(void, vkDestroySwapchainKHR, (VkDevice, VkSwapchainKHR, const VkAllocationCallbacks *));
FN(VkResult, vkGetSwapchainImagesKHR, (VkDevice, VkSwapchainKHR, uint32_t *, VkImage *));
FN(VkResult, vkAcquireNextImageKHR, (VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *));
FN(VkResult, vkQueuePresentKHR, (VkQueue, const VkPresentInfoKHR *));

/* ------------------------------------------------------------------ allocation callbacks */
/* x86-64: the host cannot call ms_abi callbacks, the runtime passes NULL and they are never called.
 * x86: the runtime wraps them as cdecl functions and the host does call them (with the program's user data) */
#ifdef _WIN64
#define IS_X86 0
#else
#define IS_X86 1
#endif
static volatile LONG alloc_calls, alloc_bad_user;
static void *WINAPI a_alloc(void *u, size_t n, size_t al, int scope)
{
    (void)scope;
    InterlockedIncrement(&alloc_calls);
    if (u != (void *)0x1234)
        InterlockedIncrement(&alloc_bad_user);
    return _aligned_malloc(n, al < 16 ? 16 : al);
}
static void *WINAPI a_realloc(void *u, void *p, size_t n, size_t al, int scope)
{
    (void)scope;
    InterlockedIncrement(&alloc_calls);
    if (u != (void *)0x1234)
        InterlockedIncrement(&alloc_bad_user);
    return _aligned_realloc(p, n, al < 16 ? 16 : al);
}
static void WINAPI a_free(void *u, void *p)
{
    InterlockedIncrement(&alloc_calls);
    if (u != (void *)0x1234)
        InterlockedIncrement(&alloc_bad_user);
    _aligned_free(p);
}
static const VkAllocationCallbacks ALLOC = {(void *)0x1234, a_alloc, a_realloc, a_free, NULL, NULL};

/* ------------------------------------------------------------------ callee-saved registers across a call */
#ifdef _WIN64
/* calls fn(a1, a2) with patterns in every register the Windows ABI says the callee keeps (rbx, rbp, rsi,
 * rdi, r12-r15, xmm6-xmm15) and returns how many of them changed */
int regs_check(void *a1, void *a2, void *fn);
__asm__(".text\n"
        ".globl regs_check\n"
        "regs_check:\n"
        "    push %rbx\n push %rbp\n push %rsi\n push %rdi\n push %r12\n push %r13\n push %r14\n push %r15\n"
        "    sub $200, %rsp\n" /* 160 xmm save + 32 shadow + 8 align */
        "    movdqu %xmm6, 32(%rsp)\n movdqu %xmm7, 48(%rsp)\n movdqu %xmm8, 64(%rsp)\n movdqu %xmm9, 80(%rsp)\n"
        "    movdqu %xmm10, 96(%rsp)\n movdqu %xmm11, 112(%rsp)\n movdqu %xmm12, 128(%rsp)\n movdqu %xmm13, 144(%rsp)\n"
        "    movdqu %xmm14, 160(%rsp)\n movdqu %xmm15, 176(%rsp)\n"
        "    mov %r8, %rax\n"
        "    movabs $0x1111111111111111, %rbx\n movabs $0x2222222222222222, %rbp\n"
        "    movabs $0x3333333333333333, %rsi\n movabs $0x4444444444444444, %rdi\n"
        "    movabs $0x5555555555555555, %r12\n movabs $0x6666666666666666, %r13\n"
        "    movabs $0x7777777777777777, %r14\n movabs $0x0123456789abcdef, %r15\n"
        "    movq %rbx, %xmm6\n movq %rbp, %xmm7\n movq %rsi, %xmm8\n movq %rdi, %xmm9\n movq %r12, %xmm10\n"
        "    movq %r13, %xmm11\n movq %r14, %xmm12\n movq %r15, %xmm13\n movq %rbx, %xmm14\n movq %rsi, %xmm15\n"
        "    call *%rax\n"
        "    xor %eax, %eax\n"
        "    movabs $0x1111111111111111, %rcx\n cmp %rcx, %rbx\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm6, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm14, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movabs $0x2222222222222222, %rcx\n cmp %rcx, %rbp\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm7, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movabs $0x3333333333333333, %rcx\n cmp %rcx, %rsi\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm8, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm15, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movabs $0x4444444444444444, %rcx\n cmp %rcx, %rdi\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm9, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movabs $0x5555555555555555, %rcx\n cmp %rcx, %r12\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm10, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movabs $0x6666666666666666, %rcx\n cmp %rcx, %r13\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm11, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movabs $0x7777777777777777, %rcx\n cmp %rcx, %r14\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm12, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movabs $0x0123456789abcdef, %rcx\n cmp %rcx, %r15\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movq %xmm13, %r8\n cmp %rcx, %r8\n setne %dl\n movzbl %dl, %edx\n add %edx, %eax\n"
        "    movdqu 32(%rsp), %xmm6\n movdqu 48(%rsp), %xmm7\n movdqu 64(%rsp), %xmm8\n movdqu 80(%rsp), %xmm9\n"
        "    movdqu 96(%rsp), %xmm10\n movdqu 112(%rsp), %xmm11\n movdqu 128(%rsp), %xmm12\n movdqu 144(%rsp), %xmm13\n"
        "    movdqu 160(%rsp), %xmm14\n movdqu 176(%rsp), %xmm15\n"
        "    add $200, %rsp\n"
        "    pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rdi\n pop %rsi\n pop %rbp\n pop %rbx\n"
        "    ret\n");

#else
/* calls fn(a1, a2) (stdcall) with patterns in the registers every x86 callee keeps (ebx, ebp, esi, edi) and
 * returns a bit for each that changed, plus 1 when the stack pointer is not what a stdcall callee leaves */
int regs_check(void *a1, void *a2, void *fn);
__asm__(".text\n"
        ".globl _regs_check\n"
        "_regs_check:\n"
        "    push %ebx\n push %ebp\n push %esi\n push %edi\n"
        "    mov 28(%esp), %eax\n"
        "    push $0xdeadbeef\n push 28(%esp)\n push 28(%esp)\n" /* sentinel, a2, a1 */
        "    mov $0x11111111, %ebx\n mov $0x22222222, %ebp\n mov $0x33333333, %esi\n mov $0x44444444, %edi\n"
        "    call *%eax\n"
        "    xor %eax, %eax\n"
        "    cmpl $0xdeadbeef, (%esp)\n je 1f\n add $1, %eax\n1:\n"
        "    cmp $0x11111111, %ebx\n je 2f\n add $2, %eax\n2:\n"
        "    cmp $0x22222222, %ebp\n je 3f\n add $4, %eax\n3:\n"
        "    cmp $0x33333333, %esi\n je 4f\n add $8, %eax\n4:\n"
        "    cmp $0x44444444, %edi\n je 5f\n add $16, %eax\n5:\n"
        "    add $4, %esp\n"
        "    pop %edi\n pop %esi\n pop %ebp\n pop %ebx\n"
        "    ret\n");
#endif

/* ------------------------------------------------------------------ helpers */
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkPhysicalDeviceMemoryProperties memprops;
static VkCommandPool pool;
static VkCommandBuffer cmd;
static VkFence fence;

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name))
            return 1;
    return 0;
}

static int mem_type(uint32_t bits, VkFlags want)
{
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits >> i & 1) && (memprops.memoryTypes[i].propertyFlags & want) == want)
            return (int)i;
    return -1;
}

static VkImageMemoryBarrier barrier(VkImage img, VkFlags src, VkFlags dst, int32_t from, int32_t to)
{
    VkImageMemoryBarrier b = {45, NULL, src, dst, from, to, ~0u, ~0u, img, {1, 0, 1, 0, 1}};
    return b;
}

static int submit_wait(void)
{
    VkSubmitInfo si = {4, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    if (vkQueueSubmit(queue, 1, &si, fence))
        return 0;
    VkResult r = vkWaitForFences(dev, 1, &fence, 1, 5000000000ull);
    vkResetFences(dev, 1, &fence);
    return r == 0;
}

#define LOADI(name) (*(PFN_vkVoidFunction *)&name = gipa(inst, #name))
#define LOADD(name) (*(PFN_vkVoidFunction *)&name = vkGetDeviceProcAddr(dev, #name))

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcA(h, m, w, l);
}

static void pump(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
        DispatchMessageA(&msg);
}

/* "static": in a statically linked ELF there is no host libvulkan; everything must fail cleanly, as on a
 * Windows machine without a Vulkan driver */
static int static_check(HMODULE vk, PFN_gipa gipa)
{
    CHECK(gipa(NULL, "vkCreateInstance") == NULL, "vkGetInstanceProcAddr: no driver, no commands");
    *(FARPROC *)&vkEnumerateInstanceExtensionProperties = GetProcAddress(vk, "vkEnumerateInstanceExtensionProperties");
    *(FARPROC *)&vkCreateInstance = GetProcAddress(vk, "vkCreateInstance");
    CHECK(vkEnumerateInstanceExtensionProperties && vkCreateInstance, "exported global commands");
    if (!vkEnumerateInstanceExtensionProperties || !vkCreateInstance)
        return 1;
    uint32_t n = 99;
    VkResult r = vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    CHECK(r == 0 && n == 0, "no instance extensions (%u)", n);
    VkInstanceCreateInfo ici = {1, NULL, 0, NULL, 0, NULL, 0, NULL};
    r = vkCreateInstance(&ici, NULL, &inst);
    CHECK(r == -3, "vkCreateInstance -> VK_ERROR_INITIALIZATION_FAILED (%d)", r);
    printf("vulkan_probe: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    CHECK(vk != NULL, "LoadLibrary(vulkan-1.dll)");
    PFN_gipa gipa = vk ? (PFN_gipa)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr") : NULL;
    CHECK(gipa != NULL, "GetProcAddress(vkGetInstanceProcAddr)");
    if (!gipa) {
        printf("vulkan_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "static"))
        return static_check(vk, gipa);
    LOADI(vkEnumerateInstanceExtensionProperties);
    LOADI(vkEnumerateInstanceVersion);
    LOADI(vkCreateInstance);
    CHECK(vkEnumerateInstanceExtensionProperties && vkCreateInstance, "global commands with a NULL instance");
    CHECK(gipa(NULL, "vkCreateDevice") == NULL, "no device command without an instance");
    uint32_t ver = 0;
    if (vkEnumerateInstanceVersion)
        vkEnumerateInstanceVersion(&ver);
    printf("     instance version %u.%u.%u\n", ver >> 22, ver >> 12 & 0x3ff, ver & 0xfff);

    uint32_t n = 0;
    VkResult r = vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    VkExtensionProperties ext[512];
    if (n > 512)
        n = 512;
    r = vkEnumerateInstanceExtensionProperties(NULL, &n, ext);
    CHECK(r == 0 && n > 0, "instance extensions: %u", n);
    CHECK(has_ext(ext, n, "VK_KHR_surface") && has_ext(ext, n, "VK_KHR_win32_surface"),
          "VK_KHR_surface and VK_KHR_win32_surface offered");
    CHECK(!has_ext(ext, n, "VK_KHR_xcb_surface") && !has_ext(ext, n, "VK_KHR_xlib_surface") &&
              !has_ext(ext, n, "VK_KHR_wayland_surface"),
          "Linux window systems hidden");
    if (IS_X86)
        CHECK(has_ext(ext, n, "VK_EXT_debug_utils") && has_ext(ext, n, "VK_EXT_debug_report"),
              "debug extensions offered (x86 wraps their callbacks)");
    else
        CHECK(!has_ext(ext, n, "VK_EXT_debug_utils"), "callback extensions hidden (x86-64)");
    uint32_t one = 1;
    VkExtensionProperties first;
    CHECK(vkEnumerateInstanceExtensionProperties(NULL, &one, &first) == 5 /* VK_INCOMPLETE */ && one == 1,
          "short extension array: VK_INCOMPLETE");

    VkApplicationInfo app = {0, NULL, "vulkan_probe", 1, "anywin", 1, (1u << 22) | (1u << 12)};
    const char *bad[] = {"VK_KHR_surface", "VK_KHR_xcb_surface"};
    VkInstanceCreateInfo ici = {1, NULL, 0, &app, 0, NULL, 2, bad};
    CHECK(vkCreateInstance(&ici, NULL, &inst) == -7, "hidden extension refused (VK_ERROR_EXTENSION_NOT_PRESENT)");
    const char *exts[] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    ici.ppEnabledExtensionNames = exts;
    r = vkCreateInstance(&ici, &ALLOC, &inst);
    CHECK(r == 0, "vkCreateInstance with VK_KHR_win32_surface -> %d", r);
    if (r) {
        printf("vulkan_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    CHECK(gipa(inst, "vkCreateXcbSurfaceKHR") == NULL && (IS_X86 || gipa(inst, "vkCreateDebugUtilsMessengerEXT") == NULL),
          "commands of hidden extensions are NULL");
    CHECK(gipa(inst, "vkNoSuchCommand") == NULL, "unknown command is NULL");
    LOADI(vkDestroyInstance);
    LOADI(vkEnumeratePhysicalDevices);
    LOADI(vkGetPhysicalDeviceProperties);
    LOADI(vkGetPhysicalDeviceQueueFamilyProperties);
    LOADI(vkGetPhysicalDeviceMemoryProperties);
    LOADI(vkGetPhysicalDeviceWin32PresentationSupportKHR);
    LOADI(vkCreateDevice);
    LOADI(vkGetDeviceProcAddr);
    LOADI(vkCreateWin32SurfaceKHR);
    LOADI(vkDestroySurfaceKHR);
    LOADI(vkGetPhysicalDeviceSurfaceSupportKHR);
    LOADI(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    LOADI(vkGetPhysicalDeviceSurfaceFormatsKHR);
    /* an exported core command straight from the module, as an import from vulkan-1.lib would bind it */
    void *exported = (void *)GetProcAddress(vk, "vkEnumeratePhysicalDevices");
    CHECK(exported != NULL, "vkEnumeratePhysicalDevices exported by vulkan-1.dll");

    VkPhysicalDevice pds[16];
    n = 16;
    r = ((VkResult(WINVK *)(VkInstance, uint32_t *, VkPhysicalDevice *))exported)(inst, &n, pds);
    CHECK(r == 0 && n > 0, "physical devices: %u", n);
    if (r || !n) {
        printf("vulkan_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    pd = pds[0];
    unsigned char props[1024];
    vkGetPhysicalDeviceProperties(pd, props);
    printf("     device: %s\n", (const char *)props + 20);
    CHECK(regs_check(pd, props, (void *)vkGetPhysicalDeviceProperties) == 0,
          IS_X86 ? "callee-saved registers (ebx ebp esi edi) and the stack kept across a call"
                 : "callee-saved registers (rbx rbp rsi rdi r12-r15 xmm6-15) kept across a call");
    vkGetPhysicalDeviceMemoryProperties(pd, &memprops);
    VkQueueFamilyProperties qf[16];
    n = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qf);
    qfam = ~0u;
    for (uint32_t i = 0; i < n && qfam == ~0u; i++)
        if (qf[i].queueFlags & 1)
            qfam = i;
    CHECK(qfam != ~0u, "graphics queue family %u", qfam);
    VkBool32 psup = vkGetPhysicalDeviceWin32PresentationSupportKHR && vkGetPhysicalDeviceWin32PresentationSupportKHR(pd, qfam);
    if (!psup && !(getenv("ANYWIN_VK_NEED_PRESENT") && *getenv("ANYWIN_VK_NEED_PRESENT") == '1'))
        printf("skip vkGetPhysicalDeviceWin32PresentationSupportKHR: this display cannot present\n");
    else
        CHECK(psup, "vkGetPhysicalDeviceWin32PresentationSupportKHR");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {2, NULL, 0, qfam, 1, &prio};
    const char *dext[] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci = {3, NULL, 0, 1, &qci, 0, NULL, 1, dext, NULL};
    r = vkCreateDevice(pd, &dci, &ALLOC, &dev);
    CHECK(r == 0, "vkCreateDevice -> %d", r);
    if (r) {
        printf("vulkan_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    LOADD(vkDestroyDevice); LOADD(vkGetDeviceQueue); LOADD(vkCreateImage); LOADD(vkDestroyImage);
    LOADD(vkCreateBuffer); LOADD(vkDestroyBuffer); LOADD(vkGetImageMemoryRequirements);
    LOADD(vkGetBufferMemoryRequirements); LOADD(vkAllocateMemory); LOADD(vkFreeMemory); LOADD(vkBindImageMemory);
    LOADD(vkBindBufferMemory); LOADD(vkMapMemory); LOADD(vkUnmapMemory); LOADD(vkCreateCommandPool);
    LOADD(vkDestroyCommandPool); LOADD(vkAllocateCommandBuffers); LOADD(vkBeginCommandBuffer);
    LOADD(vkEndCommandBuffer); LOADD(vkResetCommandBuffer); LOADD(vkCmdPipelineBarrier); LOADD(vkCmdClearColorImage);
    LOADD(vkCmdBlitImage); LOADD(vkCmdCopyImageToBuffer); LOADD(vkCmdSetLineWidth); LOADD(vkCmdSetDepthBias);
    LOADD(vkQueueSubmit); LOADD(vkCreateFence); LOADD(vkDestroyFence); LOADD(vkWaitForFences); LOADD(vkResetFences);
    LOADD(vkCreateSemaphore); LOADD(vkDestroySemaphore); LOADD(vkDeviceWaitIdle); LOADD(vkCreateSwapchainKHR);
    LOADD(vkDestroySwapchainKHR); LOADD(vkGetSwapchainImagesKHR); LOADD(vkAcquireNextImageKHR);
    LOADD(vkQueuePresentKHR);
    CHECK(vkCmdBlitImage && vkQueuePresentKHR && vkCmdSetLineWidth, "device commands through vkGetDeviceProcAddr");
    CHECK(vkGetDeviceProcAddr(dev, "vkCreateInstance") == NULL, "no instance command from vkGetDeviceProcAddr");
    vkGetDeviceQueue(dev, qfam, 0, &queue);

    /* transfer path: clear image A, blit A -> B (8 arguments), copy B to a host buffer, read it back */
    const uint32_t W = 64, H = 32;
    VkImageCreateInfo ii = {14, NULL, 0, 1, 37 /* R8G8B8A8_UNORM */, {W, H, 1}, 1, 1, 1, 0 /* optimal */,
                            1 | 2 /* transfer src | dst */, 0, 0, NULL, 0};
    VkImage img[2];
    VkDeviceMemory imem[2];
    for (int i = 0; i < 2; i++) {
        VkMemoryRequirements mr;
        r = vkCreateImage(dev, &ii, &ALLOC, &img[i]);
        vkGetImageMemoryRequirements(dev, img[i], &mr);
        VkMemoryAllocateInfo mai = {5, NULL, mr.size, (uint32_t)mem_type(mr.memoryTypeBits, 0)};
        r |= vkAllocateMemory(dev, &mai, &ALLOC, &imem[i]);
        r |= vkBindImageMemory(dev, img[i], imem[i], 0);
    }
    CHECK(r == 0, "two images with memory");
    VkBuffer buf;
    VkDeviceMemory bmem;
    VkBufferCreateInfo bci = {12, NULL, 0, W * H * 4, 2 /* transfer dst */, 0, 0, NULL};
    VkMemoryRequirements bmr;
    r = vkCreateBuffer(dev, &bci, &ALLOC, &buf);
    vkGetBufferMemoryRequirements(dev, buf, &bmr);
    int bt = mem_type(bmr.memoryTypeBits, 2 | 4);
    VkMemoryAllocateInfo bmai = {5, NULL, bmr.size, (uint32_t)bt};
    r |= bt < 0 ? -1 : vkAllocateMemory(dev, &bmai, &ALLOC, &bmem);
    r |= vkBindBufferMemory(dev, buf, bmem, 0);
    CHECK(r == 0, "host-visible read-back buffer");
    VkCommandPoolCreateInfo cpi = {39, NULL, 2 /* reset command buffer */, qfam};
    r = vkCreateCommandPool(dev, &cpi, &ALLOC, &pool);
    VkCommandBufferAllocateInfo cai = {40, NULL, pool, 0, 1};
    r |= vkAllocateCommandBuffers(dev, &cai, &cmd);
    VkSimpleCreateInfo fci = {8, NULL, 0};
    r |= vkCreateFence(dev, &fci, &ALLOC, &fence);
    CHECK(r == 0, "command pool, command buffer, fence");

    VkCommandBufferBeginInfo bi = {42, NULL, 1, NULL};
    vkBeginCommandBuffer(cmd, &bi);
    vkCmdSetLineWidth(cmd, 1.0f);              /* float arguments: C thunks */
    vkCmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
    VkImageMemoryBarrier b[2] = {barrier(img[0], 0, 0x1000, 0, 7), barrier(img[1], 0, 0x1000, 0, 7)};
    vkCmdPipelineBarrier(cmd, 1, 0x1000, 0, 0, NULL, 0, NULL, 2, b); /* 10 arguments */
    VkClearColorValue red = {{1.0f, 0.0f, 0.0f, 1.0f}}, blue = {{0.0f, 0.0f, 1.0f, 1.0f}};
    VkImageSubresourceRange all = {1, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, img[0], 7, &red, 1, &all);
    vkCmdClearColorImage(cmd, img[1], 7, &blue, 1, &all);
    b[0] = barrier(img[0], 0x1000, 0x800, 7, 6);
    vkCmdPipelineBarrier(cmd, 0x1000, 0x1000, 0, 0, NULL, 0, NULL, 1, b);
    /* left half of A onto the left half of B: B stays blue on the right */
    VkImageBlit blit = {{1, 0, 0, 1}, {{0, 0, 0}, {(int)W / 2, (int)H, 1}}, {1, 0, 0, 1}, {{0, 0, 0}, {(int)W / 2, (int)H, 1}}};
    vkCmdBlitImage(cmd, img[0], 6, img[1], 7, 1, &blit, 0 /* nearest */);
    b[0] = barrier(img[1], 0x1000, 0x800, 7, 6);
    vkCmdPipelineBarrier(cmd, 0x1000, 0x1000, 0, 0, NULL, 0, NULL, 1, b);
    VkBufferImageCopy cp = {0, 0, 0, {1, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cmd, img[1], 6, buf, 1, &cp);
    r = vkEndCommandBuffer(cmd);
    CHECK(r == 0 && submit_wait(), "clear, blit and copy submitted and finished");
    uint32_t *px = NULL;
    r = vkMapMemory(dev, bmem, 0, W * H * 4, 0, (void **)&px);
    CHECK(r == 0 && px, "vkMapMemory");
    if (px) {
        printf("     read back: left 0x%08x right 0x%08x\n", px[H / 2 * W + 3], px[H / 2 * W + W - 3]);
        CHECK(px[H / 2 * W + 3] == 0xff0000ff, "left half is red (blitted)");
        CHECK(px[H / 2 * W + W - 3] == 0xffff0000, "right half is blue (cleared)");
        vkUnmapMemory(dev, bmem);
    }

    /* window, Win32 surface, swap chain */
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "anywin_vk";
    RegisterClassA(&wc);
    RECT rc = {0, 0, 256, 192};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowA("anywin_vk", "anywin vulkan probe", WS_OVERLAPPEDWINDOW, 60, 60, rc.right - rc.left,
                              rc.bottom - rc.top, NULL, NULL, wc.hInstance, NULL);
    ShowWindow(hwnd, SW_SHOW);
    pump();
    VkWin32SurfaceCreateInfoKHR sci = {1000009000, NULL, 0, wc.hInstance, hwnd};
    VkSurfaceKHR surf = 0;
    r = vkCreateWin32SurfaceKHR(inst, &sci, &ALLOC, &surf);
    CHECK(r == 0 && surf, "vkCreateWin32SurfaceKHR -> %d", r);
    VkBool32 sup = 0;
    vkGetPhysicalDeviceSurfaceSupportKHR(pd, qfam, surf, &sup);
    const char *need = getenv("ANYWIN_VK_NEED_PRESENT");
    if (!sup && !(need && *need == '1')) {
        /* an X server without DRI3 (a private Xvfb) cannot present: the rest needs a real display */
        printf("skip swap chain checks: the queue family cannot present to the surface on this display\n");
        vkDestroySurfaceKHR(inst, surf, &ALLOC);
        DestroyWindow(hwnd);
        goto teardown;
    }
    CHECK(sup, "queue family can present to the surface");
    VkSurfaceCapabilitiesKHR caps;
    r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
    CHECK(r == 0 && caps.currentExtent.width == 256 && caps.currentExtent.height == 192,
          "surface extent is the client area: %ux%u", caps.currentExtent.width, caps.currentExtent.height);
    VkSurfaceFormatKHR fmts[32];
    n = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &n, fmts);
    CHECK(n > 0, "surface formats: %u", n);
    VkSemaphore acq;
    VkSimpleCreateInfo sei = {9, NULL, 0};
    r = vkCreateSemaphore(dev, &sei, &ALLOC, &acq);
    VkSwapchainKHR sc = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t w = caps.currentExtent.width, h = caps.currentExtent.height;
        VkSwapchainCreateInfoKHR sw = {1000001000, NULL, 0, surf, caps.minImageCount < 2 ? 2 : caps.minImageCount,
                                       fmts[0].format, fmts[0].colorSpace, {w, h}, 1, 0x10 | 2 /* attachment, dst */,
                                       0, 0, NULL, caps.currentTransform, 1 /* opaque */, 2 /* FIFO */, 1, sc};
        VkSwapchainKHR old = sc;
        r = vkCreateSwapchainKHR(dev, &sw, &ALLOC, &sc);
        CHECK(r == 0, "swap chain %ux%u -> %d", w, h, r);
        if (old)
            vkDestroySwapchainKHR(dev, old, &ALLOC);
        if (r) {
            sc = 0;
            break;
        }
        VkImage simg[8];
        uint32_t ni = 8;
        vkGetSwapchainImagesKHR(dev, sc, &ni, simg);
        int presented = 0;
        for (int f = 0; f < 6; f++) {
            uint32_t idx = 0;
            r = vkAcquireNextImageKHR(dev, sc, 2000000000ull, acq, 0, &idx);
            if (r != 0 && r != 1000001003 /* suboptimal */)
                break;
            vkResetCommandBuffer(cmd, 0);
            vkBeginCommandBuffer(cmd, &bi);
            VkImageMemoryBarrier sb = barrier(simg[idx], 0, 0x1000, 0, 7);
            vkCmdPipelineBarrier(cmd, 0x10000, 0x1000, 0, 0, NULL, 0, NULL, 1, &sb);
            VkClearColorValue c = {{0.0f, 0.5f, 0.0f, 1.0f}};
            vkCmdClearColorImage(cmd, simg[idx], 7, &c, 1, &all);
            sb = barrier(simg[idx], 0x1000, 0, 7, 1000001002 /* present src */);
            vkCmdPipelineBarrier(cmd, 0x1000, 0x2000, 0, 0, NULL, 0, NULL, 1, &sb);
            vkEndCommandBuffer(cmd);
            VkFlags stage = 0x1000;
            VkSubmitInfo si = {4, NULL, 1, &acq, &stage, 1, &cmd, 0, NULL};
            vkQueueSubmit(queue, 1, &si, fence);
            vkWaitForFences(dev, 1, &fence, 1, 5000000000ull);
            vkResetFences(dev, 1, &fence);
            VkPresentInfoKHR pi = {1000001001, NULL, 0, NULL, 1, &sc, &idx, NULL};
            r = vkQueuePresentKHR(queue, &pi);
            if (r == 0 || r == 1000001003)
                presented++;
            pump();
        }
        CHECK(presented == 6, "6 frames acquired, cleared and presented (%d)", presented);
        if (pass == 0) {
            /* resize: the surface (X child window) follows the client area */
            rc.left = rc.top = 0;
            rc.right = 320;
            rc.bottom = 200;
            AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(hwnd, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
            pump();
            vkDeviceWaitIdle(dev);
            vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
            CHECK(caps.currentExtent.width == 320 && caps.currentExtent.height == 200,
                  "surface extent after the resize: %ux%u", caps.currentExtent.width, caps.currentExtent.height);
        }
    }
    vkDeviceWaitIdle(dev);
    if (sc)
        vkDestroySwapchainKHR(dev, sc, &ALLOC);
    vkDestroySurfaceKHR(inst, surf, &ALLOC);
    DestroyWindow(hwnd);
    vkDestroySemaphore(dev, acq, &ALLOC);
teardown:
    vkDeviceWaitIdle(dev);
    vkDestroyFence(dev, fence, &ALLOC);
    vkDestroyCommandPool(dev, pool, &ALLOC);
    vkDestroyBuffer(dev, buf, &ALLOC);
    vkFreeMemory(dev, bmem, &ALLOC);
    for (int i = 0; i < 2; i++) {
        vkDestroyImage(dev, img[i], &ALLOC);
        vkFreeMemory(dev, imem[i], &ALLOC);
    }
    vkDestroyDevice(dev, &ALLOC);
    vkDestroyInstance(inst, &ALLOC);
    if (IS_X86)
        CHECK(alloc_calls > 0 && alloc_bad_user == 0,
              "the host called the program's stdcall allocation callbacks (%ld calls) with its user data", (long)alloc_calls);
    else
        CHECK(alloc_calls == 0, "the host never called the program's allocation callbacks (%ld calls)", (long)alloc_calls);
    printf("vulkan_probe: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
