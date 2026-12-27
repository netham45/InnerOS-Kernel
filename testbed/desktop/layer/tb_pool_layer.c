/* Test-bed Vulkan layer: the console's direct-memory pool, scaled down.
 *
 * Loaded under gpud (Venus vkr and Zink use the same loader), it refuses any
 * vkAllocateMemory that would take the process's host allocations past
 * TB_POOL_CAP_MIB, the way RADV fails when the PS5 direct pool is used up.
 * Imports of memory that already exists are not host allocations and are not
 * counted: host-pointer imports (guest pages) and fd imports (memory exported
 * by another allocation of this process, counted there).
 *
 * Exportable allocations are made the way the console's direct memory is: raw
 * pages a second mapping sees at offset 0. lavapipe's own opaque fd carries a
 * private header and cannot be mapped raw (gpu-server patch 0092 says so), so
 * the layer backs every exportable allocation with an anonymous shared-memory
 * object imported as host memory, and vkGetMemoryFdKHR hands out that object
 * (the core maps it into the guest's host-visible region). An fd import of
 * such an object maps it and imports the mapping.
 *
 * Freed memory goes the way it goes on the console: the functions that hold it back until the GPU has passed the work before its free, and
 * then tell gpud ("retired", Mesa patches 0060 and 0199), are the PS5 RADV's own, compiled from the Mesa tree under test (radv_retire.inc,
 * made by radv_retire.py). The layer supplies what they stand on: the one queue the console has for the whole process, and how far it is,
 * read from a fence behind every submission. As there, work is on that queue only once its semaphores are signalled: until then the Vulkan
 * runtime keeps it, and no other program waits for it. Simpler than the console: lavapipe's own pages of a freed allocation go at once, only its
 * bytes stay counted here; the GPU's progress is lavapipe's; a queue is never lost.
 * PS5WL_VULKAN_LIBRARY names this file, so that gpud finds ps5wl_radv_reap_retired and ps5wl_radv_memory_move (it links the loader for the rest).
 * Its test is tests/pool_layer_host.py.
 *
 * TB_POOL_STAT names a file rewritten at every change:
 *   used_bytes cap_bytes peak_bytes failed_allocs live_allocs host_pointer_imports host_pointer_import_bytes
 * (the last two: imports of memory the host did not allocate here, i.e. guest pages; count so far and bytes live)
 * Every refused allocation is reported on stderr (gpud.log). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define LAYER_NAME "VK_LAYER_TESTBED_pool"
#define EXPORT __attribute__((visibility("default")))

struct inst { void *key; VkInstance handle; PFN_vkGetInstanceProcAddr gipa; PFN_vkDestroyInstance destroy; };
struct ps5wl_moved { const void *va; uint64_t bytes; };         /* gpud's (gpu-server/include/ps5wl_gpu_guest.h) */
struct dev {
    void *key; VkDevice handle; PFN_vkGetDeviceProcAddr gdpa; PFN_vkDestroyDevice destroy;
    PFN_vkAllocateMemory alloc; PFN_vkFreeMemory free_memory; uint32_t memory_types;
    PFN_vkGetMemoryFdKHR get_fd; PFN_vkGetMemoryFdPropertiesKHR get_fd_properties;
    PFN_vkQueueSubmit submit; PFN_vkQueueSubmit2 submit2; PFN_vkCreateFence create_fence; PFN_vkDestroyFence destroy_fence;
    PFN_vkGetFenceStatus fence_status; PFN_vkWaitForFences wait_fences; PFN_vkWaitSemaphores wait_semaphores;
    PFN_vkGetSemaphoreCounterValue counter_value; PFN_vkSignalSemaphore signal; PFN_vkQueueWaitIdle queue_idle; PFN_vkDeviceWaitIdle device_idle;
    PFN_vkCreateImage create_image; PFN_vkDestroyImage destroy_image; PFN_vkGetImageMemoryRequirements image_needs;
    PFN_vkGetImageMemoryRequirements2 image_needs2; PFN_vkGetDeviceImageMemoryRequirements device_image_needs;
};
/* fd/map: the shared-memory object and its mapping behind a raw (direct) allocation or an fd import of one. */
struct mem { uint64_t handle; VkDevice device; uint64_t size; uint64_t imported; int fd; void *map; uint64_t map_bytes; dev_t st_dev; ino_t st_ino;
             const void *pointer; };
/* A submission's marker: a fence of its own behind it (null once it was seen signalled), and one behind its waits if it has any. */
struct marker { struct marker *next; VkDevice device; VkQueue vk_queue; uint64_t seq; VkFence waited, fence; };

/* gpud's (gpu-server/include/ps5wl_gpu_guest.h); weak: other programs load this layer too. */
extern void ps5wl_host_pointer_imported(const void *pointer, uint64_t bytes) __attribute__((weak));
extern void ps5wl_host_pointer_retired(const void *pointer, uint64_t bytes) __attribute__((weak));

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct inst insts[64];
static struct dev devs[256];
static struct mem *mems;
static size_t mem_count, mem_cap;
static uint64_t used, peak, cap_bytes = UINT64_MAX, failed, host_imports, imported_bytes;
static int stat_fd = -1;
static int configured;
static struct marker *markers, **markers_tail = &markers;      /* on the console's queue, oldest first */
static struct marker *waiting, **waiting_tail = &waiting;      /* not on it yet, oldest first */

static void *key_of(const void *handle) { return *(void *const *)handle; }
static uint64_t page_round(uint64_t bytes) { return (bytes + 4095) & ~(uint64_t)4095; }

static void configure(void)
{
    if (configured)
        return;
    configured = 1;
    const char *cap = getenv("TB_POOL_CAP_MIB");
    if (cap && *cap)
        cap_bytes = strtoull(cap, NULL, 0) << 20;
    const char *path = getenv("TB_POOL_STAT");
    if (path && *path)
        stat_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
}

static void publish(void)
{
    if (stat_fd < 0)
        return;
    char line[160];
    int n = snprintf(line, sizeof(line), "%" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %zu %" PRIu64 " %" PRIu64 "\n",
                     used, cap_bytes, peak, failed, mem_count, host_imports, imported_bytes);
    if (pwrite(stat_fd, line, (size_t)n, 0) == n)
        (void)ftruncate(stat_fd, n);
}

static struct inst *find_inst(void *key)
{
    for (size_t i = 0; i < sizeof(insts) / sizeof(insts[0]); i++)
        if (insts[i].key == key)
            return &insts[i];
    return NULL;
}

static struct dev *find_dev(void *key)
{
    for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); i++)
        if (devs[i].key == key)
            return &devs[i];
    return NULL;
}

static int find_direct_fd(int fd)
{
    struct stat st;
    if (fstat(fd, &st))
        return -1;
    for (size_t i = 0; i < mem_count; i++)
        if (mems[i].fd >= 0 && mems[i].st_dev == st.st_dev && mems[i].st_ino == st.st_ino)
            return (int)i;
    return -1;
}

static int exportable(const void *next)
{
    for (const VkBaseInStructure *s = next; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO &&
            (((const VkExportMemoryAllocateInfo *)s)->handleTypes &
             (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT | VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)))
            return 1;
    return 0;
}

static const VkImportMemoryFdInfoKHR *fd_import(const void *next)
{
    for (const VkBaseInStructure *s = next; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR && ((const VkImportMemoryFdInfoKHR *)s)->handleType)
            return (const void *)s;
    return NULL;
}

static const void *host_pointer_import(const void *next)
{
    for (const VkBaseInStructure *s = next; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT)
            return ((const VkImportMemoryHostPointerInfoEXT *)s)->pHostPointer;
    return NULL;
}

/* ---- what the driver's functions below stand on ---- */
typedef pthread_mutex_t simple_mtx_t;
#define simple_mtx_lock pthread_mutex_lock
#define simple_mtx_unlock pthread_mutex_unlock
#define OS_TIMEOUT_INFINITE UINT64_MAX
struct radv_ps5_memory { void *cpu; uint64_t bytes; bool window_replay; };
struct radv_ps5_bo {
    struct radv_ps5_memory memory;
    void *ws;
    bool imported, retire_sparse;
    uint64_t retire_seq;
    struct radv_ps5_bo *retire_next;
};
struct radv_ps5_queue {
    simple_mtx_t submit_lock, deferred_lock;
    uint64_t submitted_seq, completed_seq;
    struct radv_ps5_bo *deferred_first, *deferred_last;
    unsigned deferred_count;
    uint64_t deferred_bytes;
    bool lost;
    uint64_t tess_factor_ring_va;
    uint32_t tess_factor_ring_size;
};
#define RADV_PS5_MAX_QUEUES 1
static struct radv_ps5_queue queue = { .submit_lock = PTHREAD_MUTEX_INITIALIZER, .deferred_lock = PTHREAD_MUTEX_INITIALIZER };
static struct radv_ps5_queue *radv_ps5_queues[RADV_PS5_MAX_QUEUES] = { &queue };
static simple_mtx_t radv_ps5_queues_lock = PTHREAD_MUTEX_INITIALIZER;
/* The driver's counters of its waits, not kept here. */
static struct { unsigned defer_waiting; } ps5m_obj;
#define ps5m_store(counter, value) ((void)(value))
#define ps5m_add(counter, value) ((void)(value))
#define ps5m_max(counter, value) ((void)(value))

static uint64_t os_time_get_nano(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

/* A submission is on the console's queue from now on; both locks are held. */
static void enqueue(struct marker *m)
{
    m->next = NULL;
    m->seq = ++queue.submitted_seq;
    *markers_tail = m;
    markers_tail = &m->next;
}

static bool waits_in(const struct marker *end, VkQueue vk_queue)
{
    for (const struct marker *m = waiting; m != end; m = m->next)
        if (m->vk_queue == vk_queue)
            return true;
    return false;
}

/* The submissions whose waits are over, and those behind them in their Vulkan queue; both locks are held. */
static void enqueue_ready(void)
{
    for (struct marker **at = &waiting; *at;) {
        struct marker *m = *at;
        struct dev *d = find_dev(key_of(m->device));
        if (waits_in(m, m->vk_queue) || (m->waited && d->fence_status(m->device, m->waited) != VK_SUCCESS)) {
            at = &m->next;
            continue;
        }
        d->destroy_fence(m->device, m->waited, NULL);
        *at = m->next;
        if (!*at)
            waiting_tail = at;
        enqueue(m);
    }
}

/* Before a buffer is given to radv_ps5_queue_defer_bo: what runs by now is before its free. */
static void see_ready(void)
{
    pthread_mutex_lock(&queue.submit_lock);
    pthread_mutex_lock(&lock);
    enqueue_ready();
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&queue.submit_lock);
}

static uint64_t see_finished(struct radv_ps5_queue *q)
{
    pthread_mutex_lock(&lock);
    for (struct marker *m = markers; m; m = m->next) {
        struct dev *d = m->fence ? find_dev(key_of(m->device)) : NULL;
        if (d && d->fence_status(m->device, m->fence) == VK_SUCCESS) {
            d->destroy_fence(m->device, m->fence, NULL);
            m->fence = VK_NULL_HANDLE;
        }
    }
    while (markers && !markers->fence) {
        struct marker *m = markers;
        q->completed_seq = m->seq;
        markers = m->next;
        if (!markers)
            markers_tail = &markers;
        free(m);
    }
    const uint64_t completed = q->completed_seq;
    pthread_mutex_unlock(&lock);
    return completed;
}

/* The newest submission before which every one has finished. */
static uint64_t radv_ps5_queue_poll(struct radv_ps5_queue *q)
{
    see_ready();
    return see_finished(q);
}

/* gpud puts other pages behind addresses of imports, while the queue stands still (Mesa patch 0224). The driver keeps later submissions back; here they wait for the lock, and
 * so does a vkSignalSemaphore. Work that waits for a semaphore is lavapipe's already and starts when that is signalled, by the work before it at the latest: such work has
 * 10 ms to start and be seen. */
EXPORT int ps5wl_radv_memory_move(const struct ps5wl_moved *moved, uint32_t count, uint64_t timeout_ns, int (*move)(void *data, int back), void *data);
EXPORT int ps5wl_radv_memory_move(const struct ps5wl_moved *moved, uint32_t count, uint64_t timeout_ns, int (*move)(void *data, int back), void *data)
{
    const struct timespec nap = { .tv_nsec = 200000 };
    const uint64_t until = os_time_get_nano() + timeout_ns;
    int rc = EAGAIN;
    (void)moved, (void)count;       /* there is no other address for these pages */
    pthread_mutex_lock(&queue.submit_lock);
    for (uint64_t now = os_time_get_nano(), rest = now; now < until; nanosleep(&nap, NULL), now = os_time_get_nano()) {
        pthread_mutex_lock(&lock);
        enqueue_ready();
        const bool more = waiting != NULL;
        pthread_mutex_unlock(&lock);
        if (see_finished(&queue) < queue.submitted_seq) {
            rest = now;
            continue;
        }
        if (more && now - rest < 10000000)
            continue;
        rc = move(data, 0);
        break;
    }
    pthread_mutex_unlock(&queue.submit_lock);
    return rc;
}

static bool radv_ps5_queue_wait_seq(struct radv_ps5_queue *q, uint64_t seq, uint64_t timeout)
{
    const struct timespec nap = { .tv_nsec = 200000 };
    (void)timeout;                  /* the driver's only wait here has none */
    while (radv_ps5_queue_poll(q) < seq)
        nanosleep(&nap, NULL);
    return true;
}

/* The driver gives its own memory back to the pool here. */
static void radv_ps5_memory_free(struct radv_ps5_memory *memory)
{
    pthread_mutex_lock(&lock);
    used -= memory->bytes;
    publish();
    pthread_mutex_unlock(&lock);
}

/* Sparse buffers are not made through this layer. */
static bool radv_ps5_vrange_release(struct radv_ps5_memory *memory) { (void)memory; abort(); }
static void radv_ps5_device_lost_mark(void *ws) { (void)ws; abort(); }
/* Nor imports at a second address in the 32-bit window (descriptor heaps): lavapipe has no 32-bit pointers, so the owner's pointer is the only one. */
static inline void *radv_ps5_memory_owner_pointer(const struct radv_ps5_memory *memory) { return memory->cpu; }
static inline void radv_ps5_memory_release_window(const struct radv_ps5_memory *memory) { (void)memory; abort(); }

EXPORT void ps5wl_radv_reap_retired(void);
#include "radv_retire.inc"

/* The physical extent behind an allocation, for the export of screen images: as on the console when Linux gave the image one piece of memory.
 * Here a guest's piece is scattered over the VM's memory, so its extent is its address in this process, and bed/sony.c maps that. Whether
 * Linux really gave one piece is seen in the guest (PIECES in vm/run.py). A program finds this only with the layer preloaded. */
EXPORT int ps5wl_radv_memory_direct(VkDeviceMemory memory, uint64_t *physical, uint64_t *size);
EXPORT int ps5wl_radv_memory_direct(VkDeviceMemory memory, uint64_t *physical, uint64_t *size)
{
    int rc = -1;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < mem_count && rc; i++) {
        if (mems[i].handle != (uint64_t)(uintptr_t)memory || !mems[i].pointer) continue;
        *physical = (uint64_t)(uintptr_t)mems[i].pointer;
        *size = mems[i].imported;
        rc = 0;
    }
    pthread_mutex_unlock(&lock);
    return rc;
}

static VkFence new_fence(struct dev *d)
{
    const VkFenceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    if (d->create_fence(d->handle, &info, NULL, &fence) != VK_SUCCESS) {
        fprintf(stderr, "tbpool: no fence for a submission\n");
        abort();
    }
    return fence;
}

/* The marker behind a submission just made (waited: the fence behind its waits); the caller holds the queue's submit lock, as the driver does
 * around a submission. */
static void mark_submission(struct dev *d, VkQueue vk_queue, VkFence waited)
{
    struct marker *m = calloc(1, sizeof(*m));
    if (!m)
        abort();
    *m = (struct marker){ .device = d->handle, .vk_queue = vk_queue, .waited = waited, .fence = new_fence(d) };
    if (d->submit(vk_queue, 0, NULL, m->fence) != VK_SUCCESS) {
        fprintf(stderr, "tbpool: no marker for a submission\n");
        abort();
    }
    pthread_mutex_lock(&lock);
    if (waited || waits_in(NULL, vk_queue)) {
        *waiting_tail = m;
        waiting_tail = &m->next;
    } else {
        enqueue(m);
    }
    pthread_mutex_unlock(&lock);
}

static struct dev *dev_of(const void *handle)
{
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(handle));
    pthread_mutex_unlock(&lock);
    return d;
}

/* ---- how large the console's images are ----
 * RADV lays a tiled image out in 64 KiB blocks (4 KiB ones when it is smaller than that): its size and alignment are whole blocks, and the
 * compositor refuses a screen buffer with less than 16 KiB. lavapipe's are packed to the byte. Linear images stay as they are. */
#define IMAGE_BUCKETS 1024
struct image { struct image *next; VkImage handle; };
static struct image *tiled[IMAGE_BUCKETS];
static pthread_mutex_t tiled_lock = PTHREAD_MUTEX_INITIALIZER;

static struct image **tiled_at(VkImage image)
{
    struct image **at = &tiled[((uintptr_t)image >> 4) % IMAGE_BUCKETS];
    while (*at && (*at)->handle != image)
        at = &(*at)->next;
    return at;
}

static void tiled_needs(VkMemoryRequirements *needs)
{
    const VkDeviceSize block = needs->size >= 65536 ? 65536 : 4096;
    if (needs->alignment < block)
        needs->alignment = block;
    needs->size = (needs->size + block - 1) & ~(block - 1);
}

static bool is_tiled(VkImage image)
{
    pthread_mutex_lock(&tiled_lock);
    const bool yes = *tiled_at(image) != NULL;
    pthread_mutex_unlock(&tiled_lock);
    return yes;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_CreateImage(VkDevice device, const VkImageCreateInfo *info, const VkAllocationCallbacks *a, VkImage *image)
{
    const VkResult result = dev_of(device)->create_image(device, info, a, image);
    if (result == VK_SUCCESS && info->tiling == VK_IMAGE_TILING_OPTIMAL) {
        struct image *entry = calloc(1, sizeof(*entry));
        if (!entry)
            abort();
        entry->handle = *image;
        pthread_mutex_lock(&tiled_lock);
        *tiled_at(*image) = entry;
        pthread_mutex_unlock(&tiled_lock);
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL tb_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks *a)
{
    pthread_mutex_lock(&tiled_lock);
    struct image **at = tiled_at(image), *entry = *at;
    if (entry)
        *at = entry->next;
    pthread_mutex_unlock(&tiled_lock);
    free(entry);
    dev_of(device)->destroy_image(device, image, a);
}

static VKAPI_ATTR void VKAPI_CALL tb_GetImageMemoryRequirements(VkDevice device, VkImage image, VkMemoryRequirements *needs)
{
    dev_of(device)->image_needs(device, image, needs);
    if (is_tiled(image))
        tiled_needs(needs);
}

static VKAPI_ATTR void VKAPI_CALL tb_GetImageMemoryRequirements2(VkDevice device, const VkImageMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *needs)
{
    dev_of(device)->image_needs2(device, info, needs);
    if (is_tiled(info->image))
        tiled_needs(&needs->memoryRequirements);
}

static VKAPI_ATTR void VKAPI_CALL tb_GetDeviceImageMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements *info, VkMemoryRequirements2 *needs)
{
    dev_of(device)->device_image_needs(device, info, needs);
    if (info->pCreateInfo->tiling == VK_IMAGE_TILING_OPTIMAL)
        tiled_needs(&needs->memoryRequirements);
}

/* Each part goes on its own, its waits in front of it with a fence behind them: that tells when the part reaches the console's queue. */
static VKAPI_ATTR VkResult VKAPI_CALL tb_QueueSubmit(VkQueue vk_queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
    struct dev *d = dev_of(vk_queue);
    VkResult result = VK_SUCCESS;
    pthread_mutex_lock(&queue.submit_lock);
    for (uint32_t i = 0; result == VK_SUCCESS && (i < count || !i); i++) {
        VkSubmitInfo work = count ? infos[i] : (VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
        VkFence waited = VK_NULL_HANDLE;
        if (work.waitSemaphoreCount) {
            const VkSubmitInfo waits = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = work.pNext /* the values */,
                                         .waitSemaphoreCount = work.waitSemaphoreCount, .pWaitSemaphores = work.pWaitSemaphores, .pWaitDstStageMask = work.pWaitDstStageMask };
            waited = new_fence(d);
            result = d->submit(vk_queue, 1, &waits, waited);
            work.waitSemaphoreCount = 0;
            if (result != VK_SUCCESS) {
                d->destroy_fence(d->handle, waited, NULL);
                break;
            }
        }
        result = d->submit(vk_queue, count ? 1 : 0, &work, i + 1 >= count ? fence : VK_NULL_HANDLE);
        if (result == VK_SUCCESS || waited)
            mark_submission(d, vk_queue, waited);
    }
    pthread_mutex_unlock(&queue.submit_lock);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_QueueSubmit2(VkQueue vk_queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
    struct dev *d = dev_of(vk_queue);
    VkResult result = VK_SUCCESS;
    pthread_mutex_lock(&queue.submit_lock);
    for (uint32_t i = 0; result == VK_SUCCESS && (i < count || !i); i++) {
        VkSubmitInfo2 work = count ? infos[i] : (VkSubmitInfo2){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
        VkFence waited = VK_NULL_HANDLE;
        if (work.waitSemaphoreInfoCount) {
            const VkSubmitInfo2 waits = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = work.waitSemaphoreInfoCount,
                                          .pWaitSemaphoreInfos = work.pWaitSemaphoreInfos };
            waited = new_fence(d);
            result = d->submit2(vk_queue, 1, &waits, waited);
            work.waitSemaphoreInfoCount = 0;
            if (result != VK_SUCCESS) {
                d->destroy_fence(d->handle, waited, NULL);
                break;
            }
        }
        result = d->submit2(vk_queue, count ? 1 : 0, &work, i + 1 >= count ? fence : VK_NULL_HANDLE);
        if (result == VK_SUCCESS || waited)
            mark_submission(d, vk_queue, waited);
    }
    pthread_mutex_unlock(&queue.submit_lock);
    return result;
}

/* The calls in which the driver gives freed buffers back: every wait on a sync object that finds it signalled (radv_ps5_sync_wait_many;
 * a status or counter query is such a wait with no time to wait) and the idle waits (radv_ps5_ctx_wait_idle). */
#define REAPING(name, field, parameters, ...)                                          \
    static VKAPI_ATTR VkResult VKAPI_CALL tb_##name parameters                         \
    {                                                                                  \
        const VkResult result = dev_of(object)->field(object, ##__VA_ARGS__);          \
        if (result == VK_SUCCESS)                                                      \
            radv_ps5_queue_reap_bos(&queue);                                           \
        return result;                                                                 \
    }
REAPING(WaitForFences, wait_fences, (VkDevice object, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout), count, fences, all, timeout)
REAPING(GetFenceStatus, fence_status, (VkDevice object, VkFence fence), fence)
REAPING(WaitSemaphores, wait_semaphores, (VkDevice object, const VkSemaphoreWaitInfo *info, uint64_t timeout), info, timeout)
REAPING(GetSemaphoreCounterValue, counter_value, (VkDevice object, VkSemaphore semaphore, uint64_t *value), semaphore, value)
REAPING(QueueWaitIdle, queue_idle, (VkQueue object))
REAPING(DeviceWaitIdle, device_idle, (VkDevice object))

static VKAPI_ATTR VkResult VKAPI_CALL tb_SignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo *info)
{
    pthread_mutex_lock(&queue.submit_lock);
    const VkResult result = dev_of(device)->signal(device, info);
    pthread_mutex_unlock(&queue.submit_lock);
    return result;
}

static void record(VkDevice device, VkDeviceMemory memory, uint64_t size, uint64_t imported, int fd, void *map, uint64_t map_bytes, const void *pointer)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (fd >= 0)
        fstat(fd, &st);
    if (mem_count == mem_cap) {
        mem_cap = mem_cap ? mem_cap * 2 : 1024;
        mems = realloc(mems, mem_cap * sizeof(*mems));
    }
    imported_bytes += imported;
    mems[mem_count++] = (struct mem){ (uint64_t)(uintptr_t)memory, device, size, imported, fd, map, map_bytes, st.st_dev, st.st_ino, pointer };
}

/* An exportable allocation (direct) or an fd import of one (ours): a shared-memory mapping imported as host memory. */
static VkResult raw_allocate(PFN_vkAllocateMemory next, VkDevice device, const VkMemoryAllocateInfo *info,
                             const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory, int direct, int import_fd,
                             int *fd_out, void **map_out, uint64_t *bytes_out)
{
    uint64_t bytes = page_round(info->allocationSize);
    int fd = import_fd;
    if (direct) {
#ifdef SHM_ANON
        fd = shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
#else
        fd = memfd_create("tb-pool", MFD_CLOEXEC);
#endif
        if (fd < 0)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        if (ftruncate(fd, (off_t)bytes)) {
            close(fd);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        if (direct)
            close(fd);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkMemoryAllocateFlagsInfo flags = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO };
    int have_flags = 0;
    for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
            flags = *(const VkMemoryAllocateFlagsInfo *)s;
            flags.pNext = NULL;
            have_flags = 1;
        }
    VkImportMemoryHostPointerInfoEXT host = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext = have_flags ? &flags : NULL, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = map };
    VkMemoryAllocateInfo raw = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &host,
        .allocationSize = bytes, .memoryTypeIndex = info->memoryTypeIndex };
    VkResult result = next(device, &raw, callbacks, memory);
    if (result != VK_SUCCESS) {
        munmap(map, bytes);
        if (direct)
            close(fd);
        return result;
    }
    if (!direct) {
        close(fd);                  /* a successful fd import owns the descriptor */
        fd = -1;
    }
    *fd_out = fd;
    *map_out = map;
    *bytes_out = bytes;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                                        const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory)
{
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(device));
    PFN_vkAllocateMemory next = d->alloc;
    const VkImportMemoryFdInfoKHR *fd_in = fd_import(info->pNext);
    int ours = fd_in ? find_direct_fd(fd_in->fd) : -1;
    const void *pointer = host_pointer_import(info->pNext);
    int import = pointer ? 2 : fd_in ? 1 : 0;
    int direct = !import && exportable(info->pNext);
    uint64_t size = info->allocationSize;
    if (!import) {
        if (used + size > cap_bytes) {
            failed++;
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            fprintf(stderr, "tbpool: refused %" PRIu64 " bytes at %lld.%03ld: used %" PRIu64 " cap %" PRIu64 " failed %" PRIu64 "\n",
                    size, (long long)now.tv_sec, now.tv_nsec / 1000000, used, cap_bytes, failed);
            publish();
            pthread_mutex_unlock(&lock);
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        used += size;               /* reserved before the call: concurrent allocations cannot overshoot */
        if (used > peak)
            peak = used;
    }
    pthread_mutex_unlock(&lock);

    int fd = -1;
    void *map = NULL;
    uint64_t map_bytes = 0;
    VkResult result = direct || ours >= 0 ?
        raw_allocate(next, device, info, callbacks, memory, direct, direct ? -1 : fd_in->fd, &fd, &map, &map_bytes) :
        next(device, info, callbacks, memory);
    if (result != VK_SUCCESS)
        fprintf(stderr, "tbpool: allocation of %" PRIu64 " bytes (type %u, %s) failed: %d\n", size, info->memoryTypeIndex,
                direct ? "raw export" : ours >= 0 ? "fd import of raw" : import == 2 ? "host-pointer import" : import ? "fd import" : "plain",
                result);

    pthread_mutex_lock(&lock);
    if (result != VK_SUCCESS) {
        if (!import)
            used -= size;
    } else {
        if (import == 2)
            host_imports++;
        record(device, *memory, import ? 0 : size, import == 2 ? size : 0, fd, map, map_bytes, pointer);
    }
    publish();
    pthread_mutex_unlock(&lock);
    if (result == VK_SUCCESS && pointer && ps5wl_host_pointer_imported)
        ps5wl_host_pointer_imported(pointer, size);
    return result;
}

/* Takes an allocation off the table (lock held): what the driver's buffer of it was, for radv_ps5_queue_defer_bo once the lock is let go. */
static struct radv_ps5_bo *forget(size_t i)
{
    struct radv_ps5_bo *bo = NULL;
    if (mems[i].size || mems[i].pointer) {      /* not an fd import: that is another buffer's memory */
        bo = calloc(1, sizeof(*bo));
        if (!bo)
            abort();
        bo->imported = mems[i].pointer != NULL;
        bo->memory = (struct radv_ps5_memory){ (void *)(uintptr_t)mems[i].pointer, bo->imported ? mems[i].imported : mems[i].size, false };
    }
    imported_bytes -= mems[i].imported;
    if (mems[i].map)
        munmap(mems[i].map, mems[i].map_bytes);
    if (mems[i].fd >= 0)
        close(mems[i].fd);
    mems[i] = mems[--mem_count];
    return bo;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_GetMemoryFdKHR(VkDevice device, const VkMemoryGetFdInfoKHR *info, int *fd)
{
    int ours = 0, out = -1;
    pthread_mutex_lock(&lock);
    PFN_vkGetMemoryFdKHR next = find_dev(key_of(device))->get_fd;
    for (size_t i = 0; i < mem_count; i++)
        if (mems[i].device == device && mems[i].handle == (uint64_t)(uintptr_t)info->memory && mems[i].fd >= 0) {
            ours = 1;
            out = fcntl(mems[i].fd, F_DUPFD_CLOEXEC, 0);
        }
    pthread_mutex_unlock(&lock);
    if (!ours)
        return next(device, info, fd);
    if (out < 0)
        return VK_ERROR_TOO_MANY_OBJECTS;
    *fd = out;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_GetMemoryFdPropertiesKHR(VkDevice device, VkExternalMemoryHandleTypeFlagBits type, int fd,
                                                                  VkMemoryFdPropertiesKHR *properties)
{
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(device));
    uint32_t types = d->memory_types;
    PFN_vkGetMemoryFdPropertiesKHR next = d->get_fd_properties;
    int ours = find_direct_fd(fd);
    pthread_mutex_unlock(&lock);
    if (ours < 0)
        return next(device, type, fd, properties);
    properties->memoryTypeBits = types;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL tb_FreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *callbacks)
{
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(device));
    PFN_vkFreeMemory next = d->free_memory;
    struct radv_ps5_bo *bo = NULL;
    if (memory != VK_NULL_HANDLE)
        for (size_t i = 0; i < mem_count; i++)
            if (mems[i].device == device && mems[i].handle == (uint64_t)(uintptr_t)memory) {
                bo = forget(i);
                break;
            }
    publish();
    pthread_mutex_unlock(&lock);
    next(device, memory, callbacks);
    if (bo) {
        see_ready();
        radv_ps5_queue_defer_bo(&queue, bo);
    }
}

static VKAPI_ATTR void VKAPI_CALL tb_DestroyDevice(VkDevice device, const VkAllocationCallbacks *callbacks)
{
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(device));
    PFN_vkDestroyDevice next = d->destroy;
    /* A context torn down without freeing its memory: the driver releases it with the device. */
    struct radv_ps5_bo *left = NULL;
    for (size_t i = mem_count; i-- > 0;)
        if (mems[i].device == device) {
            struct radv_ps5_bo *bo = forget(i);
            if (bo) {
                bo->retire_next = left;
                left = bo;
            }
        }
    pthread_mutex_unlock(&lock);
    see_ready();
    while (left) {
        struct radv_ps5_bo *bo = left;
        left = bo->retire_next;
        radv_ps5_queue_defer_bo(&queue, bo);
    }
    d->device_idle(device);
    radv_ps5_queue_reap_bos(&queue);        /* the device is idle: every fence of its markers goes */
    pthread_mutex_lock(&lock);
    d->key = NULL;
    publish();
    pthread_mutex_unlock(&lock);
    next(device, callbacks);
}

static VkLayerInstanceCreateInfo *instance_link(const VkInstanceCreateInfo *info)
{
    for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
            ((const VkLayerInstanceCreateInfo *)s)->function == VK_LAYER_LINK_INFO)
            return (VkLayerInstanceCreateInfo *)s;
    return NULL;
}

static VkLayerDeviceCreateInfo *device_link(const VkDeviceCreateInfo *info)
{
    for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
            ((const VkLayerDeviceCreateInfo *)s)->function == VK_LAYER_LINK_INFO)
            return (VkLayerDeviceCreateInfo *)s;
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *callbacks,
                                                        VkInstance *instance)
{
    VkLayerInstanceCreateInfo *link = instance_link(info);
    if (!link)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkResult result = create(info, callbacks, instance);
    if (result != VK_SUCCESS)
        return result;
    pthread_mutex_lock(&lock);
    configure();
    struct inst *slot = find_inst(NULL);
    if (!slot) {
        pthread_mutex_unlock(&lock);
        fprintf(stderr, "tbpool: instance table full\n");
        abort();
    }
    *slot = (struct inst){ key_of(*instance), *instance, gipa, (PFN_vkDestroyInstance)gipa(*instance, "vkDestroyInstance") };
    publish();
    pthread_mutex_unlock(&lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL tb_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *callbacks)
{
    pthread_mutex_lock(&lock);
    struct inst *i = find_inst(key_of(instance));
    PFN_vkDestroyInstance next = i->destroy;
    i->key = NULL;
    pthread_mutex_unlock(&lock);
    next(instance, callbacks);
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                                                      const VkAllocationCallbacks *callbacks, VkDevice *device)
{
    VkLayerDeviceCreateInfo *link = device_link(info);
    if (!link)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    pthread_mutex_lock(&lock);
    VkInstance instance = find_inst(key_of(physical))->handle;
    pthread_mutex_unlock(&lock);
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkGetPhysicalDeviceMemoryProperties memory_properties =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    /* Raw (direct) allocations are host-memory imports: the device needs VK_EXT_external_memory_host. */
    const char **extensions = malloc((info->enabledExtensionCount + 1) * sizeof(*extensions));
    uint32_t count = 0;
    int present = 0;
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
        extensions[count++] = info->ppEnabledExtensionNames[i];
        present |= !strcmp(info->ppEnabledExtensionNames[i], VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    }
    if (!present)
        extensions[count++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    VkDeviceCreateInfo with_host = *info;
    with_host.enabledExtensionCount = count;
    with_host.ppEnabledExtensionNames = extensions;
    VkResult result = create(physical, &with_host, callbacks, device);
    free(extensions);
    if (result != VK_SUCCESS)
        return result;
    VkPhysicalDeviceMemoryProperties memory;
    memory_properties(physical, &memory);
    pthread_mutex_lock(&lock);
    struct dev *slot = find_dev(NULL);
    if (!slot) {
        pthread_mutex_unlock(&lock);
        fprintf(stderr, "tbpool: device table full\n");
        abort();
    }
    *slot = (struct dev){ key_of(*device), *device, gdpa,
                          (PFN_vkDestroyDevice)gdpa(*device, "vkDestroyDevice"),
                          (PFN_vkAllocateMemory)gdpa(*device, "vkAllocateMemory"),
                          (PFN_vkFreeMemory)gdpa(*device, "vkFreeMemory"),
                          (uint32_t)((1ull << memory.memoryTypeCount) - 1),
                          (PFN_vkGetMemoryFdKHR)gdpa(*device, "vkGetMemoryFdKHR"),
                          (PFN_vkGetMemoryFdPropertiesKHR)gdpa(*device, "vkGetMemoryFdPropertiesKHR"),
                          (PFN_vkQueueSubmit)gdpa(*device, "vkQueueSubmit"),
                          (PFN_vkQueueSubmit2)(gdpa(*device, "vkQueueSubmit2") ? gdpa(*device, "vkQueueSubmit2") : gdpa(*device, "vkQueueSubmit2KHR")),
                          (PFN_vkCreateFence)gdpa(*device, "vkCreateFence"),
                          (PFN_vkDestroyFence)gdpa(*device, "vkDestroyFence"),
                          (PFN_vkGetFenceStatus)gdpa(*device, "vkGetFenceStatus"),
                          (PFN_vkWaitForFences)gdpa(*device, "vkWaitForFences"),
                          (PFN_vkWaitSemaphores)(gdpa(*device, "vkWaitSemaphores") ? gdpa(*device, "vkWaitSemaphores") : gdpa(*device, "vkWaitSemaphoresKHR")),
                          (PFN_vkGetSemaphoreCounterValue)(gdpa(*device, "vkGetSemaphoreCounterValue") ?
                              gdpa(*device, "vkGetSemaphoreCounterValue") : gdpa(*device, "vkGetSemaphoreCounterValueKHR")),
                          (PFN_vkSignalSemaphore)(gdpa(*device, "vkSignalSemaphore") ? gdpa(*device, "vkSignalSemaphore") : gdpa(*device, "vkSignalSemaphoreKHR")),
                          (PFN_vkQueueWaitIdle)gdpa(*device, "vkQueueWaitIdle"),
                          (PFN_vkDeviceWaitIdle)gdpa(*device, "vkDeviceWaitIdle"),
                          (PFN_vkCreateImage)gdpa(*device, "vkCreateImage"),
                          (PFN_vkDestroyImage)gdpa(*device, "vkDestroyImage"),
                          (PFN_vkGetImageMemoryRequirements)gdpa(*device, "vkGetImageMemoryRequirements"),
                          (PFN_vkGetImageMemoryRequirements2)(gdpa(*device, "vkGetImageMemoryRequirements2") ?
                              gdpa(*device, "vkGetImageMemoryRequirements2") : gdpa(*device, "vkGetImageMemoryRequirements2KHR")),
                          (PFN_vkGetDeviceImageMemoryRequirements)(gdpa(*device, "vkGetDeviceImageMemoryRequirements") ?
                              gdpa(*device, "vkGetDeviceImageMemoryRequirements") : gdpa(*device, "vkGetDeviceImageMemoryRequirementsKHR")) };
    pthread_mutex_unlock(&lock);
    return VK_SUCCESS;
}

static PFN_vkVoidFunction own_device_proc(const char *name)
{
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)tb_AllocateMemory;
    if (!strcmp(name, "vkGetMemoryFdKHR")) return (PFN_vkVoidFunction)tb_GetMemoryFdKHR;
    if (!strcmp(name, "vkGetMemoryFdPropertiesKHR")) return (PFN_vkVoidFunction)tb_GetMemoryFdPropertiesKHR;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)tb_FreeMemory;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)tb_QueueSubmit;
    if (!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) return (PFN_vkVoidFunction)tb_QueueSubmit2;
    if (!strcmp(name, "vkWaitForFences")) return (PFN_vkVoidFunction)tb_WaitForFences;
    if (!strcmp(name, "vkWaitSemaphores") || !strcmp(name, "vkWaitSemaphoresKHR")) return (PFN_vkVoidFunction)tb_WaitSemaphores;
    if (!strcmp(name, "vkSignalSemaphore") || !strcmp(name, "vkSignalSemaphoreKHR")) return (PFN_vkVoidFunction)tb_SignalSemaphore;
    if (!strcmp(name, "vkGetFenceStatus")) return (PFN_vkVoidFunction)tb_GetFenceStatus;
    if (!strcmp(name, "vkGetSemaphoreCounterValue") || !strcmp(name, "vkGetSemaphoreCounterValueKHR")) return (PFN_vkVoidFunction)tb_GetSemaphoreCounterValue;
    if (!strcmp(name, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)tb_QueueWaitIdle;
    if (!strcmp(name, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)tb_DeviceWaitIdle;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)tb_DestroyDevice;
    if (!strcmp(name, "vkCreateImage")) return (PFN_vkVoidFunction)tb_CreateImage;
    if (!strcmp(name, "vkDestroyImage")) return (PFN_vkVoidFunction)tb_DestroyImage;
    if (!strcmp(name, "vkGetImageMemoryRequirements")) return (PFN_vkVoidFunction)tb_GetImageMemoryRequirements;
    if (!strcmp(name, "vkGetImageMemoryRequirements2") || !strcmp(name, "vkGetImageMemoryRequirements2KHR"))
        return (PFN_vkVoidFunction)tb_GetImageMemoryRequirements2;
    if (!strcmp(name, "vkGetDeviceImageMemoryRequirements") || !strcmp(name, "vkGetDeviceImageMemoryRequirementsKHR"))
        return (PFN_vkVoidFunction)tb_GetDeviceImageMemoryRequirements;
    return NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL tb_GetDeviceProcAddr(VkDevice device, const char *name)
{
    PFN_vkVoidFunction own = own_device_proc(name);
    if (own)
        return own;
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(device));
    PFN_vkGetDeviceProcAddr next = d ? d->gdpa : NULL;
    pthread_mutex_unlock(&lock);
    return next ? next(device, name) : NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL tb_GetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)tb_GetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)tb_CreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)tb_DestroyInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)tb_CreateDevice;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)tb_GetDeviceProcAddr;
    PFN_vkVoidFunction own = own_device_proc(name);
    if (own)
        return own;
    if (instance == VK_NULL_HANDLE)
        return NULL;
    pthread_mutex_lock(&lock);
    struct inst *i = find_inst(key_of(instance));
    PFN_vkGetInstanceProcAddr next = i ? i->gipa : NULL;
    pthread_mutex_unlock(&lock);
    return next ? next(instance, name) : NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL tb_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *version)
{
    if (version->loaderLayerInterfaceVersion > 2)
        version->loaderLayerInterfaceVersion = 2;
    version->pfnGetInstanceProcAddr = tb_GetInstanceProcAddr;
    version->pfnGetDeviceProcAddr = tb_GetDeviceProcAddr;
    version->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
