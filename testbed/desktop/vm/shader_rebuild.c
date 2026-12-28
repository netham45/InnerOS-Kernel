/* Runs in the guest: what Steam does before a game starts whose shader cache is out of date.  Twelve programs at once, each with a Vulkan device of its own, hold a game's
 * shader modules and build pipelines from them.  Borderlands 4's ended the compositor on v0.1.370: the drivers held more than 2 GiB of Linux's memory, and the compiler got none.
 *   shader_rebuild MIB          MIB of modules in all, 1 MiB each
 * Every program runs each of its pipelines once and compares the number that comes out.  One line of JSON.  Exit status 0: all of them were right.
 * check.py builds it on kvmhost. */
#include <dlfcn.h>
#include <signal.h>
#include <stdatomic.h>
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

#define PROGRAMS 12
#define PIPELINES 8                             /* of each program */
#define WORDS (1u << 18)                        /* of a module */
#define STEPS 300u                              /* x = x * constant ^ constant; with + Mesa 26.2 needs 1.8 GiB for one pipeline */
#define CALLS(X) X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) \
    X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkAllocateMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdDispatch) \
    X(vkCmdPipelineBarrier) X(vkCreateShaderModule) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) X(vkCreateComputePipelines)
#define DECLARE(name) static PFN_##name name;
CALLS(DECLARE)

static struct shared {
    atomic_int modules, holding, built, right, finished;
    char error[128];
} *shared;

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

/* The constants of module `seed`: odd ones multiply. */
static uint32_t constant(uint32_t seed, uint32_t n) { return ((seed * 1000003u + n) * 2654435761u) | 1; }

/* SPIR-V 1.0: a compute shader over the buffer { uint in, out }, and as many constants as fit, as in a game's big shaders.  Returns its words. */
static uint32_t module(uint32_t *w, uint32_t seed)
{
    enum { VOID = 1, FUNCTION, UINT, PAIR, POINTER, UINT_POINTER, DATA, MAIN, LABEL, ZERO, ONE, IN, OUT, FIRST };
    uint32_t n = 5;
#define OP(code, ...) do { const uint32_t a_[] = {__VA_ARGS__}; w[n] = (uint32_t)(sizeof a_ / 4 + 1) << 16 | (code); memcpy(w + n + 1, a_, sizeof a_); n += sizeof a_ / 4 + 1; } while (0)
    OP(17, 1);                                                      /* Capability Shader */
    OP(14, 0, 1);                                                   /* MemoryModel Logical GLSL450 */
    OP(15, 5, MAIN, 0x6e69616d, 0);                                 /* EntryPoint GLCompute "main" */
    OP(16, MAIN, 17, 1, 1, 1);                                      /* LocalSize */
    OP(71, PAIR, 3);                                                /* Decorate BufferBlock, members' offsets, set and binding */
    OP(72, PAIR, 0, 35, 0);
    OP(72, PAIR, 1, 35, 4);
    OP(71, DATA, 34, 0);
    OP(71, DATA, 33, 0);
    w[n++] = 2u << 16 | 19; w[n++] = VOID;
    OP(33, FUNCTION, VOID);
    OP(21, UINT, 32, 0);
    OP(30, PAIR, UINT, UINT);
    OP(32, POINTER, 2, PAIR);                                       /* Uniform */
    OP(32, UINT_POINTER, 2, UINT);
    OP(59, POINTER, DATA, 2);
    OP(43, UINT, ZERO, 0);
    OP(43, UINT, ONE, 1);
    const uint32_t tail = 5 + 2 + 5 + 5 + 4 + 10 * STEPS + 3 + 1 + 1, constants = (WORDS - n - tail) / 4;
    for (uint32_t i = 0; i < constants; i++) OP(43, UINT, FIRST + i, constant(seed, i));
    uint32_t id = FIRST + constants, x = id++;
    OP(54, VOID, MAIN, 0, FUNCTION);
    OP(248, LABEL);
    OP(65, UINT_POINTER, IN, DATA, ZERO);
    OP(65, UINT_POINTER, OUT, DATA, ONE);
    OP(61, UINT, x, IN);
    for (uint32_t i = 0; i < STEPS; i++, id += 2) {
        OP(132, UINT, id, x, FIRST + i * 2);                        /* IMul, IAdd */
        OP(198, UINT, id + 1, id, FIRST + i * 2 + 1);
        x = id + 1;
    }
    OP(62, OUT, x);
    w[n++] = 1u << 16 | 253;                                        /* Return, FunctionEnd */
    w[n++] = 1u << 16 | 56;
    w[0] = 0x07230203; w[1] = 0x10000; w[2] = 0; w[3] = id; w[4] = 0;
    return n;
}

/* Until `what` is `least`; the other programs do their part. */
static void until(const atomic_int *what, int least)
{
    for (const double end = now() + 120; *what < least; usleep(2000))
        if (shared->error[0] || now() > end) die(shared->error[0] ? "another program failed" : "the others did not come", *what);
}

static _Noreturn void program(unsigned number, unsigned modules)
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
    VkPhysicalDeviceMemoryProperties memory;
    VkDevice device;
    VkQueue queue;
    uint32_t n = 16, type = 0;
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
    const VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
    const VkDeviceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q };
    VK(vkCreateDevice(physical, &info, NULL, &device));
    vkGetDeviceQueue(device, 0, 0, &queue);

    /* the numbers: one buffer, a pair for each pipeline */
    const VkBufferCreateInfo buffer_info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256 * PIPELINES, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkBuffer buffer;
    VkMemoryRequirements needs;
    VkDeviceMemory held;
    uint32_t *numbers;
    VK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    vkGetBufferMemoryRequirements(device, buffer, &needs);
    while (type < memory.memoryTypeCount && !(needs.memoryTypeBits >> type & 1 && (memory.memoryTypes[type].propertyFlags & want) == want)) type++;
    if (type == memory.memoryTypeCount) die("no memory type", want);
    const VkMemoryAllocateInfo piece = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = type };
    VK(vkAllocateMemory(device, &piece, NULL, &held));
    VK(vkBindBufferMemory(device, buffer, held, 0));
    VK(vkMapMemory(device, held, 0, VK_WHOLE_SIZE, 0, (void **)&numbers));
    const VkDescriptorSetLayoutBinding slot = { .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
    const VkDescriptorSetLayoutCreateInfo set_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &slot };
    VkDescriptorSetLayout set_layout;
    VK(vkCreateDescriptorSetLayout(device, &set_info, NULL, &set_layout));
    const VkPipelineLayoutCreateInfo layout_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout };
    VkPipelineLayout layout;
    VK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
    const VkDescriptorPoolSize size = { slot.descriptorType, 1 };
    const VkDescriptorPoolCreateInfo sets_info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size };
    VkDescriptorPool sets;
    VK(vkCreateDescriptorPool(device, &sets_info, NULL, &sets));
    const VkDescriptorSetAllocateInfo set_one = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = sets, .descriptorSetCount = 1, .pSetLayouts = &set_layout };
    VkDescriptorSet set;
    VK(vkAllocateDescriptorSets(device, &set_one, &set));
    const VkDescriptorBufferInfo range = { buffer, 0, 8 };
    const VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1, .descriptorType = slot.descriptorType, .pBufferInfo = &range };
    vkUpdateDescriptorSets(device, 1, &write, 0, NULL);

    /* the modules, all of them kept */
    uint32_t *code = malloc(WORDS * 4);
    VkShaderModule built_from[PIPELINES];
    for (unsigned i = 0; i < modules; i++) {
        const VkShaderModuleCreateInfo made = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = module(code, number << 16 | i) * 4, .pCode = code };
        VkShaderModule kept;
        VK(vkCreateShaderModule(device, &made, NULL, &kept));
        if (i < PIPELINES) built_from[i] = kept;
        shared->modules++;
    }
    VK(vkQueueWaitIdle(queue));
    shared->holding++;
    until(&shared->holding, PROGRAMS);

    VkPipeline pipelines[PIPELINES];
    for (unsigned i = 0; i < PIPELINES; i++) {
        const VkComputePipelineCreateInfo made = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout, .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = built_from[i], .pName = "main" } };
        VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &made, NULL, &pipelines[i]));
        shared->built++;
    }
    const VkCommandPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    const VkMemoryBarrier seen = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    VkCommandPool pool;
    VkCommandBuffer commands;
    VK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo single = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 };
    VK(vkAllocateCommandBuffers(device, &single, &commands));
    VK(vkBeginCommandBuffer(commands, &begin));
    for (uint32_t i = 0; i < PIPELINES; i++) {
        const uint32_t at = i * 256;
        numbers[at / 4] = number * 100 + i;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[i]);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 1, &at);
        vkCmdDispatch(commands, 1, 1, 1);
    }
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &seen, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(commands));
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands };
    VK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(queue));
    for (uint32_t i = 0; i < PIPELINES; i++) {
        uint32_t x = number * 100 + i;
        for (uint32_t k = 0; k < STEPS; k++) x = x * constant(number << 16 | i, k * 2) ^ constant(number << 16 | i, k * 2 + 1);
        shared->right += numbers[i * 64 + 1] == x;
    }
    shared->finished++;
    until(&shared->finished, PROGRAMS);
    _exit(0);
}

int main(int argc, char **argv)
{
    const unsigned mib = argc > 1 ? (unsigned)atoi(argv[1]) : 2400;
    int failed = 0;
    shared = mmap(NULL, sizeof *shared, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    const double start = now();
    for (unsigned i = 0; i < PROGRAMS; i++)
        if (!fork()) program(i, mib / PROGRAMS);
    for (int i = 0, status; i < PROGRAMS; i++) failed += wait(&status) < 0 || status != 0;
    printf("{\"module_mib\": %d, \"pipelines\": %d, \"right\": %d, \"programs_failed\": %d, \"seconds\": %.1f, \"error\": \"%s\"}\n", shared->modules, shared->built, shared->right, failed,
           now() - start, shared->error);
    return failed || shared->right != PROGRAMS * PIPELINES;
}
