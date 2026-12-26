/* Runs in the guest: a program is killed while its GPU work waits for a signal only it could give. What does it leave behind?
 *   gpu_killed MIB
 * For a timeline semaphore, for an event, and for an event that a command buffer (never submitted) sets too: a process takes MIB of GPU memory and
 * fills it, submits a fill behind the signal, and gets SIGKILL.
 * Meanwhile another process has the GPU fill a buffer again and again, and looks at every word.
 * Lines of JSON: "waits" once the work waits, half a second later "kill", then what was seen. run.py watches the core's contexts between them.
 * Exit status 0: the memory was back within a second, and the other process never saw a wrong word or an error. check.py builds it on kvmhost. */
#include <dlfcn.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#define PIECE (64ull << 20)
#define WINDOW (1ull << 20)                   /* what the other process fills and reads */
#define SLACK_MIB 128                         /* what other programs may take meanwhile, as in run.py's memory_back */
#define CALLS(X) X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkCreateDevice) X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkAllocateMemory) X(vkMapMemory) X(vkCreateBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkCmdFillBuffer) X(vkCmdWaitEvents) X(vkCmdSetEvent) X(vkCmdPipelineBarrier) X(vkCreateSemaphore) X(vkCreateEvent)
#define DECLARE(name) static PFN_##name name;
CALLS(DECLARE)

static struct shared {
    atomic_int waits, frames, longest_ms;     /* the work of the killed process waits; fills of the other one, the longest since it was reset */
    char error[128];
} *shared;
static VkDevice device;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memory;
static VkCommandPool pool;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static _Noreturn void die(const char *what, long code)
{
    snprintf(shared->error, sizeof shared->error, "%s: %ld", what, code);
    _exit(2);
}
#define VK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) die(#call, r_); } while (0)

static void open_device(void)
{
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    void *vk = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!vk) die("libvulkan.so.1", 0);
#define LOAD(name) if (!(name = (PFN_##name)dlsym(vk, #name))) die(#name, 0);
    CALLS(LOAD)
    const VkApplicationInfo application = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
    const VkInstanceCreateInfo create = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application };
    VkInstance instance;
    VkPhysicalDevice devices[16], physical = VK_NULL_HANDLE;
    uint32_t n = 16;
    VK(vkCreateInstance(&create, NULL, &instance));
    VK(vkEnumeratePhysicalDevices(instance, &n, devices));
    for (uint32_t i = 0; i < n && !physical; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        if (strstr(p.deviceName, "Venus")) physical = devices[i];
    }
    if (!physical) die("no Venus device", n);
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    const float one = 1.0f;
    const VkPhysicalDeviceTimelineSemaphoreFeatures timeline = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .timelineSemaphore = VK_TRUE };
    const VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
    const VkDeviceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &timeline, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q };
    VK(vkCreateDevice(physical, &info, NULL, &device));
    vkGetDeviceQueue(device, 0, 0, &queue);
    const VkCommandPoolCreateInfo pools = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VK(vkCreateCommandPool(device, &pools, NULL, &pool));
}

static VkBuffer buffer(uint64_t bytes, VkMemoryPropertyFlags want, void **map)
{
    const VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer made;
    VkMemoryRequirements needs;
    VK(vkCreateBuffer(device, &info, NULL, &made));
    vkGetBufferMemoryRequirements(device, made, &needs);
    uint32_t type = 0;
    while (type < memory.memoryTypeCount && !(needs.memoryTypeBits >> type & 1 && (memory.memoryTypes[type].propertyFlags & want) == want)) type++;
    if (type == memory.memoryTypeCount) die("no memory type", want);
    const VkMemoryAllocateInfo piece = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = type };
    VkDeviceMemory held;
    VK(vkAllocateMemory(device, &piece, NULL, &held));
    VK(vkBindBufferMemory(device, made, held, 0));
    if (map) VK(vkMapMemory(device, held, 0, VK_WHOLE_SIZE, 0, map));
    return made;
}

static VkCommandBuffer record(VkCommandBuffer commands, VkEvent behind, const VkBuffer *buffers, unsigned n, uint32_t value)
{
    const VkCommandBufferAllocateInfo one = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 };
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    const VkMemoryBarrier seen = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    if (!commands) VK(vkAllocateCommandBuffers(device, &one, &commands));
    VK(vkBeginCommandBuffer(commands, &begin));
    if (behind) vkCmdWaitEvents(commands, 1, &behind, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, NULL, 0, NULL, 0, NULL);
    for (unsigned i = 0; i < n; i++) vkCmdFillBuffer(commands, buffers[i], 0, VK_WHOLE_SIZE, value);
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &seen, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(commands));
    return commands;
}

static void submit(VkCommandBuffer commands, VkSemaphore behind)
{
    const uint64_t one = 1;
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkTimelineSemaphoreSubmitInfo values = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &one };
    const VkSubmitInfo info = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = behind ? &values : NULL, .waitSemaphoreCount = behind != VK_NULL_HANDLE,
                                .pWaitSemaphores = &behind, .pWaitDstStageMask = &all, .commandBufferCount = 1, .pCommandBuffers = &commands };
    VK(vkQueueSubmit(queue, 1, &info, VK_NULL_HANDLE));
}

static _Noreturn void other_program(void)
{
    open_device();
    void *map;
    const VkBuffer window = buffer(WINDOW, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &map);
    const uint32_t *words = map;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    for (uint32_t n = 1;; n++) {
        const double start = now();
        commands = record(commands, VK_NULL_HANDLE, &window, 1, n);
        submit(commands, VK_NULL_HANDLE);
        VK(vkQueueWaitIdle(queue));
        for (unsigned i = 0; i < WINDOW / 4; i++) if (words[i] != n) die("a wrong word", (long)words[i] - (long)n);
        const int ms = (int)((now() - start) * 1e3);
        if (ms > shared->longest_ms) shared->longest_ms = ms;
        shared->frames++;
    }
}

enum behind { SEMAPHORE, EVENT, GPU_EVENT };

static _Noreturn void waiting_program(unsigned mib, enum behind behind)
{
    static VkBuffer pieces[1024];
    unsigned n = 0;
    open_device();
    for (; n < mib / (PIECE >> 20) && n < 1024; n++) pieces[n] = buffer(PIECE, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    submit(record(VK_NULL_HANDLE, VK_NULL_HANDLE, pieces, n, 1), VK_NULL_HANDLE);
    VK(vkQueueWaitIdle(queue));
    VkEvent unset = VK_NULL_HANDLE;
    VkSemaphore unsignalled = VK_NULL_HANDLE;
    if (behind != SEMAPHORE) {
        const VkEventCreateInfo info = { .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };
        VK(vkCreateEvent(device, &info, NULL, &unset));
        if (behind == GPU_EVENT) {
            const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            const VkCommandBuffer sets = record(VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, 0, 0);
            VK(vkBeginCommandBuffer(sets, &begin));
            vkCmdSetEvent(sets, unset, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            VK(vkEndCommandBuffer(sets));
        }
    } else {
        const VkSemaphoreTypeCreateInfo type = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
        const VkSemaphoreCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type };
        VK(vkCreateSemaphore(device, &info, NULL, &unsignalled));
    }
    submit(record(VK_NULL_HANDLE, unset, pieces, n, 2), unsignalled);
    shared->waits = 1;
    for (;;) pause();
}

static long available_mib(void)
{
    char line[256];
    long kib = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f)) if (sscanf(line, "MemAvailable: %ld", &kib) == 1) break;
    if (f) fclose(f);
    return kib >> 10;
}

/* Until *what is at least `least`, a process reported an error, or the time is over. */
static bool until(const atomic_int *what, int least, double seconds)
{
    const double end = now() + seconds;
    while (*what < least && !shared->error[0] && now() < end) usleep(2000);
    return *what >= least;
}

int main(int argc, char **argv)
{
    const unsigned mib = argc > 1 ? (unsigned)atoi(argv[1]) : 1024;
    bool good = true;
    setvbuf(stdout, NULL, _IOLBF, 0);
    shared = mmap(NULL, sizeof *shared, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    const pid_t other = fork();
    if (!other) other_program();
    good = until(&shared->frames, 10, 30);
    for (enum behind behind = SEMAPHORE; good && behind <= GPU_EVENT; behind++) {
        const char *const what = (const char *const[]){ "a semaphore", "an event", "an event the GPU could set" }[behind];
        const long before = available_mib();
        shared->waits = 0;
        const pid_t program = fork();
        if (!program) waiting_program(mib, behind);
        if (!until(&shared->waits, 1, 60)) good = false;
        usleep(200000);
        const long held = before - available_mib();
        printf("{\"waits\": \"%s\", \"held_mib\": %ld}\n", what, held);
        usleep(500000);
        shared->longest_ms = 0;
        const int frames = shared->frames;
        printf("{\"kill\": \"%s\"}\n", what);
        const double start = now();
        kill(program, SIGKILL);
        waitpid(program, NULL, 0);
        long lost;
        while ((lost = before - available_mib()) >= SLACK_MIB && now() - start < 5) usleep(5000);
        const double took = now() - start;
        usleep(took < 1 ? (useconds_t)((1 - took) * 1e6) : 0);     /* the other program is watched for a second */
        good = good && held >= (long)mib - SLACK_MIB && lost < SLACK_MIB && took <= 1 && until(&shared->frames, frames + 10, 5) && !shared->error[0];
        printf("{\"killed\": \"%s\", \"back_s\": %.2f, \"lost_mib\": %ld, \"other_frames\": %d, \"other_longest_ms\": %d, \"error\": \"%s\"}\n", what, took, lost,
               shared->frames - frames, shared->longest_ms, shared->error);
    }
    if (shared->error[0]) printf("{\"error\": \"%s\"}\n", shared->error);
    kill(other, SIGKILL);
    return good && !shared->error[0] ? 0 : 1;
}
