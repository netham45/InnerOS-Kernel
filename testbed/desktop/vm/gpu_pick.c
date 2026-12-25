/* Runs in the guest, on the desktop and inside Steam's container (which has no python): which Vulkan device does a game get, and does it work?
 *   gpu_pick          the devices in order, the one Shadow of the Tomb Raider would take, and a submission on it. Its rule, read from its code:
 *                     a device with a heap that is not DEVICE_LOCAL first (a "real" graphics card), then the most DEVICE_LOCAL memory
 *   gpu_pick --fill   on Venus, also allocates until it is refused, then checks that it still works
 *   gpu_pick --fill S   the same, and keeps the first round's memory for S seconds while the desktop goes on
 * One line of JSON. Exit status 0: the device it takes is Venus and everything on it worked. check.py builds it on kvmhost. */
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#define PIECE (64ull << 20)
#define CALLS(X) X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkCreateDevice) X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkAllocateMemory) X(vkFreeMemory) X(vkDeviceWaitIdle)
#define DECLARE(name) static PFN_##name name;
CALLS(DECLARE)

static bool works(VkDevice device)
{
    VkQueue queue;
    vkGetDeviceQueue(device, 0, 0, &queue);
    return vkQueueSubmit(queue, 0, NULL, VK_NULL_HANDLE) == VK_SUCCESS && vkQueueWaitIdle(queue) == VK_SUCCESS;
}

/* 64 MiB from each heap in turn until every heap refuses (a game that goes by the reported sizes does the same), twice: the second round must get as
 * much as the first, less the 10 % that other programs may have taken since. It may be more than the heaps' sizes: the memory is shared. */
static bool fill(VkDevice device, const VkPhysicalDeviceMemoryProperties *memory, unsigned seconds)
{
    static VkDeviceMemory held[1024];
    unsigned got[2] = {0}, from[VK_MAX_MEMORY_HEAPS] = {0};
    VkResult refused[VK_MAX_MEMORY_HEAPS] = {0};
    unsigned long long reported = 0;
    bool full = true, clean = true;
    double slowest = 0;
    for (unsigned round = 0; round < 2; round++) {
        unsigned n = 0, open = 0;
        for (uint32_t h = 0; h < memory->memoryHeapCount; h++) {
            refused[h] = VK_SUCCESS;
            for (uint32_t t = 0; t < memory->memoryTypeCount; t++) if (memory->memoryTypes[t].heapIndex == h) open |= 1u << h;
        }
        while (open && n < 1024)
            for (uint32_t h = 0; h < memory->memoryHeapCount && n < 1024; h++) {
                if (!(open >> h & 1)) continue;
                uint32_t type = 0;
                while (memory->memoryTypes[type].heapIndex != h) type++;
                const VkMemoryAllocateInfo piece = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = PIECE, .memoryTypeIndex = type };
                struct timespec from_t, to;
                clock_gettime(CLOCK_MONOTONIC, &from_t);
                refused[h] = vkAllocateMemory(device, &piece, NULL, &held[n]);
                clock_gettime(CLOCK_MONOTONIC, &to);
                const double ms = (to.tv_sec - from_t.tv_sec) * 1e3 + (to.tv_nsec - from_t.tv_nsec) / 1e6;
                if (ms > slowest) slowest = ms;
                if (refused[h] != VK_SUCCESS) open &= ~(1u << h);
                else { n++; if (!round) from[h]++; }
            }
        got[round] = n;
        if (!round) sleep(seconds);
        full = works(device) && full;
        for (uint32_t h = 0; h < memory->memoryHeapCount; h++)
            clean = clean && (refused[h] == VK_SUCCESS || refused[h] == VK_ERROR_OUT_OF_DEVICE_MEMORY || refused[h] == VK_ERROR_OUT_OF_HOST_MEMORY);
        for (unsigned i = 0; i < n; i++) vkFreeMemory(device, held[i], NULL);
        vkDeviceWaitIdle(device);
    }
    printf(", \"fill\": {\"heaps\": [");
    for (uint32_t h = 0; h < memory->memoryHeapCount; h++) {
        reported += memory->memoryHeaps[h].size;
        printf("%s{\"mib\": %llu, \"got_mib\": %llu, \"refused\": %d}", h ? ", " : "", (unsigned long long)memory->memoryHeaps[h].size >> 20,
               from[h] * PIECE >> 20, refused[h]);
    }
    printf("], \"allocated_mib\": %llu, \"again_mib\": %llu, \"reported_mib\": %llu, \"slowest_ms\": %.0f, \"works_when_full\": %s}", got[0] * PIECE >> 20,
           got[1] * PIECE >> 20, reported >> 20, slowest, full ? "true" : "false");
    return clean && full && got[0] && got[1] * 10 >= got[0] * 9;
}

int main(int argc, char **argv)
{
    void *vk = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!vk) { printf("{\"error\": \"no libvulkan.so.1\"}\n"); return 1; }
#define LOAD(name) if (!(name = (PFN_##name)dlsym(vk, #name))) { printf("{\"error\": \"no " #name "\"}\n"); return 1; }
    CALLS(LOAD)
    const char *icd = getenv("VK_DRIVER_FILES");
    printf("{\"bits\": %zu, \"driver_files\": %s, \"devices\": [", sizeof(void *) * 8, icd ? "\"set\"" : "\"default\"");
    VkInstance instance;
    const VkApplicationInfo application = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    const VkInstanceCreateInfo create = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application };
    VkPhysicalDevice devices[16], best = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory, best_memory = {0};
    char best_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE] = "";
    unsigned long long most = 0;
    bool best_card = false;
    uint32_t n = 16;
    VkResult made = vkCreateInstance(&create, NULL, &instance);
    if (made != VK_SUCCESS || vkEnumeratePhysicalDevices(instance, &n, devices) < 0) n = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(devices[i], &properties);
        vkGetPhysicalDeviceMemoryProperties(devices[i], &memory);
        unsigned long long local = 0, other = 0;
        for (uint32_t h = 0; h < memory.memoryHeapCount; h++)
            *(memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? &local : &other) += memory.memoryHeaps[h].size;
        printf("%s{\"name\": \"%s\", \"type\": %d, \"local_mib\": %llu, \"other_mib\": %llu}", i ? ", " : "", properties.deviceName, properties.deviceType, local >> 20,
               other >> 20);
        const bool card = other > 0;
        if (card != best_card ? card : local > most) {
            best_card = card;
            most = local;
            best = devices[i];
            best_memory = memory;
            strcpy(best_name, properties.deviceName);
        }
    }
    printf("], \"instance\": %d, \"takes\": \"%s\"", made, best_name);
    bool good = best && strstr(best_name, "Venus");
    if (best) {
        const float one = 1.0f;
        VkDevice device;
        const VkDeviceQueueCreateInfo queue = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
        const VkDeviceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue };
        const VkResult opened = vkCreateDevice(best, &info, NULL, &device);
        const bool ran = opened == VK_SUCCESS && works(device);
        printf(", \"device\": %d, \"works\": %s", opened, ran ? "true" : "false");
        good = good && ran;
        if (good && argc > 1 && !strcmp(argv[1], "--fill")) good = fill(device, &best_memory, argc > 2 ? (unsigned)atoi(argv[2]) : 0) && good;
    }
    printf("}\n");
    return good ? 0 : 1;
}
