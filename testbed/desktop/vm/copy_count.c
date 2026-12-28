/* A Vulkan layer for the guest: counts the regions that programs copy from buffer to buffer, those of vkd3d-proton included, in the 8 bytes of the file $COPY_COUNT.
 * proton/d3d12_start.c reads them there.  Only what it counts passes through it.  check.py builds it on kvmhost, proton.py puts it beside the programs. */
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define SHOWN __attribute__((visibility("default")))

static atomic_ulong unseen, *copies = &unseen;
static VkInstance instance;
static PFN_vkGetInstanceProcAddr next_instance;
static PFN_vkGetDeviceProcAddr next_device;
static PFN_vkCmdCopyBuffer copy;
static PFN_vkCmdCopyBuffer2 copy2;

__attribute__((constructor)) static void start(void)
{
    const char *path = getenv("COPY_COUNT");
    const int fd = path ? open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644) : -1;
    if (fd < 0) return;
    void *at = ftruncate(fd, sizeof(*copies)) ? MAP_FAILED : mmap(NULL, sizeof(*copies), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (at != MAP_FAILED) copies = at;
    close(fd);
}

static VKAPI_ATTR void VKAPI_CALL count(VkCommandBuffer commands, VkBuffer from, VkBuffer to, uint32_t n, const VkBufferCopy *regions)
{
    atomic_fetch_add(copies, n);
    copy(commands, from, to, n, regions);
}

static VKAPI_ATTR void VKAPI_CALL count2(VkCommandBuffer commands, const VkCopyBufferInfo2 *info)
{
    atomic_fetch_add(copies, info->regionCount);
    copy2(commands, info);
}

static VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *made)
{
    VkLayerInstanceCreateInfo *link = (void *)(uintptr_t)info->pNext;
    while (link->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO || link->function != VK_LAYER_LINK_INFO) link = (void *)(uintptr_t)link->pNext;
    next_instance = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    const VkResult r = ((PFN_vkCreateInstance)next_instance(NULL, "vkCreateInstance"))(info, a, made);
    if (r == VK_SUCCESS) instance = *made;
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *a, VkDevice *made)
{
    VkLayerDeviceCreateInfo *link = (void *)(uintptr_t)info->pNext;
    while (link->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO || link->function != VK_LAYER_LINK_INFO) link = (void *)(uintptr_t)link->pNext;
    const PFN_vkGetInstanceProcAddr next = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    next_device = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    const VkResult r = ((PFN_vkCreateDevice)next(instance, "vkCreateDevice"))(physical, info, a, made);
    if (r != VK_SUCCESS) return r;
    copy = (PFN_vkCmdCopyBuffer)next_device(*made, "vkCmdCopyBuffer");
    copy2 = (PFN_vkCmdCopyBuffer2)next_device(*made, "vkCmdCopyBuffer2");
    if (!copy2) copy2 = (PFN_vkCmdCopyBuffer2)next_device(*made, "vkCmdCopyBuffer2KHR");
    return r;
}

SHOWN VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name);
SHOWN VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance of, const char *name);

static PFN_vkVoidFunction ours(const char *name)
{
    static const struct { const char *name; PFN_vkVoidFunction call; } calls[] = {
        {"vkGetInstanceProcAddr", (PFN_vkVoidFunction)vkGetInstanceProcAddr}, {"vkGetDeviceProcAddr", (PFN_vkVoidFunction)vkGetDeviceProcAddr},
        {"vkCreateInstance", (PFN_vkVoidFunction)create_instance}, {"vkCreateDevice", (PFN_vkVoidFunction)create_device},
        {"vkCmdCopyBuffer", (PFN_vkVoidFunction)count}, {"vkCmdCopyBuffer2", (PFN_vkVoidFunction)count2}, {"vkCmdCopyBuffer2KHR", (PFN_vkVoidFunction)count2}};
    for (size_t i = 0; i < sizeof(calls) / sizeof(*calls); i++) if (!strcmp(name, calls[i].name)) return calls[i].call;
    return NULL;
}

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    const PFN_vkVoidFunction call = ours(name);
    return call ? call : next_device(device, name);
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance of, const char *name)
{
    const PFN_vkVoidFunction call = ours(name);
    return call ? call : next_instance ? next_instance(of, name) : NULL;
}
