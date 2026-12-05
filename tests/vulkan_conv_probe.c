/* Vulkan structure conversion probe: what a 32-bit program needs from vulkan-1.dll that a 64-bit one gets for
 * free.  Win32 x86 aligns 64-bit members (VkDeviceSize, non-dispatchable handles, uint64_t) to 8, the host's
 * i386 libvulkan to 4, and Win32 calls are stdcall, so the runtime converts structures (pNext chains,
 * nested arrays, results) and wraps callbacks.  The same program runs as a 64-bit one, where nothing is
 * converted: every check below must pass in both, which is what tells a conversion bug from a wrong check.
 *
 * Checks, all on the host's Vulkan driver:
 *   - memory properties (VkMemoryHeap holds a VkDeviceSize), also through vkGetPhysicalDeviceMemoryProperties2;
 *   - vkGetPhysicalDeviceProperties2 with a pNext chain of output structures that differ (u64 members) and
 *     that do not, compared with each other and with vkGetPhysicalDeviceProperties;
 *   - features through a pNext chain into vkCreateDevice, a timeline semaphore (u64 initial value in a pNext
 *     structure, u64 counter values) signalled by the host and by a queue submission;
 *   - buffer / memory requirements (u64 sizes), allocation callbacks (stdcall callbacks the host calls);
 *   - a compute dispatch that writes a storage image and reads a storage buffer, with the descriptors set by
 *     vkUpdateDescriptorSets (VkDescriptorImageInfo, VkDescriptorBufferInfo; unused pointers in
 *     VkWriteDescriptorSet left invalid) and by a descriptor update template over program-layout data;
 *     the image is copied to a buffer and its pixels checked; the pipeline is created with a
 *     VkPipelineCreationFeedbackCreateInfo (Vulkan 1.3): the host writes the feedback (a VkDeviceSize-sized
 *     duration) through pointers inside a read-only argument, which must reach the program's memory;
 *   - x86 only (the callbacks are hidden on x86-64): VK_EXT_debug_utils and VK_EXT_debug_report callbacks, a
 *     messenger in the pNext chain of vkCreateInstance, vkSubmitDebugUtilsMessageEXT with a VkDebugUtils
 *     ObjectNameInfoEXT holding a 64-bit handle that arrives in the callback unchanged; the device memory
 *     report callback (VK_EXT_device_memory_report, when the driver has it) of a device created with the
 *     callback in its pNext chain, whose data holds 64-bit sizes and handles.
 * Prints "ok" / "FAIL" / "skip" lines and "vulkan_conv_probe: N checks, M failures"; driven by
 * tests/vulkan_1.sh.  The Vulkan types used are declared here (mingw has no Vulkan headers). */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>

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

#ifdef _WIN64
#define IS_X86 0
#else
#define IS_X86 1
#endif

/* ------------------------------------------------------------------ Vulkan declarations */
typedef int32_t VkResult;
typedef uint32_t VkBool32, VkFlags;
typedef uint64_t VkDeviceSize;
typedef void *VkInstance, *VkPhysicalDevice, *VkDevice, *VkQueue, *VkCommandBuffer;
typedef uint64_t VkImage, VkBuffer, VkDeviceMemory, VkCommandPool, VkFence, VkSemaphore, VkImageView,
    VkShaderModule, VkSampler, VkDescriptorSetLayout, VkPipelineLayout, VkDescriptorPool, VkDescriptorSet, VkPipeline,
    VkDescriptorUpdateTemplate, VkDebugUtilsMessengerEXT, VkDebugReportCallbackEXT;
typedef void (*PFN_vkVoidFunction)(void);

typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct { int32_t x, y, z; } VkOffset3D;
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
typedef struct { VkDeviceSize size; VkFlags flags; } VkMemoryHeap;
typedef struct { uint32_t memoryTypeCount; VkMemoryType memoryTypes[32]; uint32_t memoryHeapCount;
                 VkMemoryHeap memoryHeaps[16]; } VkPhysicalDeviceMemoryProperties;
typedef struct { int32_t sType; void *pNext; VkPhysicalDeviceMemoryProperties memoryProperties; } VkPhysicalDeviceMemoryProperties2;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; int32_t imageType, format; VkExtent3D extent;
                 uint32_t mipLevels, arrayLayers; int32_t samples, tiling; VkFlags usage; int32_t sharingMode;
                 uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; int32_t initialLayout; } VkImageCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; VkDeviceSize size; VkFlags usage; int32_t sharingMode;
                 uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; } VkBufferCreateInfo;
typedef struct { VkDeviceSize size, alignment; uint32_t memoryTypeBits; } VkMemoryRequirements;
typedef struct { int32_t sType; const void *pNext; VkDeviceSize allocationSize; uint32_t memoryTypeIndex; } VkMemoryAllocateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkCommandPool commandPool; int32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo; } VkCommandBufferBeginInfo;
typedef struct { VkFlags aspectMask; uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount; } VkImageSubresourceRange;
typedef struct { VkFlags aspectMask; uint32_t mipLevel, baseArrayLayer, layerCount; } VkImageSubresourceLayers;
typedef struct { int32_t sType; const void *pNext; VkFlags srcAccessMask, dstAccessMask; int32_t oldLayout, newLayout;
                 uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex; VkImage image; VkImageSubresourceRange subresourceRange; } VkImageMemoryBarrier;
typedef struct { VkDeviceSize bufferOffset; uint32_t bufferRowLength, bufferImageHeight; VkImageSubresourceLayers imageSubresource;
                 VkOffset3D imageOffset; VkExtent3D imageExtent; } VkBufferImageCopy;
typedef struct { int32_t sType; const void *pNext; uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores;
                 const VkFlags *pWaitDstStageMask; uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers;
                 uint32_t signalSemaphoreCount; const VkSemaphore *pSignalSemaphores; } VkSubmitInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; } VkSimpleCreateInfo; /* fence */

/* properties and features */
typedef struct { int32_t sType; void *pNext; unsigned char properties[900]; } VkPhysicalDeviceProperties2; /* properties: at least its size */
typedef struct { int32_t sType; void *pNext; uint8_t deviceUUID[16], driverUUID[16], deviceLUID[8];
                 uint32_t deviceNodeMask; VkBool32 deviceLUIDValid; } VkPhysicalDeviceIDProperties;
typedef struct { int32_t sType; void *pNext; uint32_t maxPerSetDescriptors; uint64_t maxMemoryAllocationSize; } VkPhysicalDeviceMaintenance3Properties;
typedef struct { int32_t sType; void *pNext; uint8_t deviceUUID[16], driverUUID[16], deviceLUID[8];
                 uint32_t deviceNodeMask; VkBool32 deviceLUIDValid; uint32_t subgroupSize; VkFlags subgroupSupportedStages,
                 subgroupSupportedOperations; VkBool32 subgroupQuadOperationsInAllStages; int32_t pointClippingBehavior;
                 uint32_t maxMultiviewViewCount, maxMultiviewInstanceIndex; VkBool32 protectedNoFault, maxPerSetDescriptors_;
                 uint64_t maxMemoryAllocationSize; } VkPhysicalDeviceVulkan11Properties;
typedef struct { int32_t sType; void *pNext; VkBool32 features[55]; } VkPhysicalDeviceFeatures2;
typedef struct { int32_t sType; void *pNext; VkBool32 timelineSemaphore; } VkPhysicalDeviceTimelineSemaphoreFeatures;
typedef struct { int32_t sType; const void *pNext; int32_t semaphoreType; uint64_t initialValue; } VkSemaphoreTypeCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkSemaphore semaphore; uint64_t value; } VkSemaphoreSignalInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t semaphoreCount; const VkSemaphore *pSemaphores;
                 const uint64_t *pValues; } VkSemaphoreWaitInfo;
typedef struct { int32_t sType; const void *pNext; uint32_t waitSemaphoreValueCount; const uint64_t *pWaitSemaphoreValues;
                 uint32_t signalSemaphoreValueCount; const uint64_t *pSignalSemaphoreValues; } VkTimelineSemaphoreSubmitInfo;
typedef struct { int32_t sType; const void *pNext; VkBuffer buffer; } VkBufferMemoryRequirementsInfo2;
typedef struct { int32_t sType; void *pNext; VkMemoryRequirements memoryRequirements; } VkMemoryRequirements2;

/* compute */
typedef struct { int32_t sType; const void *pNext; VkFlags flags; size_t codeSize; const uint32_t *pCode; } VkShaderModuleCreateInfo;
typedef struct { uint32_t binding; int32_t descriptorType; uint32_t descriptorCount; VkFlags stageFlags; const VkSampler *pImmutableSamplers; } VkDescriptorSetLayoutBinding;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t bindingCount; const VkDescriptorSetLayoutBinding *pBindings; } VkDescriptorSetLayoutCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t setLayoutCount; const VkDescriptorSetLayout *pSetLayouts;
                 uint32_t pushConstantRangeCount; const void *pPushConstantRanges; } VkPipelineLayoutCreateInfo;
typedef struct { int32_t type; uint32_t descriptorCount; } VkDescriptorPoolSize;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t maxSets, poolSizeCount; const VkDescriptorPoolSize *pPoolSizes; } VkDescriptorPoolCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkDescriptorPool descriptorPool; uint32_t descriptorSetCount; const VkDescriptorSetLayout *pSetLayouts; } VkDescriptorSetAllocateInfo;
typedef struct { int32_t r, g, b, a; } VkComponentMapping;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; VkImage image; int32_t viewType, format; VkComponentMapping components;
                 VkImageSubresourceRange subresourceRange; } VkImageViewCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; int32_t stage; VkShaderModule module; const char *pName;
                 const void *pSpecializationInfo; } VkPipelineShaderStageCreateInfo;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; VkPipelineShaderStageCreateInfo stage; VkPipelineLayout layout;
                 VkPipeline basePipelineHandle; int32_t basePipelineIndex; } VkComputePipelineCreateInfo;
typedef struct { VkSampler sampler; VkImageView imageView; int32_t imageLayout; } VkDescriptorImageInfo;
typedef struct { VkBuffer buffer; VkDeviceSize offset, range; } VkDescriptorBufferInfo;
typedef struct { int32_t sType; const void *pNext; VkDescriptorSet dstSet; uint32_t dstBinding, dstArrayElement, descriptorCount;
                 int32_t descriptorType; const VkDescriptorImageInfo *pImageInfo; const VkDescriptorBufferInfo *pBufferInfo;
                 const void *pTexelBufferView; } VkWriteDescriptorSet;
typedef struct { uint32_t dstBinding, dstArrayElement, descriptorCount; int32_t descriptorType; size_t offset, stride; } VkDescriptorUpdateTemplateEntry;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; uint32_t descriptorUpdateEntryCount;
                 const VkDescriptorUpdateTemplateEntry *pDescriptorUpdateEntries; int32_t templateType;
                 VkDescriptorSetLayout descriptorSetLayout; int32_t pipelineBindPoint; VkPipelineLayout pipelineLayout; uint32_t set; } VkDescriptorUpdateTemplateCreateInfo;

/* pipeline creation feedback (Vulkan 1.3) */
typedef struct { VkFlags flags; uint64_t duration; } VkPipelineCreationFeedback;
typedef struct { int32_t sType; const void *pNext; VkPipelineCreationFeedback *pPipelineCreationFeedback;
                 uint32_t pipelineStageCreationFeedbackCount; VkPipelineCreationFeedback *pPipelineStageCreationFeedbacks; } VkPipelineCreationFeedbackCreateInfo;

/* device memory report */
typedef struct { int32_t sType; void *pNext; VkBool32 deviceMemoryReport; } VkPhysicalDeviceDeviceMemoryReportFeaturesEXT;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; int32_t type; uint64_t memoryObjectId; VkDeviceSize size;
                 int32_t objectType; uint64_t objectHandle; uint32_t heapIndex; } VkDeviceMemoryReportCallbackDataEXT;
typedef void(WINAPI *PFN_vkDeviceMemoryReportCallbackEXT)(const VkDeviceMemoryReportCallbackDataEXT *, void *);
typedef struct { int32_t sType; const void *pNext; VkFlags flags; PFN_vkDeviceMemoryReportCallbackEXT pfnUserCallback;
                 void *pUserData; } VkDeviceDeviceMemoryReportCreateInfoEXT;

/* debug utils / report */
typedef struct { int32_t sType; const void *pNext; int32_t objectType; uint64_t objectHandle; const char *pObjectName; } VkDebugUtilsObjectNameInfoEXT;
typedef struct { int32_t sType; const void *pNext; VkFlags flags; const char *pMessageIdName; int32_t messageIdNumber;
                 const char *pMessage; uint32_t queueLabelCount; const void *pQueueLabels; uint32_t cmdBufLabelCount;
                 const void *pCmdBufLabels; uint32_t objectCount; const VkDebugUtilsObjectNameInfoEXT *pObjects; } VkDebugUtilsMessengerCallbackDataEXT;
typedef VkBool32(WINAPI *PFN_vkDebugUtilsMessengerCallbackEXT)(uint32_t, uint32_t, const VkDebugUtilsMessengerCallbackDataEXT *, void *);
typedef struct { int32_t sType; const void *pNext; VkFlags flags, messageSeverity, messageType;
                 PFN_vkDebugUtilsMessengerCallbackEXT pfnUserCallback; void *pUserData; } VkDebugUtilsMessengerCreateInfoEXT;
typedef VkBool32(WINAPI *PFN_vkDebugReportCallbackEXT)(VkFlags, int32_t, uint64_t, size_t, int32_t, const char *, const char *, void *);
typedef struct { int32_t sType; const void *pNext; VkFlags flags; PFN_vkDebugReportCallbackEXT pfnCallback; void *pUserData; } VkDebugReportCallbackCreateInfoEXT;

#define WINVK WINAPI /* VKAPI_CALL on Windows */
#define FN(ret, name, args) static ret(WINVK *name) args
typedef PFN_vkVoidFunction(WINVK *PFN_gipa)(VkInstance, const char *);
FN(VkResult, vkEnumerateInstanceExtensionProperties, (const char *, uint32_t *, void *));
FN(VkResult, vkEnumerateDeviceExtensionProperties, (VkPhysicalDevice, const char *, uint32_t *, void *));
FN(VkResult, vkCreateInstance, (const VkInstanceCreateInfo *, const VkAllocationCallbacks *, VkInstance *));
FN(void, vkDestroyInstance, (VkInstance, const VkAllocationCallbacks *));
FN(VkResult, vkEnumeratePhysicalDevices, (VkInstance, uint32_t *, VkPhysicalDevice *));
FN(void, vkGetPhysicalDeviceProperties, (VkPhysicalDevice, void *));
FN(void, vkGetPhysicalDeviceProperties2, (VkPhysicalDevice, VkPhysicalDeviceProperties2 *));
FN(void, vkGetPhysicalDeviceFeatures2, (VkPhysicalDevice, VkPhysicalDeviceFeatures2 *));
FN(void, vkGetPhysicalDeviceQueueFamilyProperties, (VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *));
FN(void, vkGetPhysicalDeviceMemoryProperties, (VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *));
FN(void, vkGetPhysicalDeviceMemoryProperties2, (VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2 *));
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
FN(void, vkGetBufferMemoryRequirements2, (VkDevice, const VkBufferMemoryRequirementsInfo2 *, VkMemoryRequirements2 *));
FN(VkResult, vkAllocateMemory, (VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *));
FN(void, vkFreeMemory, (VkDevice, VkDeviceMemory, const VkAllocationCallbacks *));
FN(VkResult, vkBindImageMemory, (VkDevice, VkImage, VkDeviceMemory, VkDeviceSize));
FN(VkResult, vkBindBufferMemory, (VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize));
FN(VkResult, vkMapMemory, (VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **));
FN(void, vkUnmapMemory, (VkDevice, VkDeviceMemory));
FN(VkResult, vkCreateCommandPool, (VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *));
FN(void, vkDestroyCommandPool, (VkDevice, VkCommandPool, const VkAllocationCallbacks *));
FN(VkResult, vkAllocateCommandBuffers, (VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *));
FN(VkResult, vkBeginCommandBuffer, (VkCommandBuffer, const VkCommandBufferBeginInfo *));
FN(VkResult, vkEndCommandBuffer, (VkCommandBuffer));
FN(VkResult, vkResetCommandBuffer, (VkCommandBuffer, VkFlags));
FN(void, vkCmdPipelineBarrier, (VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *));
FN(void, vkCmdCopyImageToBuffer, (VkCommandBuffer, VkImage, int32_t, VkBuffer, uint32_t, const VkBufferImageCopy *));
FN(VkResult, vkQueueSubmit, (VkQueue, uint32_t, const VkSubmitInfo *, VkFence));
FN(VkResult, vkCreateFence, (VkDevice, const VkSimpleCreateInfo *, const VkAllocationCallbacks *, VkFence *));
FN(void, vkDestroyFence, (VkDevice, VkFence, const VkAllocationCallbacks *));
FN(VkResult, vkWaitForFences, (VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t));
FN(VkResult, vkResetFences, (VkDevice, uint32_t, const VkFence *));
FN(VkResult, vkCreateSemaphore, (VkDevice, const VkSimpleCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *));
FN(void, vkDestroySemaphore, (VkDevice, VkSemaphore, const VkAllocationCallbacks *));
FN(VkResult, vkGetSemaphoreCounterValue, (VkDevice, VkSemaphore, uint64_t *));
FN(VkResult, vkSignalSemaphore, (VkDevice, const VkSemaphoreSignalInfo *));
FN(VkResult, vkWaitSemaphores, (VkDevice, const VkSemaphoreWaitInfo *, uint64_t));
FN(VkResult, vkDeviceWaitIdle, (VkDevice));
FN(VkResult, vkCreateShaderModule, (VkDevice, const VkShaderModuleCreateInfo *, const VkAllocationCallbacks *, VkShaderModule *));
FN(void, vkDestroyShaderModule, (VkDevice, VkShaderModule, const VkAllocationCallbacks *));
FN(VkResult, vkCreateDescriptorSetLayout, (VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *));
FN(void, vkDestroyDescriptorSetLayout, (VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks *));
FN(VkResult, vkCreatePipelineLayout, (VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *, VkPipelineLayout *));
FN(void, vkDestroyPipelineLayout, (VkDevice, VkPipelineLayout, const VkAllocationCallbacks *));
FN(VkResult, vkCreateDescriptorPool, (VkDevice, const VkDescriptorPoolCreateInfo *, const VkAllocationCallbacks *, VkDescriptorPool *));
FN(void, vkDestroyDescriptorPool, (VkDevice, VkDescriptorPool, const VkAllocationCallbacks *));
FN(VkResult, vkAllocateDescriptorSets, (VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *));
FN(void, vkUpdateDescriptorSets, (VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *));
FN(VkResult, vkCreateImageView, (VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *));
FN(void, vkDestroyImageView, (VkDevice, VkImageView, const VkAllocationCallbacks *));
FN(VkResult, vkCreateComputePipelines, (VkDevice, uint64_t, uint32_t, const VkComputePipelineCreateInfo *, const VkAllocationCallbacks *, VkPipeline *));
FN(void, vkDestroyPipeline, (VkDevice, VkPipeline, const VkAllocationCallbacks *));
FN(void, vkCmdBindPipeline, (VkCommandBuffer, int32_t, VkPipeline));
FN(void, vkCmdBindDescriptorSets, (VkCommandBuffer, int32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *));
FN(void, vkCmdDispatch, (VkCommandBuffer, uint32_t, uint32_t, uint32_t));
FN(VkResult, vkCreateDescriptorUpdateTemplate, (VkDevice, const VkDescriptorUpdateTemplateCreateInfo *, const VkAllocationCallbacks *, VkDescriptorUpdateTemplate *));
FN(void, vkDestroyDescriptorUpdateTemplate, (VkDevice, VkDescriptorUpdateTemplate, const VkAllocationCallbacks *));
FN(void, vkUpdateDescriptorSetWithTemplate, (VkDevice, VkDescriptorSet, VkDescriptorUpdateTemplate, const void *));
FN(VkResult, vkCreateDebugUtilsMessengerEXT, (VkInstance, const VkDebugUtilsMessengerCreateInfoEXT *, const VkAllocationCallbacks *, VkDebugUtilsMessengerEXT *));
FN(void, vkDestroyDebugUtilsMessengerEXT, (VkInstance, VkDebugUtilsMessengerEXT, const VkAllocationCallbacks *));
FN(void, vkSubmitDebugUtilsMessageEXT, (VkInstance, uint32_t, uint32_t, const VkDebugUtilsMessengerCallbackDataEXT *));
FN(VkResult, vkSetDebugUtilsObjectNameEXT, (VkDevice, const VkDebugUtilsObjectNameInfoEXT *));
FN(VkResult, vkCreateDebugReportCallbackEXT, (VkInstance, const VkDebugReportCallbackCreateInfoEXT *, const VkAllocationCallbacks *, VkDebugReportCallbackEXT *));
FN(void, vkDestroyDebugReportCallbackEXT, (VkInstance, VkDebugReportCallbackEXT, const VkAllocationCallbacks *));
FN(void, vkDebugReportMessageEXT, (VkInstance, VkFlags, int32_t, uint64_t, size_t, int32_t, const char *, const char *));

/* ------------------------------------------------------------------ allocation callbacks the host calls (x86) */
#define ALLOC_USER ((void *)0x1234)
static volatile LONG alloc_calls, alloc_live, alloc_bad_user, alloc_misaligned;
struct ahdr { void *orig; size_t size; };
static void *a_alloc(void *u, size_t n, size_t al, int scope)
{
    (void)scope;
    InterlockedIncrement(&alloc_calls);
    if (u != ALLOC_USER)
        InterlockedIncrement(&alloc_bad_user);
    if (al < 16)
        al = 16;
    char *raw = malloc(n + al + sizeof(struct ahdr));
    if (!raw)
        return NULL;
    char *p = (char *)(((uintptr_t)raw + sizeof(struct ahdr) + al - 1) & ~(uintptr_t)(al - 1));
    ((struct ahdr *)p)[-1].orig = raw;
    ((struct ahdr *)p)[-1].size = n;
    InterlockedIncrement(&alloc_live);
    return p;
}
static void a_free_ptr(void *p)
{
    if (!p)
        return;
    free(((struct ahdr *)p)[-1].orig);
    InterlockedDecrement(&alloc_live);
}
static void *WINAPI a_alloc_stdcall(void *u, size_t n, size_t al, int scope) { return a_alloc(u, n, al, scope); }
static void *WINAPI a_realloc(void *u, void *p, size_t n, size_t al, int scope)
{
    InterlockedIncrement(&alloc_calls);
    if (u != ALLOC_USER)
        InterlockedIncrement(&alloc_bad_user);
    if (!n) {
        a_free_ptr(p);
        return NULL;
    }
    void *q = a_alloc(u, n, al, scope);
    InterlockedDecrement(&alloc_calls);
    if (q && p) {
        size_t old = ((struct ahdr *)p)[-1].size;
        memcpy(q, p, old < n ? old : n);
        a_free_ptr(p);
    }
    return q;
}
static void WINAPI a_free(void *u, void *p)
{
    InterlockedIncrement(&alloc_calls);
    if (u != ALLOC_USER)
        InterlockedIncrement(&alloc_bad_user);
    a_free_ptr(p);
}
static const VkAllocationCallbacks ALLOC = {ALLOC_USER, a_alloc_stdcall, a_realloc, a_free, NULL, NULL};

/* ------------------------------------------------------------------ debug callbacks (x86) */
#define CB_USER ((void *)0xc0ffee)
static volatile LONG util_calls, util_bad;
static char util_msg[64], util_id[64], util_obj_name[64];
static uint64_t util_handle;
static uint32_t util_severity, util_types, util_object_count;
static int32_t util_id_number;
static VkBool32 WINAPI util_cb(uint32_t severity, uint32_t types, const VkDebugUtilsMessengerCallbackDataEXT *d, void *user)
{
    if (user != CB_USER || !d || d->sType != 1000128003)
        util_bad++;
    if (d && d->pMessageIdName && !strcmp(d->pMessageIdName, "probe-id")) {
        util_calls++;
        util_severity = severity;
        util_types = types;
        util_id_number = d->messageIdNumber;
        snprintf(util_msg, sizeof util_msg, "%s", d->pMessage ? d->pMessage : "(null)");
        snprintf(util_id, sizeof util_id, "%s", d->pMessageIdName);
        util_object_count = d->objectCount;
        for (uint32_t i = 0; i < d->objectCount; i++)
            if (d->pObjects[i].objectHandle == 0x1122334455667788ull) {
                util_handle = d->pObjects[i].objectHandle;
                snprintf(util_obj_name, sizeof util_obj_name, "%s", d->pObjects[i].pObjectName ? d->pObjects[i].pObjectName : "(null)");
            }
    }
    return 0;
}
static volatile LONG report_calls, report_bad;
static uint64_t report_object;
static uint32_t report_flags;
static int32_t report_type, report_code;
static size_t report_location;
static char report_prefix[32], report_msg[64];
static VkBool32 WINAPI report_cb(VkFlags flags, int32_t type, uint64_t object, size_t location, int32_t code, const char *prefix,
                                 const char *msg, void *user)
{
    if (user != CB_USER)
        report_bad++;
    if (msg && !strcmp(msg, "report message")) {
        report_calls++;
        report_flags = flags;
        report_type = type;
        report_object = object;
        report_location = location;
        report_code = code;
        snprintf(report_prefix, sizeof report_prefix, "%s", prefix ? prefix : "(null)");
        snprintf(report_msg, sizeof report_msg, "%s", msg);
    }
    return 0;
}

static volatile LONG mem_events, mem_bad;
static uint32_t mem_alloc_type = 99, mem_free_type = 99, mem_object_type, mem_heap, mem_flags;
static uint64_t mem_alloc_size, mem_alloc_id, mem_free_id, mem_handle;
static void WINAPI mem_report_cb(const VkDeviceMemoryReportCallbackDataEXT *d, void *user)
{
    if (user != CB_USER || !d || d->sType != 1000284002) {
        mem_bad++;
        return;
    }
    mem_events++;
    if (d->type == 0 && d->size >= 0x100000 && !mem_alloc_size) { /* the program's allocation: the driver reports its own too */
        mem_alloc_type = (uint32_t)d->type;
        mem_alloc_size = d->size;
        mem_alloc_id = d->memoryObjectId;
        mem_object_type = (uint32_t)d->objectType;
        mem_heap = d->heapIndex;
        mem_flags = d->flags;
        mem_handle = d->objectHandle;
    }
    if (d->type == 1 && d->memoryObjectId == mem_alloc_id) {
        mem_free_type = (uint32_t)d->type;
        mem_free_id = d->memoryObjectId;
    }
}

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
static PFN_gipa gipa;

#define LOADI(name) (*(PFN_vkVoidFunction *)&name = gipa(inst, #name))
#define LOADD(name) (*(PFN_vkVoidFunction *)&name = vkGetDeviceProcAddr(dev, #name))

static int has_ext(const char *list, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(list + i * 260, name)) /* VkExtensionProperties: char[256] + uint32_t */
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

static int make_memory(VkBuffer buf, VkImage img, VkFlags want, VkDeviceMemory *mem)
{
    VkMemoryRequirements mr;
    if (buf)
        vkGetBufferMemoryRequirements(dev, buf, &mr);
    else
        vkGetImageMemoryRequirements(dev, img, &mr);
    int t = mem_type(mr.memoryTypeBits, want);
    if (t < 0)
        return 0;
    VkMemoryAllocateInfo mai = {5, NULL, mr.size, (uint32_t)t};
    if (vkAllocateMemory(dev, &mai, &ALLOC, mem))
        return 0;
    return (buf ? vkBindBufferMemory(dev, buf, *mem, 0) : vkBindImageMemory(dev, img, *mem, 0)) == 0;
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

/* a SPIR-V compute shader (glslangValidator -V): writes vec4(gl_GlobalInvocationID.xy / 16, v.x / 255, 1) to the
 * storage image at binding 0, v being the first uvec4 of the storage buffer at binding 1
 *   #version 450
 *   layout(local_size_x = 8, local_size_y = 8) in;
 *   layout(rgba8, binding = 0) writeonly uniform image2D img;
 *   layout(std430, binding = 1) readonly buffer In { uvec4 v; } inp;
 *   void main() { ivec2 p = ivec2(gl_GlobalInvocationID.xy);
 *                 imageStore(img, p, vec4(vec2(p) / 16.0, float(inp.v.x) / 255.0, 1.0)); } */
static const uint32_t fill_spv[] = {
#include "vulkan_conv_fill.inc"
};

/* the data a descriptor update template reads: the program's layout (VkDescriptorImageInfo is 24 bytes on
 * x86 and 20 in the host's layout; the entries' offsets and strides are the program's) */
struct tmpl_data {
    VkDescriptorImageInfo img;
    VkDescriptorBufferInfo buf;
};

#define W16 16
static int check_pixels(const uint8_t *px, unsigned blue, const char *what)
{
    int ok = 1;
    for (int y = 0; y < W16; y++)
        for (int x = 0; x < W16; x++) {
            const uint8_t *p = px + (y * W16 + x) * 4;
            int er = x * 255 / 16, eg = y * 255 / 16;
            if (abs(p[0] - er) > 2 || abs(p[1] - eg) > 2 || abs((int)p[2] - (int)blue) > 1 || p[3] != 255)
                ok = 0;
        }
    CHECK(ok, "%s: 16x16 image written by the shader (pixel (8,4) = %02x%02x%02x%02x)", what, px[(4 * W16 + 8) * 4],
          px[(4 * W16 + 8) * 4 + 1], px[(4 * W16 + 8) * 4 + 2], px[(4 * W16 + 8) * 4 + 3]);
    return ok;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    gipa = vk ? (PFN_gipa)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr") : NULL;
    CHECK(gipa != NULL, "vulkan-1.dll and vkGetInstanceProcAddr");
    if (!gipa) {
        printf("vulkan_conv_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    LOADI(vkEnumerateInstanceExtensionProperties);
    LOADI(vkCreateInstance);
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    char *extbuf = calloc(n + 1, 260);
    vkEnumerateInstanceExtensionProperties(NULL, &n, extbuf);
    int have_utils = has_ext(extbuf, n, "VK_EXT_debug_utils"), have_report = has_ext(extbuf, n, "VK_EXT_debug_report");
    if (IS_X86)
        CHECK(have_utils && have_report, "VK_EXT_debug_utils and VK_EXT_debug_report offered on x86");
    else
        CHECK(!have_utils && !have_report, "callback extensions hidden on x86-64");

    /* instance: a messenger in the pNext chain sees the instance's own messages (x86) */
    const char *iexts[2];
    uint32_t niext = 0;
    if (have_utils)
        iexts[niext++] = "VK_EXT_debug_utils";
    if (have_report)
        iexts[niext++] = "VK_EXT_debug_report";
    VkDebugUtilsMessengerCreateInfoEXT chain_messenger = {1000128004, NULL, 0, 0x1111, 7, util_cb, CB_USER};
    VkApplicationInfo app = {0, NULL, "vulkan_conv_probe", 1, "anywin", 1, (1u << 22) | (3u << 12)};
    VkInstanceCreateInfo ici = {1, have_utils ? &chain_messenger : NULL, 0, &app, 0, NULL, niext, iexts};
    VkResult r = vkCreateInstance(&ici, &ALLOC, &inst);
    CHECK(r == 0, "vkCreateInstance (API 1.3, allocation callbacks%s) -> %d", have_utils ? ", messenger in pNext" : "", r);
    if (r) {
        printf("vulkan_conv_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    LOADI(vkDestroyInstance); LOADI(vkEnumeratePhysicalDevices); LOADI(vkGetPhysicalDeviceProperties);
    LOADI(vkGetPhysicalDeviceProperties2); LOADI(vkGetPhysicalDeviceFeatures2);
    LOADI(vkGetPhysicalDeviceQueueFamilyProperties); LOADI(vkGetPhysicalDeviceMemoryProperties);
    LOADI(vkGetPhysicalDeviceMemoryProperties2); LOADI(vkCreateDevice); LOADI(vkGetDeviceProcAddr);
    LOADI(vkEnumerateDeviceExtensionProperties);
    if (have_utils) {
        LOADI(vkCreateDebugUtilsMessengerEXT); LOADI(vkDestroyDebugUtilsMessengerEXT); LOADI(vkSubmitDebugUtilsMessageEXT);
    }
    if (have_report) {
        LOADI(vkCreateDebugReportCallbackEXT); LOADI(vkDestroyDebugReportCallbackEXT); LOADI(vkDebugReportMessageEXT);
    }
    VkPhysicalDevice pds[16];
    n = 16;
    r = vkEnumeratePhysicalDevices(inst, &n, pds);
    CHECK(r >= 0 && n > 0, "physical devices: %u", n);
    if (r < 0 || !n) {
        printf("vulkan_conv_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    pd = pds[0];

    /* ----- memory properties: VkMemoryHeap holds a VkDeviceSize */
    vkGetPhysicalDeviceMemoryProperties(pd, &memprops);
    int mem_ok = memprops.memoryTypeCount > 0 && memprops.memoryTypeCount <= 32 && memprops.memoryHeapCount > 0 &&
                 memprops.memoryHeapCount <= 16;
    for (uint32_t i = 0; mem_ok && i < memprops.memoryTypeCount; i++)
        mem_ok &= memprops.memoryTypes[i].heapIndex < memprops.memoryHeapCount;
    for (uint32_t i = 0; mem_ok && i < memprops.memoryHeapCount; i++)
        mem_ok &= memprops.memoryHeaps[i].size >= (1u << 20) && memprops.memoryHeaps[i].flags <= 7;
    CHECK(mem_ok, "memory properties: %u types, %u heaps, heap 0 is %llu MB", memprops.memoryTypeCount,
          memprops.memoryHeapCount, (unsigned long long)(memprops.memoryHeaps[0].size >> 20));
    VkPhysicalDeviceMemoryProperties2 mp2;
    memset(&mp2, 0xaa, sizeof mp2);
    mp2.sType = 1000059006;
    mp2.pNext = NULL;
    vkGetPhysicalDeviceMemoryProperties2(pd, &mp2);
    int same = mp2.memoryProperties.memoryTypeCount == memprops.memoryTypeCount &&
               mp2.memoryProperties.memoryHeapCount == memprops.memoryHeapCount;
    for (uint32_t i = 0; same && i < memprops.memoryTypeCount; i++)
        same &= mp2.memoryProperties.memoryTypes[i].propertyFlags == memprops.memoryTypes[i].propertyFlags &&
                mp2.memoryProperties.memoryTypes[i].heapIndex == memprops.memoryTypes[i].heapIndex;
    for (uint32_t i = 0; same && i < memprops.memoryHeapCount; i++)
        same &= mp2.memoryProperties.memoryHeaps[i].size == memprops.memoryHeaps[i].size &&
                mp2.memoryProperties.memoryHeaps[i].flags == memprops.memoryHeaps[i].flags;
    CHECK(same, "vkGetPhysicalDeviceMemoryProperties2 agrees with vkGetPhysicalDeviceMemoryProperties");

    /* ----- properties through a pNext chain of output structures */
    unsigned char props1[1024];
    memset(props1, 0, sizeof props1);
    vkGetPhysicalDeviceProperties(pd, props1);
    uint32_t api = *(uint32_t *)props1;
    VkPhysicalDeviceIDProperties idp;
    VkPhysicalDeviceMaintenance3Properties m3p;
    VkPhysicalDeviceVulkan11Properties v11p;
    memset(&idp, 0xaa, sizeof idp);
    memset(&m3p, 0xaa, sizeof m3p);
    memset(&v11p, 0xaa, sizeof v11p);
    idp.sType = 1000071004;
    idp.pNext = &m3p;
    m3p.sType = 1000168000;
    m3p.pNext = (api >= (1u << 22 | 2u << 12)) ? (void *)&v11p : NULL;
    v11p.sType = 50;
    v11p.pNext = NULL;
    VkPhysicalDeviceProperties2 p2;
    memset(&p2, 0xaa, sizeof p2);
    p2.sType = 1000059001;
    p2.pNext = &idp;
    vkGetPhysicalDeviceProperties2(pd, &p2);
    CHECK(*(uint32_t *)p2.properties == api && !strcmp((char *)p2.properties + 20, (char *)props1 + 20),
          "properties2.properties: API version and device name \"%s\"", (char *)p2.properties + 20);
    CHECK(p2.pNext == &idp && idp.pNext == &m3p, "pNext pointers of the program's chain are untouched");
    CHECK(m3p.maxMemoryAllocationSize >= (1u << 20) && m3p.maxMemoryAllocationSize != 0xaaaaaaaaaaaaaaaaull &&
              m3p.maxPerSetDescriptors > 0,
          "VkPhysicalDeviceMaintenance3Properties: maxMemoryAllocationSize %llu (a 64-bit member), maxPerSetDescriptors %u",
          (unsigned long long)m3p.maxMemoryAllocationSize, m3p.maxPerSetDescriptors);
    if (m3p.pNext) {
        CHECK(v11p.maxMemoryAllocationSize == m3p.maxMemoryAllocationSize && v11p.maxPerSetDescriptors_ == m3p.maxPerSetDescriptors &&
                  !memcmp(v11p.deviceUUID, idp.deviceUUID, 16) && v11p.deviceLUIDValid == idp.deviceLUIDValid &&
                  v11p.subgroupSize > 0 && v11p.subgroupSize <= 128,
              "VkPhysicalDeviceVulkan11Properties agrees with the Maintenance3 and ID structures (subgroup size %u)",
              v11p.subgroupSize);
    } else
        printf("skip VkPhysicalDeviceVulkan11Properties (the driver is below Vulkan 1.2)\n");

    /* ----- features through a pNext chain, and into vkCreateDevice */
    VkPhysicalDeviceTimelineSemaphoreFeatures tsf;
    memset(&tsf, 0xaa, sizeof tsf);
    tsf.sType = 1000207000;
    tsf.pNext = NULL;
    VkPhysicalDeviceFeatures2 f2;
    memset(&f2, 0xaa, sizeof f2);
    f2.sType = 1000059000;
    f2.pNext = &tsf;
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    int timeline = tsf.timelineSemaphore == 1;
    CHECK(tsf.timelineSemaphore <= 1 && f2.features[0] <= 1, "features2: timelineSemaphore %u", tsf.timelineSemaphore);

    VkQueueFamilyProperties qf[16];
    n = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qf);
    qfam = ~0u;
    for (uint32_t i = 0; i < n && qfam == ~0u; i++)
        if (qf[i].queueFlags & 6) /* compute or graphics: both transfer */
            qfam = i;
    CHECK(qfam != ~0u, "compute-capable queue family %u", qfam);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {2, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceTimelineSemaphoreFeatures enable = {1000207000, NULL, 1};
    VkDeviceCreateInfo dci = {3, timeline ? &enable : NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    r = vkCreateDevice(pd, &dci, &ALLOC, &dev);
    CHECK(r == 0, "vkCreateDevice with a features chain -> %d", r);
    if (r) {
        printf("vulkan_conv_probe: %d checks, %d failures\n", checks, failures);
        return 1;
    }
    LOADD(vkDestroyDevice); LOADD(vkGetDeviceQueue); LOADD(vkCreateImage); LOADD(vkDestroyImage);
    LOADD(vkCreateBuffer); LOADD(vkDestroyBuffer); LOADD(vkGetImageMemoryRequirements);
    LOADD(vkGetBufferMemoryRequirements); LOADD(vkGetBufferMemoryRequirements2); LOADD(vkAllocateMemory);
    LOADD(vkFreeMemory); LOADD(vkBindImageMemory); LOADD(vkBindBufferMemory); LOADD(vkMapMemory);
    LOADD(vkUnmapMemory); LOADD(vkCreateCommandPool); LOADD(vkDestroyCommandPool); LOADD(vkAllocateCommandBuffers);
    LOADD(vkBeginCommandBuffer); LOADD(vkEndCommandBuffer); LOADD(vkResetCommandBuffer); LOADD(vkCmdPipelineBarrier);
    LOADD(vkCmdCopyImageToBuffer); LOADD(vkQueueSubmit); LOADD(vkCreateFence); LOADD(vkDestroyFence);
    LOADD(vkWaitForFences); LOADD(vkResetFences); LOADD(vkCreateSemaphore); LOADD(vkDestroySemaphore);
    LOADD(vkGetSemaphoreCounterValue); LOADD(vkSignalSemaphore); LOADD(vkWaitSemaphores); LOADD(vkDeviceWaitIdle);
    LOADD(vkCreateShaderModule); LOADD(vkDestroyShaderModule); LOADD(vkCreateDescriptorSetLayout);
    LOADD(vkDestroyDescriptorSetLayout); LOADD(vkCreatePipelineLayout); LOADD(vkDestroyPipelineLayout);
    LOADD(vkCreateDescriptorPool); LOADD(vkDestroyDescriptorPool); LOADD(vkAllocateDescriptorSets);
    LOADD(vkUpdateDescriptorSets); LOADD(vkCreateImageView); LOADD(vkDestroyImageView);
    LOADD(vkCreateComputePipelines); LOADD(vkDestroyPipeline); LOADD(vkCmdBindPipeline);
    LOADD(vkCmdBindDescriptorSets); LOADD(vkCmdDispatch); LOADD(vkCreateDescriptorUpdateTemplate);
    LOADD(vkDestroyDescriptorUpdateTemplate); LOADD(vkUpdateDescriptorSetWithTemplate);
    if (have_utils)
        LOADD(vkSetDebugUtilsObjectNameEXT);
    CHECK(vkCreateDescriptorUpdateTemplate && vkUpdateDescriptorSetWithTemplate && vkGetBufferMemoryRequirements2,
          "Vulkan 1.1 device commands");
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo cpi = {39, NULL, 2, qfam};
    r = vkCreateCommandPool(dev, &cpi, &ALLOC, &pool);
    VkCommandBufferAllocateInfo cai = {40, NULL, pool, 0, 1};
    r |= vkAllocateCommandBuffers(dev, &cai, &cmd);
    VkSimpleCreateInfo fci = {8, NULL, 0};
    r |= vkCreateFence(dev, &fci, &ALLOC, &fence);
    CHECK(r == 0, "command pool, command buffer, fence");

    /* ----- buffer sizes and memory requirements (VkDeviceSize) */
    VkBuffer big;
    uint32_t qfs[2] = {qfam, qfam};
    VkBufferCreateInfo bci = {12, NULL, 0, (3u << 20) + 12, 0x20 | 2 | 1, 1 /* concurrent */, 2, qfs};
    r = vkCreateBuffer(dev, &bci, &ALLOC, &big);
    VkMemoryRequirements mr1;
    vkGetBufferMemoryRequirements(dev, big, &mr1);
    VkBufferMemoryRequirementsInfo2 bri = {1000146000, NULL, big};
    VkMemoryRequirements2 mr2;
    memset(&mr2, 0xaa, sizeof mr2);
    mr2.sType = 1000146003;
    mr2.pNext = NULL;
    vkGetBufferMemoryRequirements2(dev, &bri, &mr2);
    CHECK(r == 0 && mr1.size >= bci.size && mr1.size < bci.size + (1u << 20) && mr1.alignment && !(mr1.alignment & (mr1.alignment - 1)) &&
              mr1.memoryTypeBits != 0 && mr2.memoryRequirements.size == mr1.size &&
              mr2.memoryRequirements.alignment == mr1.alignment &&
              mr2.memoryRequirements.memoryTypeBits == mr1.memoryTypeBits,
          "buffer of %llu bytes (u64 size, concurrent sharing): requirements size %llu alignment %llu, also through "
          "VkMemoryRequirements2",
          (unsigned long long)bci.size, (unsigned long long)mr1.size, (unsigned long long)mr1.alignment);
    vkDestroyBuffer(dev, big, &ALLOC);

    /* ----- timeline semaphore: u64 initial value in a pNext structure, u64 counter values */
    if (timeline) {
        VkSemaphoreTypeCreateInfo sti = {1000207002, NULL, 1 /* timeline */, 5};
        VkSimpleCreateInfo sci = {9, &sti, 0};
        VkSemaphore ts;
        r = vkCreateSemaphore(dev, &sci, &ALLOC, &ts);
        uint64_t v = 0xdeadbeefdeadbeefull;
        r |= vkGetSemaphoreCounterValue(dev, ts, &v);
        CHECK(r == 0 && v == 5, "timeline semaphore created with initial value 5 -> counter %llu", (unsigned long long)v);
        VkSemaphoreSignalInfo sig = {1000207005, NULL, ts, 0x100000007ull};
        r = vkSignalSemaphore(dev, &sig);
        v = 0;
        vkGetSemaphoreCounterValue(dev, ts, &v);
        CHECK(r == 0 && v == 0x100000007ull, "vkSignalSemaphore with a value above 32 bits -> counter 0x%llx", (unsigned long long)v);
        uint64_t wait_value = 0x100000007ull;
        VkSemaphoreWaitInfo wi = {1000207004, NULL, 0, 1, &ts, &wait_value};
        CHECK(vkWaitSemaphores(dev, &wi, 1000000000ull) == 0, "vkWaitSemaphores (array of 64-bit values)");
        uint64_t signal_value = 0x200000009ull;
        VkTimelineSemaphoreSubmitInfo tsi = {1000207003, NULL, 0, NULL, 1, &signal_value};
        VkSubmitInfo si = {4, &tsi, 0, NULL, NULL, 0, NULL, 1, &ts};
        r = vkQueueSubmit(queue, 1, &si, 0);
        wait_value = signal_value;
        r |= vkWaitSemaphores(dev, &wi, 5000000000ull);
        v = 0;
        vkGetSemaphoreCounterValue(dev, ts, &v);
        CHECK(r == 0 && v == signal_value, "vkQueueSubmit signals the timeline semaphore (VkTimelineSemaphoreSubmitInfo) -> 0x%llx",
              (unsigned long long)v);
        vkDestroySemaphore(dev, ts, &ALLOC);
    } else
        printf("skip timeline semaphore (not supported by the driver)\n");

    /* ----- compute: the descriptors in the program's layout reach the shader */
    VkImage img;
    VkDeviceMemory imem, bmem, rmem;
    VkImageCreateInfo ii = {14, NULL, 0, 1, 37 /* R8G8B8A8_UNORM */, {W16, W16, 1}, 1, 1, 1, 0 /* optimal */,
                            8 | 1 /* storage | transfer src */, 0, 0, NULL, 0};
    r = vkCreateImage(dev, &ii, &ALLOC, &img);
    CHECK(r == 0 && make_memory(0, img, 0, &imem), "storage image");
    VkBuffer inbuf, rbuf;
    VkBufferCreateInfo b1 = {12, NULL, 0, 16, 0x20 /* storage buffer */, 0, 0, NULL};
    VkBufferCreateInfo b2 = {12, NULL, 0, W16 * W16 * 4, 2 /* transfer dst */, 0, 0, NULL};
    r = vkCreateBuffer(dev, &b1, &ALLOC, &inbuf);
    r |= vkCreateBuffer(dev, &b2, &ALLOC, &rbuf);
    CHECK(r == 0 && make_memory(inbuf, 0, 2 | 4, &bmem) && make_memory(rbuf, 0, 2 | 4, &rmem), "storage and read-back buffers");
    uint32_t *inmap = NULL;
    uint8_t *rmap = NULL;
    vkMapMemory(dev, bmem, 0, 16, 0, (void **)&inmap);
    vkMapMemory(dev, rmem, 0, W16 * W16 * 4, 0, (void **)&rmap);
    CHECK(inmap && rmap, "vkMapMemory (a 64-bit offset and size)");
    VkImageView view;
    VkImageViewCreateInfo vi = {15, NULL, 0, img, 1 /* 2D */, 37, {0, 0, 0, 0}, {1, 0, 1, 0, 1}};
    r = vkCreateImageView(dev, &vi, &ALLOC, &view);
    CHECK(r == 0, "vkCreateImageView (the image handle follows a 4-byte member)");

    VkShaderModule sm;
    VkShaderModuleCreateInfo smi = {16, NULL, 0, sizeof fill_spv, fill_spv};
    r = vkCreateShaderModule(dev, &smi, &ALLOC, &sm);
    VkDescriptorSetLayoutBinding binds[2] = {{0, 3 /* storage image */, 1, 0x20, NULL}, {1, 7 /* storage buffer */, 1, 0x20, NULL}};
    VkDescriptorSetLayoutCreateInfo dsli = {32, NULL, 0, 2, binds};
    VkDescriptorSetLayout dsl;
    r |= vkCreateDescriptorSetLayout(dev, &dsli, &ALLOC, &dsl);
    VkPipelineLayoutCreateInfo pli = {30, NULL, 0, 1, &dsl, 0, NULL};
    VkPipelineLayout pl;
    r |= vkCreatePipelineLayout(dev, &pli, &ALLOC, &pl);
    VkPipelineCreationFeedback fb_pipe, fb_stage;
    memset(&fb_pipe, 0xaa, sizeof fb_pipe);
    memset(&fb_stage, 0xaa, sizeof fb_stage);
    VkPipelineCreationFeedbackCreateInfo fbci = {1000192000, NULL, &fb_pipe, 1, &fb_stage};
    int feedback = api >= ((1u << 22) | (3u << 12));
    VkComputePipelineCreateInfo cpci = {29, feedback ? &fbci : NULL, 0, {18, NULL, 0, 0x20, sm, "main", NULL}, pl, 0, -1};
    VkPipeline pipe;
    r |= vkCreateComputePipelines(dev, 0, 1, &cpci, &ALLOC, &pipe);
    CHECK(r == 0 && pipe, "shader module, layouts and compute pipeline (VkComputePipelineCreateInfo embeds a stage)");
    if (feedback)
        CHECK(fb_pipe.flags != 0xaaaaaaaau && fb_pipe.duration != 0xaaaaaaaaaaaaaaaaull && fb_stage.flags != 0xaaaaaaaau &&
                  fb_stage.duration != 0xaaaaaaaaaaaaaaaaull,
              "pipeline creation feedback written back through the read-only create info: flags 0x%x duration %llu ns, stage "
              "flags 0x%x",
              fb_pipe.flags, (unsigned long long)fb_pipe.duration, fb_stage.flags);
    else
        printf("skip pipeline creation feedback (the driver is below Vulkan 1.3)\n");
    VkDescriptorPoolSize ps[2] = {{3, 2}, {7, 2}};
    VkDescriptorPoolCreateInfo dpi = {33, NULL, 0, 2, 2, ps};
    VkDescriptorPool dp;
    r = vkCreateDescriptorPool(dev, &dpi, &ALLOC, &dp);
    VkDescriptorSet sets[2], lay2[2] = {dsl, dsl};
    VkDescriptorSetAllocateInfo dsai = {34, NULL, dp, 2, lay2};
    r |= vkAllocateDescriptorSets(dev, &dsai, sets);
    CHECK(r == 0 && sets[0] && sets[1], "descriptor pool and two descriptor sets");

    /* set 0: vkUpdateDescriptorSets; the pointers a descriptor type does not read are invalid on purpose */
    VkDescriptorImageInfo dii = {0, view, 1 /* general */};
    VkDescriptorBufferInfo dbi = {inbuf, 0, 16};
    VkWriteDescriptorSet wr[2] = {
        {35, NULL, sets[0], 0, 0, 1, 3, &dii, (const VkDescriptorBufferInfo *)(uintptr_t)0x10, (const void *)(uintptr_t)0x20},
        {35, NULL, sets[0], 1, 0, 1, 7, (const VkDescriptorImageInfo *)(uintptr_t)0x30, &dbi, (const void *)(uintptr_t)0x40}};
    vkUpdateDescriptorSets(dev, 2, wr, 0, NULL);
    /* set 1: a template over data in the program's layout */
    VkDescriptorUpdateTemplateEntry ent[2] = {
        {0, 0, 1, 3, offsetof(struct tmpl_data, img), sizeof(VkDescriptorImageInfo)},
        {1, 0, 1, 7, offsetof(struct tmpl_data, buf), sizeof(VkDescriptorBufferInfo)}};
    VkDescriptorUpdateTemplateCreateInfo duti = {1000085000, NULL, 0, 2, ent, 0 /* descriptor set */, dsl, 0, pl, 0};
    VkDescriptorUpdateTemplate tmpl;
    r = vkCreateDescriptorUpdateTemplate(dev, &duti, &ALLOC, &tmpl);
    CHECK(r == 0 && tmpl, "vkCreateDescriptorUpdateTemplate");
    struct tmpl_data td = {{0, view, 1}, {inbuf, 0, 16}};
    vkUpdateDescriptorSetWithTemplate(dev, sets[1], tmpl, &td);

    static const char *const variant[2] = {"vkUpdateDescriptorSets", "descriptor update template"};
    static const uint32_t blue[2] = {200, 100};
    for (int v = 0; v < 2; v++) {
        inmap[0] = blue[v];
        memset(rmap, 0, W16 * W16 * 4);
        VkCommandBufferBeginInfo bi = {42, NULL, 1, NULL};
        vkResetCommandBuffer(cmd, 0);
        vkBeginCommandBuffer(cmd, &bi);
        VkImageMemoryBarrier b0 = {45, NULL, 0, 0x40, 0, 1, ~0u, ~0u, img, {1, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, 1, 0x800, 0, 0, NULL, 0, NULL, 1, &b0);
        vkCmdBindPipeline(cmd, 1, pipe);
        vkCmdBindDescriptorSets(cmd, 1, pl, 0, 1, &sets[v], 0, NULL);
        vkCmdDispatch(cmd, 2, 2, 1);
        VkImageMemoryBarrier b1 = {45, NULL, 0x40, 0x800, 1, 1, ~0u, ~0u, img, {1, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, 0x800, 0x1000, 0, 0, NULL, 0, NULL, 1, &b1);
        VkBufferImageCopy cp = {0, 0, 0, {1, 0, 0, 1}, {0, 0, 0}, {W16, W16, 1}};
        vkCmdCopyImageToBuffer(cmd, img, 1, rbuf, 1, &cp);
        r = vkEndCommandBuffer(cmd);
        CHECK(r == 0 && submit_wait(), "%s: dispatch finished", variant[v]);
        check_pixels(rmap, blue[v], variant[v]);
    }

    /* ----- debug utils / report callbacks and object names (x86: the host calls the program's stdcall functions) */
    if (have_utils) {
        VkDebugUtilsMessengerEXT msgr = 0;
        VkDebugUtilsMessengerCreateInfoEXT mci = {1000128004, NULL, 0, 0x1111, 7, util_cb, CB_USER};
        r = vkCreateDebugUtilsMessengerEXT(inst, &mci, &ALLOC, &msgr);
        CHECK(r == 0 && msgr, "vkCreateDebugUtilsMessengerEXT -> %d", r);
        VkDebugUtilsObjectNameInfoEXT obj = {1000128000, NULL, 1 /* instance */, 0x1122334455667788ull, "the-object"};
        VkDebugUtilsMessengerCallbackDataEXT data = {1000128003, NULL, 0, "probe-id", 77, "hello from the probe", 0, NULL, 0, NULL, 1, &obj};
        vkSubmitDebugUtilsMessageEXT(inst, 0x10 /* info */, 1 /* general */, &data);
        CHECK(util_calls >= 1 && util_bad == 0, "debug utils callback called (%ld times), user data and structure type intact",
              (long)util_calls);
        CHECK(util_severity == 0x10 && util_types == 1 && util_id_number == 77 && !strcmp(util_msg, "hello from the probe") &&
                  !strcmp(util_id, "probe-id"),
              "callback arguments: severity 0x%x, types %u, id %d, message \"%s\"", util_severity, util_types, util_id_number,
              util_msg);
        CHECK(util_object_count >= 1 && util_handle == 0x1122334455667788ull && !strcmp(util_obj_name, "the-object"),
              "callback data in the program's layout: %u object(s), a 64-bit handle 0x%llx named \"%s\"", util_object_count,
              (unsigned long long)util_handle, util_obj_name);
        LONG before = util_calls;
        vkDestroyDebugUtilsMessengerEXT(inst, msgr, &ALLOC);
        vkSubmitDebugUtilsMessageEXT(inst, 0x10, 1, &data); /* the messenger in the pNext chain only reports on create / destroy */
        CHECK(util_calls == before && util_bad == 0, "no callback after vkDestroyDebugUtilsMessengerEXT");
        if (vkSetDebugUtilsObjectNameEXT) {
            VkDebugUtilsObjectNameInfoEXT nm = {1000128000, NULL, 10 /* image */, img, "probe-image"};
            CHECK(vkSetDebugUtilsObjectNameEXT(dev, &nm) == 0, "vkSetDebugUtilsObjectNameEXT with a 64-bit image handle");
        }
    }
    if (have_report) {
        VkDebugReportCallbackEXT rcb = 0;
        VkDebugReportCallbackCreateInfoEXT rci = {1000011000, NULL, 0x1f, report_cb, CB_USER};
        r = vkCreateDebugReportCallbackEXT(inst, &rci, &ALLOC, &rcb);
        CHECK(r == 0 && rcb, "vkCreateDebugReportCallbackEXT -> %d", r);
        vkDebugReportMessageEXT(inst, 1 /* information */, 1 /* instance */, 0x1122334455667788ull, 42, 7, "pfx", "report message");
        CHECK(report_calls >= 1 && report_bad == 0 && report_flags == 1 && report_type == 1 &&
                  report_object == 0x1122334455667788ull && report_location == 42 && report_code == 7 &&
                  !strcmp(report_prefix, "pfx") && !strcmp(report_msg, "report message"),
              "debug report callback (%ld calls): flags %u, type %d, 64-bit object 0x%llx, location %u, code %d, prefix \"%s\"",
              (long)report_calls, report_flags, report_type, (unsigned long long)report_object, (unsigned)report_location,
              report_code, report_prefix);
        vkDestroyDebugReportCallbackEXT(inst, rcb, &ALLOC);
    }

    /* ----- device memory report: a second device with the callback in its pNext chain */
    if (IS_X86) {
        uint32_t ndext = 0;
        vkEnumerateDeviceExtensionProperties(pd, NULL, &ndext, NULL);
        char *dexts = calloc(ndext + 1, 260);
        vkEnumerateDeviceExtensionProperties(pd, NULL, &ndext, dexts);
        VkPhysicalDeviceDeviceMemoryReportFeaturesEXT mrf = {1000284000, NULL, 0};
        VkPhysicalDeviceFeatures2 mf2;
        memset(&mf2, 0, sizeof mf2);
        mf2.sType = 1000059000;
        mf2.pNext = &mrf;
        vkGetPhysicalDeviceFeatures2(pd, &mf2);
        if (has_ext(dexts, ndext, "VK_EXT_device_memory_report") && mrf.deviceMemoryReport) {
            const char *mext[] = {"VK_EXT_device_memory_report"};
            VkDeviceDeviceMemoryReportCreateInfoEXT mci = {1000284001, NULL, 0, mem_report_cb, CB_USER};
            VkPhysicalDeviceDeviceMemoryReportFeaturesEXT mren = {1000284000, &mci, 1};
            VkDeviceCreateInfo dci2 = {3, &mren, 0, 1, &qci, 0, NULL, 1, mext, NULL};
            VkDevice dev2 = NULL;
            r = vkCreateDevice(pd, &dci2, &ALLOC, &dev2);
            CHECK(r == 0 && dev2, "vkCreateDevice with VkDeviceDeviceMemoryReportCreateInfoEXT in the chain -> %d", r);
            if (r == 0) {
                int mt = mem_type(~0u, 0);
                VkMemoryAllocateInfo mai = {5, NULL, 0x100000, (uint32_t)(mt < 0 ? 0 : mt)};
                VkDeviceMemory m2 = 0;
                r = vkAllocateMemory(dev2, &mai, &ALLOC, &m2);
                vkFreeMemory(dev2, m2, &ALLOC);
                vkDeviceWaitIdle(dev2);
                CHECK(r == 0 && mem_events >= 2 && mem_bad == 0 && mem_alloc_type == 0 && mem_alloc_size >= 0x100000 &&
                          mem_alloc_id != 0 && mem_object_type == 8 && mem_free_type == 1 && mem_free_id == mem_alloc_id &&
                          mem_heap < memprops.memoryHeapCount,
                      "device memory report: allocate event (size %llu, object id 0x%llx, handle 0x%llx, heap %u) and free "
                      "event of the same object (%ld events)",
                      (unsigned long long)mem_alloc_size, (unsigned long long)mem_alloc_id, (unsigned long long)mem_handle,
                      mem_heap, (long)mem_events);
                vkDestroyDevice(dev2, &ALLOC);
            }
        } else
            printf("skip device memory report (the driver does not have VK_EXT_device_memory_report)\n");
        free(dexts);
    }

    /* ----- teardown, and the allocation callbacks */
    vkDeviceWaitIdle(dev);
    vkDestroyDescriptorUpdateTemplate(dev, tmpl, &ALLOC);
    vkDestroyDescriptorPool(dev, dp, &ALLOC);
    vkDestroyPipeline(dev, pipe, &ALLOC);
    vkDestroyPipelineLayout(dev, pl, &ALLOC);
    vkDestroyDescriptorSetLayout(dev, dsl, &ALLOC);
    vkDestroyShaderModule(dev, sm, &ALLOC);
    vkDestroyImageView(dev, view, &ALLOC);
    vkUnmapMemory(dev, bmem);
    vkUnmapMemory(dev, rmem);
    vkDestroyBuffer(dev, inbuf, &ALLOC);
    vkDestroyBuffer(dev, rbuf, &ALLOC);
    vkFreeMemory(dev, bmem, &ALLOC);
    vkFreeMemory(dev, rmem, &ALLOC);
    vkDestroyImage(dev, img, &ALLOC);
    vkFreeMemory(dev, imem, &ALLOC);
    vkDestroyFence(dev, fence, &ALLOC);
    vkDestroyCommandPool(dev, pool, &ALLOC);
    vkDestroyDevice(dev, &ALLOC);
    vkDestroyInstance(inst, &ALLOC);
    if (IS_X86) {
        CHECK(alloc_calls > 0 && alloc_bad_user == 0,
              "the host called the program's stdcall allocation callbacks (%ld calls) with its user data", (long)alloc_calls);
        CHECK(alloc_live == 0, "every block the host allocated through them was freed (%ld left)", (long)alloc_live);
    } else
        CHECK(alloc_calls == 0, "x86-64: the host never calls the program's allocation callbacks (%ld calls)", (long)alloc_calls);
    printf("vulkan_conv_probe: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
