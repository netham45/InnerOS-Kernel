/* Guest Vulkan (Venus) allocation probe for the memory test bed.
 *
 *   tb-vkalloc [--chunk-mib N] [--max-mib N] [--hold-s S] [--max-failures N] [--busy]
 *
 * Allocates host-visible device memory in chunks until --max-mib or the first
 * refusal, and proves every chunk real: the CPU writes a pattern through the
 * mapping, the GPU copies samples of it into a probe buffer (GPU reads the
 * pages), the GPU fills a stripe (GPU writes), and the CPU checks both. Held
 * chunks are re-verified in full before they are freed. One JSON object per
 * line on stdout; MemAvailable/MemFree are read from /proc/meminfo at each
 * step, so the guest side of every allocation is in the record.
 * SIGTERM/SIGINT end the hold early (frees still verified). --busy keeps the GPU reading and writing the held
 * chunks during the hold (a process killed then dies mid-frame). */
#define _GNU_SOURCE
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define MAX_CHUNKS 4096
#define SAMPLE 65536u               /* bytes per GPU-read sample and per GPU-written stripe */

struct chunk { VkDeviceMemory memory; VkBuffer buffer; uint32_t *map; uint64_t bytes; uint32_t seed; };

static VkDevice device;
static VkQueue queue;
static VkCommandPool pool;
static VkPhysicalDeviceMemoryProperties props;
static struct chunk chunks[MAX_CHUNKS];
static volatile sig_atomic_t stop;

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void meminfo(long *avail_kb, long *free_kb)
{
    char line[256];
    FILE *f = fopen("/proc/meminfo", "r");
    *avail_kb = *free_kb = -1;
    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "MemAvailable: %ld kB", avail_kb);
        sscanf(line, "MemFree: %ld kB", free_kb);
    }
    if (f)
        fclose(f);
}

static void emit(const char *event, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void emit(const char *event, const char *fmt, ...)
{
    long avail, free_kb;
    meminfo(&avail, &free_kb);
    printf("{\"t\":%.3f,\"event\":\"%s\",\"mem_available_kb\":%ld,\"mem_free_kb\":%ld", now_s(), event, avail, free_kb);
    if (fmt && *fmt) {
        va_list ap;
        va_start(ap, fmt);
        putchar(',');
        vprintf(fmt, ap);
        va_end(ap);
    }
    puts("}");
    fflush(stdout);
}

static int find_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < props.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want)
            return (int)i;
    return -1;
}

static VkResult make_buffer(uint64_t bytes, VkBuffer *buffer, VkMemoryRequirements *req)
{
    VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkResult r = vkCreateBuffer(device, &info, NULL, buffer);
    if (r == VK_SUCCESS)
        vkGetBufferMemoryRequirements(device, *buffer, req);
    return r;
}

static uint32_t pattern(uint32_t seed, uint64_t word) { return seed ^ (uint32_t)(word * 2654435761u) ^ (uint32_t)(word >> 32); }

/* GPU reads three samples of the chunk into the probe and writes a stripe into the chunk. */
static VkResult gpu_round_trip(struct chunk *c, VkBuffer probe, uint32_t *probe_map, uint32_t fill, uint64_t *bad)
{
    uint64_t offsets[3] = { 0, (c->bytes / 2) & ~(uint64_t)(SAMPLE - 1), c->bytes - 2 * SAMPLE };
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd;
    VkResult r = vkAllocateCommandBuffers(device, &ai, &cmd);
    if (r != VK_SUCCESS)
        return r;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer(cmd, &bi);
    VkBufferCopy copies[3];
    for (int i = 0; i < 3; i++)
        copies[i] = (VkBufferCopy){ offsets[i], (uint64_t)i * SAMPLE, SAMPLE };
    vkCmdCopyBuffer(cmd, c->buffer, probe, 3, copies);
    VkMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    vkCmdFillBuffer(cmd, c->buffer, c->bytes - SAMPLE, SAMPLE, fill);
    VkMemoryBarrier host = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cmd);
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    r = vkCreateFence(device, &fi, NULL, &fence);
    if (r == VK_SUCCESS) {
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
        r = vkQueueSubmit(queue, 1, &si, fence);
        if (r == VK_SUCCESS)
            r = vkWaitForFences(device, 1, &fence, VK_TRUE, 30ull * 1000000000ull);
        vkDestroyFence(device, fence, NULL);
    }
    vkFreeCommandBuffers(device, pool, 1, &cmd);
    if (r != VK_SUCCESS)
        return r;
    *bad = 0;
    for (int i = 0; i < 3; i++)
        for (uint32_t w = 0; w < SAMPLE / 4; w++)
            if (probe_map[i * (SAMPLE / 4) + w] != pattern(c->seed, offsets[i] / 4 + w))
                ++*bad;
    uint32_t *stripe = c->map + (c->bytes - SAMPLE) / 4;
    for (uint32_t w = 0; w < SAMPLE / 4; w++) {
        if (stripe[w] != fill)
            ++*bad;
        stripe[w] = pattern(c->seed, (c->bytes - SAMPLE) / 4 + w);   /* restore for the full check */
    }
    return VK_SUCCESS;
}

static uint64_t cpu_check(const struct chunk *c)
{
    uint64_t bad = 0;
    for (uint64_t w = 0; w < c->bytes / 4; w++)
        if (c->map[w] != pattern(c->seed, w))
            bad++;
    return bad;
}

static void on_signal(int sig) { (void)sig; stop = 1; }

int main(int argc, char **argv)
{
    uint64_t chunk_mib = 64, max_mib = 1024;
    int hold_s = 0, max_failures = 1, busy = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--chunk-mib") && i + 1 < argc) chunk_mib = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--max-mib") && i + 1 < argc) max_mib = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--hold-s") && i + 1 < argc) hold_s = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-failures") && i + 1 < argc) max_failures = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--busy")) busy = 1;
        else { fprintf(stderr, "usage: %s [--chunk-mib N] [--max-mib N] [--hold-s S] [--max-failures N] [--busy]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    setvbuf(stdout, NULL, _IOLBF, 0);

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "tb-vkalloc", .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance instance;
    VkResult r = vkCreateInstance(&ici, NULL, &instance);
    if (r != VK_SUCCESS) { emit("fatal", "\"step\":\"vkCreateInstance\",\"result\":%d", r); return 1; }
    uint32_t count = 8;
    VkPhysicalDevice physicals[8], physical = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(instance, &count, physicals);
    VkPhysicalDeviceProperties dp;
    for (uint32_t i = 0; i < count && !physical; i++) {
        vkGetPhysicalDeviceProperties(physicals[i], &dp);
        if (strstr(dp.deviceName, "Venus") || strstr(dp.deviceName, "virtio"))
            physical = physicals[i];
    }
    if (!physical) { emit("fatal", "\"step\":\"no Venus device\",\"devices\":%u", count); return 1; }
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    uint64_t heap_bytes = props.memoryHeaps[0].size;
    uint32_t qcount = 16;
    VkQueueFamilyProperties qf[16];
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &qcount, qf);
    uint32_t family = 0;
    while (family < qcount && !(qf[family].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)))
        family++;
    float priority = 1;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
        .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
    r = vkCreateDevice(physical, &dci, NULL, &device);
    if (r != VK_SUCCESS) { emit("fatal", "\"step\":\"vkCreateDevice\",\"result\":%d", r); return 1; }
    vkGetDeviceQueue(device, family, 0, &queue);
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    vkCreateCommandPool(device, &pci, NULL, &pool);

    /* The probe: three samples, host visible. */
    VkBuffer probe;
    VkMemoryRequirements req;
    VkDeviceMemory probe_memory;
    void *probe_map;
    if ((r = make_buffer(3 * SAMPLE, &probe, &req)) != VK_SUCCESS) { emit("fatal", "\"step\":\"probe buffer\",\"result\":%d", r); return 1; }
    VkMemoryAllocateInfo pai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    if ((r = vkAllocateMemory(device, &pai, NULL, &probe_memory)) != VK_SUCCESS ||
        (r = vkBindBufferMemory(device, probe, probe_memory, 0)) != VK_SUCCESS ||
        (r = vkMapMemory(device, probe_memory, 0, VK_WHOLE_SIZE, 0, &probe_map)) != VK_SUCCESS) {
        emit("fatal", "\"step\":\"probe memory\",\"result\":%d", r);
        return 1;
    }
    emit("start", "\"device\":\"%s\",\"heap0_mib\":%" PRIu64 ",\"heaps\":%u,\"types\":%u,\"chunk_mib\":%" PRIu64 ",\"max_mib\":%" PRIu64,
         dp.deviceName, heap_bytes >> 20, props.memoryHeapCount, props.memoryTypeCount, chunk_mib, max_mib);

    uint64_t bytes = chunk_mib << 20, total = 0;
    int held = 0, failures = 0, corrupt = 0;
    while (total + bytes <= (max_mib << 20) && held < MAX_CHUNKS && failures < max_failures && !stop) {
        struct chunk *c = &chunks[held];
        c->bytes = bytes;
        c->seed = 0x5a5a0000u + (uint32_t)held;
        double t0 = now_s();
        if ((r = make_buffer(bytes, &c->buffer, &req)) != VK_SUCCESS) {
            emit("alloc", "\"index\":%d,\"step\":\"vkCreateBuffer\",\"result\":%d,\"ok\":false", held, r);
            failures++;
            sleep(1);
            continue;
        }
        int type = find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type < 0)
            type = find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type };
        r = vkAllocateMemory(device, &mai, NULL, &c->memory);
        double t_alloc = now_s() - t0;
        if (r != VK_SUCCESS) {
            vkDestroyBuffer(device, c->buffer, NULL);
            failures++;
            emit("alloc", "\"index\":%d,\"mib\":%" PRIu64 ",\"held_mib\":%" PRIu64 ",\"result\":%d,\"ok\":false,\"alloc_ms\":%.1f",
                 held, chunk_mib, total >> 20, r, t_alloc * 1e3);
            sleep(1);
            continue;
        }
        void *map = NULL;
        if ((r = vkBindBufferMemory(device, c->buffer, c->memory, 0)) != VK_SUCCESS ||
            (r = vkMapMemory(device, c->memory, 0, VK_WHOLE_SIZE, 0, &map)) != VK_SUCCESS) {
            failures++;
            emit("alloc", "\"index\":%d,\"mib\":%" PRIu64 ",\"held_mib\":%" PRIu64 ",\"step\":\"bind/map\",\"result\":%d,\"ok\":false",
                 held, chunk_mib, total >> 20, r);
            vkDestroyBuffer(device, c->buffer, NULL);
            vkFreeMemory(device, c->memory, NULL);
            sleep(1);
            continue;
        }
        c->map = map;
        for (uint64_t w = 0; w < bytes / 4; w++)
            c->map[w] = pattern(c->seed, w);
        uint64_t bad = 0;
        r = gpu_round_trip(c, probe, probe_map, 0xC0FFEE00u + (uint32_t)held, &bad);
        double t_total = now_s() - t0;
        total += bytes;
        held++;
        if (r != VK_SUCCESS || bad)
            corrupt++;
        emit("alloc", "\"index\":%d,\"mib\":%" PRIu64 ",\"held_mib\":%" PRIu64 ",\"result\":0,\"ok\":%s,\"gpu_result\":%d,\"bad_words\":%" PRIu64
             ",\"alloc_ms\":%.1f,\"total_ms\":%.1f",
             held - 1, chunk_mib, total >> 20, (r == VK_SUCCESS && !bad) ? "true" : "false", r, bad, t_alloc * 1e3, t_total * 1e3);
        if (r == VK_ERROR_DEVICE_LOST)
            break;
    }
    emit("filled", "\"held_mib\":%" PRIu64 ",\"chunks\":%d,\"failures\":%d,\"corrupt\":%d", total >> 20, held, failures, corrupt);
    uint64_t rounds = 0, busy_bad = 0;
    for (double hold_end = now_s() + hold_s; now_s() < hold_end && !stop;) {
        if (!busy || !held) {
            sleep(1);
            continue;
        }
        uint64_t bad = 0;
        struct chunk *c = &chunks[rounds % (uint64_t)held];
        if ((r = gpu_round_trip(c, probe, probe_map, 0xB0B00000u + (uint32_t)rounds, &bad)) != VK_SUCCESS)
            break;
        busy_bad += bad;
        if (++rounds % 64 == 0)
            emit("busy", "\"rounds\":%" PRIu64 ",\"bad_words\":%" PRIu64, rounds, busy_bad);
    }
    if (busy)
        emit("busy", "\"rounds\":%" PRIu64 ",\"bad_words\":%" PRIu64 ",\"result\":%d", rounds, busy_bad, r);
    uint64_t bad_total = 0;
    for (int i = 0; i < held; i++)
        bad_total += cpu_check(&chunks[i]);
    emit("verified", "\"chunks\":%d,\"bad_words\":%" PRIu64, held, bad_total);
    for (int i = held; i-- > 0;) {
        vkUnmapMemory(device, chunks[i].memory);
        vkDestroyBuffer(device, chunks[i].buffer, NULL);
        vkFreeMemory(device, chunks[i].memory, NULL);
        total -= chunks[i].bytes;
        if (i % 4 == 0)
            emit("freed", "\"held_mib\":%" PRIu64, total >> 20);
    }
    vkDeviceWaitIdle(device);
    emit("done", "\"failures\":%d,\"corrupt\":%d,\"bad_words\":%" PRIu64, failures, corrupt, bad_total);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return (failures || corrupt || bad_total) ? 3 : 0;
}
