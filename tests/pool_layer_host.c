/* The test bed's Vulkan layer (testbed/desktop/layer/tb_pool_layer.c) over lavapipe: whose work holds back whose freed memory?
 *   - One program's work waits for a semaphore nobody signals.  Another program's freed buffers still go, however many it frees.
 *   - Work that runs holds back what is freed meanwhile, also work that had to wait for a semaphore first.
 * pool_layer_host.py builds it and turns the layer on; TB_POOL_STAT is the layer's own count of the bytes in use. */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define BUFFER (1u << 20)
#define FREES 600                       /* the driver waits for the GPU above 256 freed buffers or 256 MiB */
#define VK(call) do { const VkResult r_ = (call); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s: %d\n", #call, r_); exit(2); } } while (0)

struct program { VkDevice device; VkQueue queue; VkCommandPool pool; VkFence fence; };
static VkPhysicalDevice physical;
static const char *step = "start";

static void too_long(int signal)
{
    (void)signal;
    dprintf(1, "FAIL %s: not done after 10 s\n", step);
    _exit(1);
}

static void nap(long ms) { nanosleep(&(struct timespec){ .tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000 }, NULL); }

static uint64_t bytes_in_use(void)
{
    unsigned long long used = 0;
    FILE *f = fopen(getenv("TB_POOL_STAT"), "r");
    if (!f || fscanf(f, "%llu", &used) != 1) { fprintf(stderr, "no TB_POOL_STAT\n"); exit(2); }
    fclose(f);
    return used;
}

static struct program start(void)
{
    struct program p;
    const float one = 1;
    const VkPhysicalDeviceTimelineSemaphoreFeatures timeline = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .timelineSemaphore = VK_TRUE };
    const VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
    const VkDeviceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &timeline, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q };
    const VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK(vkCreateDevice(physical, &info, NULL, &p.device));
    vkGetDeviceQueue(p.device, 0, 0, &p.queue);
    VK(vkCreateCommandPool(p.device, &pool, NULL, &p.pool));
    VK(vkCreateFence(p.device, &fence, NULL, &p.fence));
    return p;
}

static void end(struct program *p)
{
    VK(vkDeviceWaitIdle(p->device));
    vkDestroyFence(p->device, p->fence, NULL);
    vkDestroyCommandPool(p->device, p->pool, NULL);
    vkDestroyDevice(p->device, NULL);
}

static VkDeviceMemory take(struct program *p)
{
    const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = BUFFER };
    VkDeviceMemory memory;
    VK(vkAllocateMemory(p->device, &info, NULL, &memory));
    return memory;
}

/* An empty submission waited for: the layer gives freed buffers back in such calls, as the driver does. */
static void work(struct program *p)
{
    VK(vkQueueSubmit(p->queue, 0, NULL, p->fence));
    VK(vkWaitForFences(p->device, 1, &p->fence, VK_TRUE, UINT64_MAX));
    VK(vkResetFences(p->device, 1, &p->fence));
}

static void check(int good, const char *what)
{
    printf("%s %s\n", good ? "ok  " : "FAIL", what);
    if (!good) exit(1);
}

int main(void)
{
    const VkApplicationInfo application = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
    const VkInstanceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application };
    VkInstance instance;
    uint32_t n = 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    VK(vkCreateInstance(&info, NULL, &instance));
    const VkResult found = vkEnumeratePhysicalDevices(instance, &n, &physical);
    if ((found != VK_SUCCESS && found != VK_INCOMPLETE) || !n) { fprintf(stderr, "no Vulkan device\n"); return 2; }
    struct program waits = start(), other = start();
    signal(SIGALRM, too_long);

    /* a submission that waits for a semaphore, its commands wait for an event; one without either behind it */
    const VkSemaphoreTypeCreateInfo type = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    const VkSemaphoreCreateInfo semaphores = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type };
    const VkEventCreateInfo events = { .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };
    const VkCommandBufferAllocateInfo one = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = waits.pool, .commandBufferCount = 1 };
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSemaphore semaphore;
    VkEvent event;
    VkCommandBuffer commands;
    VK(vkCreateSemaphore(waits.device, &semaphores, NULL, &semaphore));
    VK(vkCreateEvent(waits.device, &events, NULL, &event));
    VK(vkAllocateCommandBuffers(waits.device, &one, &commands));
    VK(vkBeginCommandBuffer(commands, &begin));
    vkCmdWaitEvents(commands, 1, &event, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, NULL, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(commands));
    const uint64_t signalled = 1;
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkTimelineSemaphoreSubmitInfo values = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &signalled };
    const VkSubmitInfo stuck = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &values, .waitSemaphoreCount = 1, .pWaitSemaphores = &semaphore,
                                 .pWaitDstStageMask = &all, .commandBufferCount = 1, .pCommandBuffers = &commands };
    VK(vkQueueSubmit(waits.queue, 1, &stuck, VK_NULL_HANDLE));
    VK(vkQueueSubmit(waits.queue, 0, NULL, waits.fence));

    step = "another program frees its buffers while work waits for a semaphore";
    alarm(10);
    for (int i = 0; i < FREES; i++) vkFreeMemory(other.device, take(&other), NULL);
    work(&other);
    alarm(0);
    check(!bytes_in_use(), step);
    check(vkGetFenceStatus(waits.device, waits.fence) == VK_NOT_READY, "the work still waits");

    step = "once the semaphore is signalled, that work holds back what is freed";
    const VkSemaphoreSignalInfo signal_info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = semaphore, .value = 1 };
    VK(vkSignalSemaphore(waits.device, &signal_info));
    nap(300);
    vkFreeMemory(other.device, take(&other), NULL);
    work(&other);
    check(bytes_in_use() == BUFFER, step);

    step = "the work ends, and the rest goes";
    alarm(10);
    VK(vkSetEvent(waits.device, event));
    VK(vkWaitForFences(waits.device, 1, &waits.fence, VK_TRUE, UINT64_MAX));
    end(&other);
    vkDestroyEvent(waits.device, event, NULL);
    vkDestroySemaphore(waits.device, semaphore, NULL);
    end(&waits);
    alarm(0);
    check(!bytes_in_use(), step);
    vkDestroyInstance(instance, NULL);
    return 0;
}
