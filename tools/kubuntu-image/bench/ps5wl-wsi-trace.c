#define _POSIX_C_SOURCE 200809L
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Diagnostic only: the benchmark launches one vkcube process with one device.
 * Never install this explicit layer or its environment setting in stock roots. */
static PFN_vkGetInstanceProcAddr next_instance;
static PFN_vkGetDeviceProcAddr next_device;
static VkInstance traced_instance;
static VkDevice traced_device;

static unsigned long long unix_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (unsigned long long)now.tv_sec * 1000000000ull + (unsigned long long)now.tv_nsec;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo *info,
                                                const VkAllocationCallbacks *allocator,
                                                VkInstance *instance)
{
    VkLayerInstanceCreateInfo *link = (VkLayerInstanceCreateInfo *)info->pNext;
    while (link && (link->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO ||
                    link->function != VK_LAYER_LINK_INFO))
        link = (VkLayerInstanceCreateInfo *)link->pNext;
    if (!link || !link->u.pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    next_instance = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)next_instance(NULL, "vkCreateInstance");
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult rc = create(info, allocator, instance);
    if (rc == VK_SUCCESS)
        traced_instance = *instance;
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physical,
                                              const VkDeviceCreateInfo *info,
                                              const VkAllocationCallbacks *allocator,
                                              VkDevice *device)
{
    VkLayerDeviceCreateInfo *link = (VkLayerDeviceCreateInfo *)info->pNext;
    while (link && (link->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO ||
                    link->function != VK_LAYER_LINK_INFO))
        link = (VkLayerDeviceCreateInfo *)link->pNext;
    if (!link || !link->u.pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    next_device = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(traced_instance, "vkCreateDevice");
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult rc = create(physical, info, allocator, device);
    if (rc == VK_SUCCESS)
        traced_device = *device;
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateSwapchainKHR(VkDevice device,
                                                   const VkSwapchainCreateInfoKHR *info,
                                                   const VkAllocationCallbacks *allocator,
                                                   VkSwapchainKHR *swapchain)
{
    PFN_vkCreateSwapchainKHR create = (PFN_vkCreateSwapchainKHR)next_device(device, "vkCreateSwapchainKHR");
    if (!create)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkCreateSwapchainKHR phase=begin images=%u width=%u height=%u\n",
            unix_ns(), info->minImageCount, info->imageExtent.width, info->imageExtent.height);
    VkResult rc = create(device, info, allocator, swapchain);
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkCreateSwapchainKHR phase=end rc=%d\n", unix_ns(), rc);
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vkAcquireNextImageKHR(VkDevice device,
                                                    VkSwapchainKHR swapchain, uint64_t timeout,
                                                    VkSemaphore semaphore, VkFence fence,
                                                    uint32_t *image)
{
    PFN_vkAcquireNextImageKHR acquire = (PFN_vkAcquireNextImageKHR)next_device(device, "vkAcquireNextImageKHR");
    if (!acquire)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkAcquireNextImageKHR phase=begin\n", unix_ns());
    VkResult rc = acquire(device, swapchain, timeout, semaphore, fence, image);
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkAcquireNextImageKHR phase=end rc=%d image=%u\n",
            unix_ns(), rc, rc == VK_SUCCESS || rc == VK_SUBOPTIMAL_KHR ? *image : UINT32_MAX);
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vkAcquireNextImage2KHR(VkDevice device,
                                                     const VkAcquireNextImageInfoKHR *info,
                                                     uint32_t *image)
{
    PFN_vkAcquireNextImage2KHR acquire = (PFN_vkAcquireNextImage2KHR)next_device(device, "vkAcquireNextImage2KHR");
    if (!acquire)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkAcquireNextImage2KHR phase=begin\n", unix_ns());
    VkResult rc = acquire(device, info, image);
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkAcquireNextImage2KHR phase=end rc=%d image=%u\n",
            unix_ns(), rc, rc == VK_SUCCESS || rc == VK_SUBOPTIMAL_KHR ? *image : UINT32_MAX);
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, uint32_t count,
                                            const VkSubmitInfo *submits, VkFence fence)
{
    PFN_vkQueueSubmit submit = (PFN_vkQueueSubmit)next_device(traced_device, "vkQueueSubmit");
    if (!submit)
        return VK_ERROR_INITIALIZATION_FAILED;
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkQueueSubmit phase=begin submits=%u\n", unix_ns(), count);
    VkResult rc = submit(queue, count, submits, fence);
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkQueueSubmit phase=end rc=%d\n", unix_ns(), rc);
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit2(VkQueue queue, uint32_t count,
                                             const VkSubmitInfo2 *submits, VkFence fence)
{
    PFN_vkQueueSubmit2 submit = (PFN_vkQueueSubmit2)next_device(traced_device, "vkQueueSubmit2");
    if (!submit)
        return VK_ERROR_INITIALIZATION_FAILED;
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkQueueSubmit2 phase=begin submits=%u\n", unix_ns(), count);
    VkResult rc = submit(queue, count, submits, fence);
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkQueueSubmit2 phase=end rc=%d\n", unix_ns(), rc);
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info)
{
    PFN_vkQueuePresentKHR present = (PFN_vkQueuePresentKHR)next_device(traced_device, "vkQueuePresentKHR");
    if (!present)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkQueuePresentKHR phase=begin swapchains=%u\n",
            unix_ns(), info->swapchainCount);
    VkResult rc = present(queue, info);
    fprintf(stderr, "bench_wsi unix_ns=%llu op=vkQueuePresentKHR phase=end rc=%d\n", unix_ns(), rc);
    return rc;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (!strcmp(name, "vkCreateSwapchainKHR"))
        return (PFN_vkVoidFunction)vkCreateSwapchainKHR;
    if (!strcmp(name, "vkAcquireNextImageKHR"))
        return (PFN_vkVoidFunction)vkAcquireNextImageKHR;
    if (!strcmp(name, "vkAcquireNextImage2KHR"))
        return (PFN_vkVoidFunction)vkAcquireNextImage2KHR;
    if (!strcmp(name, "vkQueueSubmit"))
        return (PFN_vkVoidFunction)vkQueueSubmit;
    if (!strcmp(name, "vkQueueSubmit2"))
        return (PFN_vkVoidFunction)vkQueueSubmit2;
    if (!strcmp(name, "vkQueuePresentKHR"))
        return (PFN_vkVoidFunction)vkQueuePresentKHR;
    return next_device ? next_device(device, name) : NULL;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (!strcmp(name, "vkCreateInstance"))
        return (PFN_vkVoidFunction)vkCreateInstance;
    if (!strcmp(name, "vkCreateDevice"))
        return (PFN_vkVoidFunction)vkCreateDevice;
    PFN_vkVoidFunction fn = vkGetDeviceProcAddr(traced_device, name);
    if (fn)
        return fn;
    return next_instance ? next_instance(instance, name) : NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *negotiation)
{
    if (!negotiation || negotiation->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT ||
        negotiation->loaderLayerInterfaceVersion < MIN_SUPPORTED_LOADER_LAYER_INTERFACE_VERSION)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (negotiation->loaderLayerInterfaceVersion > CURRENT_LOADER_LAYER_INTERFACE_VERSION)
        negotiation->loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    negotiation->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    negotiation->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
    negotiation->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
