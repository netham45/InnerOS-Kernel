/* Guest Vulkan (Venus) churn for the memory test bed (design R6/R8: many devices making and freeing small buffers).
 *
 *   tb-vkchurn [--devices N] [--live-mib M] [--seconds D] [--max-kib K]
 *
 * N threads, each with its own VkDevice, allocate host-visible memory of random sizes (4 KiB .. K KiB, log-uniform),
 * map it and stamp its first and last word, keep at most M MiB live per device and free a random live one (checking its
 * stamps) when over. The churn starts once all devices exist ("ready": the baseline). After D seconds everything is freed and the devices destroyed. JSON line every second (totals) and
 * at the end; exit 0 only if no allocation failed and no stamp was wrong. */
#define _GNU_SOURCE
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define MAX_LIVE 4096

struct piece { VkDeviceMemory memory; uint32_t *map; uint64_t bytes; uint32_t stamp; };

static VkInstance instance;
static VkPhysicalDevice physical;
static uint32_t memory_type;
static int seconds = 120, live_mib = 64, max_kib = 4096;
static atomic_ullong allocs, frees, failures, corrupt, live_bytes;
/* the churn starts once every device exists, so the memory the devices themselves take is outside the measurement */
static atomic_int ready, go;
static volatile sig_atomic_t stop;

static void on_signal(int sig) { (void)sig; stop = 1; }

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void release(VkDevice device, struct piece *p)
{
    if (p->map[0] != p->stamp || p->map[p->bytes / 4 - 1] != ~p->stamp)
        corrupt++;
    vkUnmapMemory(device, p->memory);
    vkFreeMemory(device, p->memory, NULL);
    live_bytes -= p->bytes;
    frees++;
}

static void *worker(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg * 7919u + 1;
    float priority = 1;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1,
        .pQueuePriorities = &priority };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
    VkDevice device;
    if (vkCreateDevice(physical, &dci, NULL, &device) != VK_SUCCESS) {
        failures++;
        ready++;
        return NULL;
    }
    struct piece *live = calloc(MAX_LIVE, sizeof(*live));
    ready++;
    while (!go && !stop)
        usleep(1000);
    int n = 0;
    uint64_t held = 0, limit = (uint64_t)live_mib << 20;
    double end = now_s() + seconds;
    while (!stop && now_s() < end) {
        double l = (double)rand_r(&seed) / RAND_MAX;
        uint64_t bytes = (uint64_t)(4096.0 * exp(l * log(max_kib / 4.0))) & ~(uint64_t)4095;
        if (bytes < 4096)
            bytes = 4096;
        while (n && (held + bytes > limit || n == MAX_LIVE)) {
            int i = rand_r(&seed) % n;
            held -= live[i].bytes;
            release(device, &live[i]);
            live[i] = live[--n];
        }
        VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bytes, .memoryTypeIndex = memory_type };
        struct piece *p = &live[n];
        void *map;
        if (vkAllocateMemory(device, &ai, NULL, &p->memory) != VK_SUCCESS) {
            failures++;
            usleep(10000);
            continue;
        }
        if (vkMapMemory(device, p->memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
            failures++;
            vkFreeMemory(device, p->memory, NULL);
            continue;
        }
        p->map = map;
        p->bytes = bytes;
        p->stamp = (uint32_t)rand_r(&seed);
        p->map[0] = p->stamp;
        p->map[bytes / 4 - 1] = ~p->stamp;
        held += bytes;
        live_bytes += bytes;
        allocs++;
        n++;
    }
    while (n)
        release(device, &live[--n]);
    vkDestroyDevice(device, NULL);
    free(live);
    return NULL;
}

static void report(const char *event)
{
    long avail = -1;
    char line[256];
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f))
        sscanf(line, "MemAvailable: %ld kB", &avail);
    if (f)
        fclose(f);
    printf("{\"t\":%.3f,\"event\":\"%s\",\"allocs\":%llu,\"frees\":%llu,\"failures\":%llu,\"corrupt\":%llu,\"live_mib\":%.1f,\"mem_available_kb\":%ld}\n",
           now_s(), event, (unsigned long long)allocs, (unsigned long long)frees, (unsigned long long)failures,
           (unsigned long long)corrupt, live_bytes / 1048576.0, avail);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int devices = 8;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--devices") && i + 1 < argc) devices = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--live-mib") && i + 1 < argc) live_mib = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-kib") && i + 1 < argc) max_kib = atoi(argv[++i]);
        else { fprintf(stderr, "usage: %s [--devices N] [--live-mib M] [--seconds D] [--max-kib K]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "tb-vkchurn", .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    if (vkCreateInstance(&ici, NULL, &instance) != VK_SUCCESS) { printf("{\"event\":\"fatal\",\"step\":\"vkCreateInstance\"}\n"); return 1; }
    uint32_t count = 8;
    VkPhysicalDevice physicals[8];
    vkEnumeratePhysicalDevices(instance, &count, physicals);
    for (uint32_t i = 0; i < count && !physical; i++) {
        VkPhysicalDeviceProperties dp;
        vkGetPhysicalDeviceProperties(physicals[i], &dp);
        if (strstr(dp.deviceName, "Venus"))
            physical = physicals[i];
    }
    if (!physical) { printf("{\"event\":\"fatal\",\"step\":\"no Venus device\"}\n"); return 1; }
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++)
        if ((props.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            memory_type = i;
            break;
        }
    report("start");
    pthread_t *threads = calloc((size_t)devices, sizeof(*threads));
    for (int i = 0; i < devices; i++)
        pthread_create(&threads[i], NULL, worker, (void *)(uintptr_t)i);
    while (ready < devices && !stop)
        usleep(1000);
    sleep(1);
    report("ready");
    go = 1;
    double end = now_s() + seconds;
    while (!stop && now_s() < end) {
        sleep(1);
        report("progress");
    }
    for (int i = 0; i < devices; i++)
        pthread_join(threads[i], NULL);
    report("done");
    vkDestroyInstance(instance, NULL);
    return failures || corrupt ? 3 : 0;
}
