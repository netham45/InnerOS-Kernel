/* Where a game's loading time goes, for the test bed: disk, shaders, uploads and the game's own work, each alone and all together.
 *
 *   tb-load files DIR MIB                               writes the resource files, once
 *   tb-load part|load DIR DEVICE THREADS MIB PIPELINES SEED
 *       disk      reads MIB in the sizes and runs of Shadow of the Tomb Raider's load (20 to 116 KiB)
 *       cpu       unpacks 8 * MIB in memory
 *       uploads   8 * MIB of new GPU buffers, each filled through a staging buffer
 *       shaders   PIPELINES compute pipelines no cache can hold, each used once
 *       load      all of it at once, as an engine does: a thread takes a resource (read, unpack, upload) or a pipeline
 *
 * DEVICE is a part of the Vulkan device's name. The same program run without our layers (on the VM host) gives the limits.
 * One JSON line: the seconds it took, the seconds the threads spent in each part (summed), and the 64 KiB blocks the reads touch, each counted once.
 * Exit status 0: everything read was right. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define MIB (1ull << 20)
#define FILE_MIB 256u
#define SLOT (4 * MIB)                          /* the largest resource */
#define BLOCK 65536u
#define OPS 100u                                /* arithmetic instructions of a shader */

enum { DISK, CPU, UPLOADS, SHADERS, PARTS };
static const char *const names[PARTS] = { "disk", "cpu", "uploads", "shaders" };
enum { MAKE, COPY, RUN, FREE, STEPS };          /* of an upload */
static const char *const step_names[STEPS] = { "make", "copy", "run", "free" };

struct item { uint32_t file, bytes; uint64_t offset; };
static struct item *items;
static unsigned nitems, npipelines, nfiles, seed, want;         /* want: a bit per part to run */
static int fds[64];
static atomic_uint next_item, next_pipeline, wrong;
static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static uint32_t host_type, local_type;
static VkDescriptorSetLayout set_layout;
static VkPipelineLayout layout;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;

struct worker {
    pthread_t thread;
    double spent[PARTS], step[STEPS];
    VkCommandPool pool;
    VkCommandBuffer commands;
    VkFence fence;
    VkBuffer staging;
    VkDeviceMemory staging_memory;
    uint64_t *map, *raw, *own;
    VkDescriptorSet set;
};

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static _Noreturn void die(const char *what, long code)
{
    printf("{\"error\":\"%s: %ld\"}\n", what, code);
    fflush(stdout);
    _exit(2);
}
#define VK(call) do { const VkResult r_ = (call); if (r_ != VK_SUCCESS) die(#call, r_); } while (0)

static uint64_t mix(uint64_t x)
{
    x = (x ^ x >> 30) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ x >> 27) * 0x94d049bb133111ebull;
    return x ^ x >> 31;
}

/* The word at a place in the files. */
static uint64_t word(uint64_t index) { return mix(index + 1); }

/* ---- Vulkan ---- */
static void buffer_make(VkBuffer *b, VkDeviceMemory *m, uint64_t bytes, uint32_t type)
{
    const VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
    VkMemoryRequirements need;
    VK(vkCreateBuffer(device, &info, NULL, b));
    vkGetBufferMemoryRequirements(device, *b, &need);
    const VkMemoryAllocateInfo a = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size, .memoryTypeIndex = type };
    VK(vkAllocateMemory(device, &a, NULL, m));
    VK(vkBindBufferMemory(device, *b, *m, 0));
}

static uint32_t memory_type(VkMemoryPropertyFlags flags)
{
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(physical, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; i++)
        if ((p.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    die("no memory type", (long)flags);
}

static void open_device(const char *name)
{
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "tb-load", .apiVersion = VK_API_VERSION_1_1 };
    const VkInstanceCreateInfo create = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkPhysicalDevice all[8];
    uint32_t n = 8;
    VK(vkCreateInstance(&create, NULL, &instance));
    VK(vkEnumeratePhysicalDevices(instance, &n, all));
    for (uint32_t i = 0; i < n && physical == VK_NULL_HANDLE; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(all[i], &p);
        if (strstr(p.deviceName, name))
            physical = all[i];
    }
    if (physical == VK_NULL_HANDLE)
        die("no such Vulkan device", (long)n);
    const float one = 1;
    const VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
    const VkDeviceCreateInfo d = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q };
    VK(vkCreateDevice(physical, &d, NULL, &device));
    vkGetDeviceQueue(device, 0, 0, &queue);
    host_type = memory_type(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    local_type = memory_type(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const VkDescriptorSetLayoutBinding binding = { .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
                                                   .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
    const VkDescriptorSetLayoutCreateInfo sl = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding };
    VK(vkCreateDescriptorSetLayout(device, &sl, NULL, &set_layout));
    const VkPipelineLayoutCreateInfo pl = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout };
    VK(vkCreatePipelineLayout(device, &pl, NULL, &layout));
}

static void worker_open(struct worker *w)
{
    const VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    const VkDescriptorPoolSize size = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1 };
    const VkDescriptorPoolCreateInfo sets = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size };
    VkDescriptorPool from;
    VK(vkCreateCommandPool(device, &pool, NULL, &w->pool));
    const VkCommandBufferAllocateInfo a = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = w->pool, .commandBufferCount = 1 };
    VK(vkAllocateCommandBuffers(device, &a, &w->commands));
    VK(vkCreateFence(device, &fence, NULL, &w->fence));
    buffer_make(&w->staging, &w->staging_memory, SLOT, host_type);
    VK(vkMapMemory(device, w->staging_memory, 0, VK_WHOLE_SIZE, 0, (void **)&w->map));
    VK(vkCreateDescriptorPool(device, &sets, NULL, &from));
    const VkDescriptorSetAllocateInfo s = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = from, .descriptorSetCount = 1,
                                            .pSetLayouts = &set_layout };
    VK(vkAllocateDescriptorSets(device, &s, &w->set));
    const VkDescriptorBufferInfo b = { .buffer = w->staging, .range = VK_WHOLE_SIZE };
    const VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = w->set, .descriptorCount = 1,
                                         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &b };
    vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
}

static void commands_begin(struct worker *w)
{
    const VkCommandBufferBeginInfo b = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK(vkBeginCommandBuffer(w->commands, &b));
}

static void commands_run(struct worker *w)
{
    const VkSubmitInfo s = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &w->commands };
    VK(vkEndCommandBuffer(w->commands));
    pthread_mutex_lock(&queue_lock);
    VK(vkQueueSubmit(queue, 1, &s, w->fence));
    pthread_mutex_unlock(&queue_lock);
    VK(vkWaitForFences(device, 1, &w->fence, VK_TRUE, UINT64_MAX));
    VK(vkResetFences(device, 1, &w->fence));
}

/* A shader of OPS multiplications and additions whose constants come from the seed and its number: SPIR-V, written by hand so that no compiler is needed. */
struct spirv { uint32_t w[8192], n; };
static void op(struct spirv *s, uint32_t code, uint32_t count, const uint32_t *args)
{
    s->w[s->n++] = (count + 1) << 16 | code;
    memcpy(s->w + s->n, args, count * sizeof *args);
    s->n += count;
}
#define OP(code, ...) op(s, code, sizeof((uint32_t[]){ __VA_ARGS__ }) / 4, (uint32_t[]){ __VA_ARGS__ })

static void shader_write(struct spirv *s, unsigned number)
{
    enum { MAIN = 1, GID, VOID, FN, UINT, V3, PTR_IN, FLOAT, ARRAY, STRUCT, PTR_STRUCT, PTR_FLOAT, BUF, ZERO, LABEL, ID, X, AT, FIRST, CONSTANTS };
    const uint32_t values = CONSTANTS + OPS;

    s->n = 0;
    memcpy(s->w, (uint32_t[]){ 0x07230203, 0x00010000, 0, values + OPS + 1, 0 }, 20);
    s->n = 5;
    OP(17, 1);                                                  /* capability Shader */
    OP(14, 0, 1);                                               /* logical, GLSL450 */
    OP(15, 5, MAIN, 0x6e69616d, 0, GID);                        /* compute, "main" */
    OP(16, MAIN, 17, 64, 1, 1);                                 /* local size */
    OP(71, GID, 11, 28);                                        /* GlobalInvocationId */
    OP(71, ARRAY, 6, 4);
    OP(71, STRUCT, 3);
    OP(72, STRUCT, 0, 35, 0);
    OP(71, BUF, 34, 0);
    OP(71, BUF, 33, 0);
    OP(19, VOID);
    OP(33, FN, VOID);
    OP(21, UINT, 32, 0);
    OP(23, V3, UINT, 3);
    OP(32, PTR_IN, 1, V3);
    OP(22, FLOAT, 32);
    OP(29, ARRAY, FLOAT);
    OP(30, STRUCT, ARRAY);
    OP(32, PTR_STRUCT, 2, STRUCT);
    OP(32, PTR_FLOAT, 2, FLOAT);
    OP(43, UINT, ZERO, 0);
    for (uint32_t i = 0; i < OPS; i++) {
        const float value = 0.5f + (float)(mix(((uint64_t)seed << 32 | number) * OPS + i) >> 41) / (float)(1 << 23);
        uint32_t bits;

        memcpy(&bits, &value, 4);
        OP(43, FLOAT, CONSTANTS + i, bits);
    }
    OP(59, PTR_IN, GID, 1);
    OP(59, PTR_STRUCT, BUF, 2);
    OP(54, VOID, MAIN, 0, FN);
    OP(248, LABEL);
    OP(61, V3, ID, GID);
    OP(81, UINT, X, ID, 0);
    OP(65, PTR_FLOAT, AT, BUF, ZERO, X);
    OP(61, FLOAT, FIRST, AT);
    for (uint32_t i = 0; i < OPS; i++)
        OP(i % 2 ? 129 : 133, FLOAT, values + i, i ? values + i - 1 : FIRST, CONSTANTS + i);
    OP(62, AT, values + OPS - 1);
    s->w[s->n++] = 1 << 16 | 253;                               /* return */
    s->w[s->n++] = 1 << 16 | 56;                                /* function end */
}

/* ---- the parts ---- */
static void pipeline(struct worker *w, unsigned number)
{
    struct spirv s;
    VkShaderModule module;
    VkPipeline made;

    shader_write(&s, number);
    const VkShaderModuleCreateInfo m = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = s.n * 4, .pCode = s.w };
    VK(vkCreateShaderModule(device, &m, NULL, &module));
    const VkComputePipelineCreateInfo p = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main" } };
    VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &p, NULL, &made));
    commands_begin(w);                                          /* used once: the software driver compiles at the first use */
    vkCmdBindPipeline(w->commands, VK_PIPELINE_BIND_POINT_COMPUTE, made);
    vkCmdBindDescriptorSets(w->commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &w->set, 0, NULL);
    vkCmdDispatch(w->commands, 1, 1, 1);
    commands_run(w);
    vkDestroyPipeline(device, made, NULL);
    vkDestroyShaderModule(device, module, NULL);
}

static void resource(struct worker *w, const struct item *it, unsigned number)
{
    double t = now();
    const unsigned words = it->bytes / 8;

    if (want & 1u << DISK) {
        for (uint32_t at = 0; at < it->bytes; ) {               /* 20 to 116 KiB a request */
            uint32_t step = (5 + (uint32_t)(mix(it->offset + at) % 25)) * 4096;

            if (step > it->bytes - at)
                step = it->bytes - at;
            if (pread(fds[it->file], (char *)w->raw + at, step, (off_t)(it->offset + at)) != (ssize_t)step)
                die("read", errno);
            at += step;
        }
        const uint64_t first = (it->file * (FILE_MIB * MIB) + it->offset) / 8;
        for (unsigned i = 0; i < words; i += 512)
            if (w->raw[i] != word(first + i))
                atomic_fetch_add(&wrong, 1);
        w->spent[DISK] += now() - t;
    }
    if (want & 1u << CPU) {
        uint64_t before = 0;

        t = now();
        for (unsigned i = 0; i < words; i++)
            w->own[i] = before = mix(w->raw[i] ^ before);       /* each word needs the one before, as in an unpacker */
        w->spent[CPU] += now() - t;
    }
    if (want & 1u << UPLOADS) {
        VkBuffer b;
        VkDeviceMemory m;

        t = now();
        buffer_make(&b, &m, it->bytes, local_type);
        const double made = now();
        memcpy(w->map, w->own, it->bytes);
        w->map[0] = number;
        const double copied = now();
        commands_begin(w);
        vkCmdCopyBuffer(w->commands, w->staging, b, 1, &(VkBufferCopy){ .size = it->bytes });
        commands_run(w);
        const double done = now();
        vkDestroyBuffer(device, b, NULL);
        vkFreeMemory(device, m, NULL);
        const double freed = now();
        w->step[MAKE] += made - t;
        w->step[COPY] += copied - made;
        w->step[RUN] += done - copied;
        w->step[FREE] += freed - done;
        w->spent[UPLOADS] += freed - t;
    }
}

static void *work(void *arg)
{
    struct worker *w = arg;
    int more = 1;

    while (more) {                                              /* pipelines and resources in turn, so that both last to the end */
        more = 0;
        for (unsigned k = 0; k < (nitems ? npipelines / nitems + 1 : 1); k++) {
            const unsigned i = atomic_fetch_add(&next_pipeline, 1);
            const double t = now();

            if (i >= npipelines)
                break;
            pipeline(w, i);
            w->spent[SHADERS] += now() - t;
            more = 1;
        }
        const unsigned i = atomic_fetch_add(&next_item, 1);
        if (i < nitems) {
            resource(w, &items[i], i);
            more = 1;
        }
    }
    return NULL;
}

/* ---- */
static int files(const char *dir, unsigned mib)
{
    uint64_t *block = malloc(MIB);
    char path[4096];

    for (unsigned m = 0; m < mib; ) {
        snprintf(path, sizeof path, "%s/%02u", dir, m / FILE_MIB);
        const int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        for (unsigned end = m + FILE_MIB; m < end; m++) {
            for (uint64_t i = 0; i < MIB / 8; i++)
                block[i] = word(m * (MIB / 8) + i);
            if (fd < 0 || write(fd, block, MIB) != (ssize_t)MIB)
                die(path, errno);
        }
        if (fsync(fd) || close(fd))
            die(path, errno);
    }
    return 0;
}

int main(int argc, char **argv)
{
    char path[4096];

    if (argc == 4 && !strcmp(argv[1], "files"))
        return files(argv[2], (unsigned)atoi(argv[3]));
    for (int p = 0; argc == 8 && p < PARTS; p++)
        if (!strcmp(argv[1], names[p]) || !strcmp(argv[1], "load"))
            want |= 1u << p;
    if (!want) {
        fprintf(stderr, "usage: tb-load files DIR MIB | tb-load disk|cpu|uploads|shaders|load DIR DEVICE THREADS MIB PIPELINES SEED\n");
        return 2;
    }
    const unsigned threads = (unsigned)atoi(argv[4]);
    const uint64_t bytes = strtoull(argv[5], NULL, 0) * MIB * (want == 1u << CPU || want == 1u << UPLOADS ? 8 : 1);      /* these are quick */
    seed = (unsigned)strtoul(argv[7], NULL, 0);
    if (want & 1u << SHADERS)
        npipelines = (unsigned)atoi(argv[6]);
    for (; nfiles < 64 && want & 1u << DISK; nfiles++) {
        snprintf(path, sizeof path, "%s/%02u", argv[2], nfiles);
        if ((fds[nfiles] = open(path, O_RDONLY)) < 0)
            break;
    }
    if (want & 1u << DISK && !nfiles)
        die("no files", errno);
    unsigned char *touched = calloc(nfiles + 1, FILE_MIB * MIB / BLOCK);
    unsigned long blocks = 0;
    items = calloc(bytes / 65536 + 1, sizeof *items);
    for (uint64_t sum = 0; want & ~(1u << SHADERS) && sum < bytes; nitems++) {         /* most resources are small, most bytes in the large ones */
        const uint64_t dice = mix((uint64_t)seed << 32 | nitems);
        const unsigned kind = dice % 10;
        const uint64_t base = kind < 5 ? 64 << 10 : kind < 9 ? 512 << 10 : 2 << 20;
        struct item *const it = &items[nitems];

        it->bytes = (uint32_t)(base + (dice >> 8) % (base / 4096) * 4096);
        it->file = nfiles ? (uint32_t)((dice >> 24) % nfiles) : 0;
        it->offset = (dice >> 32) % ((FILE_MIB * MIB - it->bytes) / 4096) * 4096;
        sum += it->bytes;
        for (uint64_t b = it->offset / BLOCK; nfiles && b <= (it->offset + it->bytes - 1) / BLOCK; b++) {
            unsigned char *const t = &touched[it->file * (FILE_MIB * MIB / BLOCK) + b];

            blocks += !*t;
            *t = 1;
        }
    }
    if (want & (1u << UPLOADS | 1u << SHADERS))
        open_device(argv[3]);
    struct worker *w = calloc(threads, sizeof *w);
    for (unsigned i = 0; i < threads; i++) {
        w[i].raw = malloc(SLOT);
        w[i].own = malloc(SLOT);
        memset(w[i].raw, 1, SLOT);
        memset(w[i].own, 1, SLOT);
        if (device != VK_NULL_HANDLE)
            worker_open(&w[i]);
    }
    const double start = now();
    for (unsigned i = 0; i < threads; i++)
        if (pthread_create(&w[i].thread, NULL, work, &w[i]))
            die("thread", errno);
    double spent[PARTS] = { 0 }, step[STEPS] = { 0 };
    for (unsigned i = 0; i < threads; i++) {
        pthread_join(w[i].thread, NULL);
        for (int p = 0; p < PARTS; p++)
            spent[p] += w[i].spent[p];
        for (int k = 0; k < STEPS; k++)
            step[k] += w[i].step[k];
    }
    printf("{\"part\":\"%s\",\"seconds\":%.3f,\"threads\":%u,\"mib\":%llu,\"resources\":%u,\"pipelines\":%u,\"blocks\":%lu", argv[1], now() - start, threads,
           nitems ? (unsigned long long)(bytes / MIB) : 0, nitems, npipelines, blocks);
    for (int p = 0; p < PARTS; p++)
        printf(",\"%s_s\":%.3f", names[p], spent[p]);
    for (int k = 0; k < STEPS && want & 1u << UPLOADS; k++)
        printf(",\"%s_s\":%.3f", step_names[k], step[k]);
    printf(",\"wrong\":%u}\n", wrong);
    return wrong ? 1 : 0;
}
