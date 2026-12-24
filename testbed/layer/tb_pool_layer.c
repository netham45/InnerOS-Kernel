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
 * Host-pointer imports are reported to gpud as the console's RADV reports them (Mesa patch 0199): "imported" inside
 * vkAllocateMemory, "retired" once the GPU has passed the last submission made before the memory was freed, by any device (the
 * console has one queue for the whole process), and only when something looks: a free, a completed wait, or
 * ps5wl_radv_reap_retired. Until then gpud keeps the pages mapped. lavapipe itself reports nothing.
 * PS5WL_VULKAN_LIBRARY names this file, so that gpud finds ps5wl_radv_reap_retired (it links the loader for the rest).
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
struct dev {
    void *key; VkDevice handle; PFN_vkGetDeviceProcAddr gdpa; PFN_vkDestroyDevice destroy;
    PFN_vkAllocateMemory alloc; PFN_vkFreeMemory free_memory; uint32_t memory_types;
    PFN_vkGetMemoryFdKHR get_fd; PFN_vkGetMemoryFdPropertiesKHR get_fd_properties;
    PFN_vkQueueSubmit submit; PFN_vkQueueSubmit2 submit2; PFN_vkCreateFence create_fence; PFN_vkDestroyFence destroy_fence;
    PFN_vkGetFenceStatus fence_status; PFN_vkWaitForFences wait_fences; PFN_vkWaitSemaphores wait_semaphores;
};
/* fd/map: the shared-memory object and its mapping behind a raw (direct) allocation or an fd import of one. */
struct mem { uint64_t handle; VkDevice device; uint64_t size; uint64_t imported; int fd; void *map; uint64_t map_bytes; dev_t st_dev; ino_t st_ino;
             const void *pointer; };
/* A submission's marker (a fence of its own behind it; null once it was seen signalled), oldest first. */
struct marker { struct marker *next; VkDevice device; uint64_t seq; VkFence fence; };
/* A freed host-pointer import gpud still has to hear about, oldest first. */
struct retiring { struct retiring *next; uint64_t seq; const void *pointer; uint64_t bytes; };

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
static struct marker *markers, **markers_tail = &markers;
static uint64_t submitted, passed;          /* submissions of the process: made, and finished up to */
static struct retiring *retiring, **retiring_tail = &retiring;

static void *key_of(const void *handle) { return *(void *const *)handle; }
static uint64_t page_round(uint64_t bytes) { return (bytes + 4095) & ~(uint64_t)4095; }

static uint64_t hold_bytes;         /* TB_HOLD_BYTES: the first freed import of this size is never retired, as if something used it for ever */

static void configure(void)
{
    if (configured)
        return;
    configured = 1;
    const char *hold = getenv("TB_HOLD_BYTES");
    hold_bytes = hold ? strtoull(hold, NULL, 10) : 0;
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

/* Tells gpud of every freed import the queues have passed. No layer lock is held in the call: gpud unmaps the pages there. */
static void reap(void)
{
    struct retiring *done = NULL, **done_tail = &done;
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
        passed = m->seq;
        markers = m->next;
        if (!markers)
            markers_tail = &markers;
        free(m);
    }
    for (struct retiring **at = &retiring; *at;) {
        struct retiring *f = *at;
        if (f->seq > passed)
            break;                  /* freed later: not passed either */
        *at = f->next;
        if (!*at)
            retiring_tail = at;
        f->next = NULL;
        *done_tail = f;
        done_tail = &f->next;
    }
    pthread_mutex_unlock(&lock);
    while (done) {
        struct retiring *f = done;
        done = f->next;
        ps5wl_host_pointer_retired(f->pointer, f->bytes);
        free(f);
    }
}

/* What RADV exports for gpud's proofs: retires what the GPU has finished with, without waiting. */
EXPORT void ps5wl_radv_reap_retired(void);
EXPORT void ps5wl_radv_reap_retired(void) { reap(); }

/* The marker behind a submission just made (the caller still owns the queue, as vkQueueSubmit demands). */
static void mark_submission(struct dev *d, VkQueue queue)
{
    const VkFenceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    struct marker *m = calloc(1, sizeof(*m));
    if (!m || d->create_fence(d->handle, &info, NULL, &m->fence) != VK_SUCCESS || d->submit(queue, 0, NULL, m->fence) != VK_SUCCESS) {
        fprintf(stderr, "tbpool: no marker for a submission\n");
        abort();
    }
    m->device = d->handle;
    pthread_mutex_lock(&lock);
    m->seq = ++submitted;
    *markers_tail = m;
    markers_tail = &m->next;
    pthread_mutex_unlock(&lock);
}

static struct dev *dev_of(const void *handle)
{
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(handle));
    pthread_mutex_unlock(&lock);
    return d;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
    struct dev *d = dev_of(queue);
    const VkResult result = d->submit(queue, count, infos, fence);
    if (result == VK_SUCCESS)
        mark_submission(d, queue);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
    struct dev *d = dev_of(queue);
    const VkResult result = d->submit2(queue, count, infos, fence);
    if (result == VK_SUCCESS)
        mark_submission(d, queue);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_WaitForFences(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout)
{
    const VkResult result = dev_of(device)->wait_fences(device, count, fences, all, timeout);
    if (result == VK_SUCCESS)
        reap();
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL tb_WaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout)
{
    const VkResult result = dev_of(device)->wait_semaphores(device, info, timeout);
    if (result == VK_SUCCESS)
        reap();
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

static void forget(size_t i)
{
    if (hold_bytes && mems[i].pointer && mems[i].imported == hold_bytes) {
        fprintf(stderr, "tbpool: a freed import of %" PRIu64 " bytes is never retired\n", hold_bytes);
        hold_bytes = 0;
    } else if (mems[i].pointer && ps5wl_host_pointer_retired) {
        struct retiring *f = calloc(1, sizeof(*f));
        if (!f)
            abort();
        *f = (struct retiring){ NULL, submitted, mems[i].pointer, mems[i].imported };
        *retiring_tail = f;
        retiring_tail = &f->next;
    }
    used -= mems[i].size;
    imported_bytes -= mems[i].imported;
    if (mems[i].map)
        munmap(mems[i].map, mems[i].map_bytes);
    if (mems[i].fd >= 0)
        close(mems[i].fd);
    mems[i] = mems[--mem_count];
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
    if (memory != VK_NULL_HANDLE)
        for (size_t i = 0; i < mem_count; i++)
            if (mems[i].device == device && mems[i].handle == (uint64_t)(uintptr_t)memory) {
                forget(i);
                break;
            }
    publish();
    pthread_mutex_unlock(&lock);
    next(device, memory, callbacks);
    reap();
}

static VKAPI_ATTR void VKAPI_CALL tb_DestroyDevice(VkDevice device, const VkAllocationCallbacks *callbacks)
{
    pthread_mutex_lock(&lock);
    struct dev *d = find_dev(key_of(device));
    PFN_vkDestroyDevice next = d->destroy;
    /* A context torn down without freeing its memory: the driver releases it with the device. */
    for (size_t i = mem_count; i-- > 0;)
        if (mems[i].device == device)
            forget(i);
    pthread_mutex_unlock(&lock);
    PFN_vkDeviceWaitIdle idle = (PFN_vkDeviceWaitIdle)d->gdpa(device, "vkDeviceWaitIdle");
    idle(device);
    reap();                         /* the device is idle: every fence of its markers goes */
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
                          (PFN_vkWaitSemaphores)(gdpa(*device, "vkWaitSemaphores") ? gdpa(*device, "vkWaitSemaphores") : gdpa(*device, "vkWaitSemaphoresKHR")) };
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
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)tb_DestroyDevice;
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
