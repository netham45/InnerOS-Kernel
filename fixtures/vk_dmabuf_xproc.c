/* vk_dmabuf_xproc: dma-buf export / import across two Linux PROCESSES (= two Venus contexts, two vtest connections) through the stock Venus ICD (plan 3.11, S1; B15/B17 rows).
 *   build: gcc -O2 vk_dmabuf_xproc.c -o vk_dmabuf_xproc -lvulkan        usage: vk_dmabuf_xproc [--outlive]      (exit 0 and a final {"ok":true,...} line = everything held)
 * Parent (exporter): picks the Venus device, requires VK_KHR_external_memory_fd + VK_EXT_external_memory_dma_buf + VK_EXT_image_drm_format_modifier (stock Venus refuses external
 * images whose tiling is not DRM_FORMAT_MODIFIER_EXT), queries the external buffer/image properties and the modifier list (LINEAR must be in it), makes an exportable host-visible
 * BUFFER and two IMAGES (tiling DRM_FORMAT_MODIFIER_EXT with the modifier list {LINEAR}: 64x64 RGBA8 and 32x48 BGRA8), fills them, exports each as a dma-buf (vkGetMemoryFdKHR).
 * Child (importer, a fresh exec = its own context): imports the three dma-bufs (vkGetMemoryFdPropertiesKHR + VkImportMemoryFdInfoKHR; the images with the exporter's explicit plane
 * layout), verifies the parent's bytes through its own mapping, writes its own pattern, GPU-copies the images into a buffer (the renderer-side binding is real) and verifies; the
 * parent then sees the child's writes through its mapping.
 * VK_XPROC_DEVICE=<substring of the device name> picks another device (default "Venus"; "llvmpipe" runs the same logic natively as a control of the fixture itself).
 * --send PATH (S2, B16): instead of a child, the exporter connects to the AF_UNIX socket PATH (a peer on the FreeBSD side, reached through the LKL bridge), sends the three
 * dma-bufs as SCM_RIGHTS with the pitches and then follows the child's protocol: the peer verifies the exporter's bytes through ITS mapping of the descriptors it received
 * (FreeBSD shared-memory objects: the kernel translated the dma-bufs), writes the importer's patterns and answers 'C'; the exporter verifies those writes.
 * --outlive: the parent destroys everything (and closes its descriptors) BEFORE the child's second verification: a dma-buf outlives its exporter.
 * Every failure prints {"check":"...","ok":false,...}; the program stops at the first one. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define BUF_BYTES (64 * 1024)
#define IMG0_W 64
#define IMG0_H 64
#define IMG1_W 32
#define IMG1_H 48
#define IMG_MAX_BYTES (64 * 64 * 4)

static int g_outlive;
static const char *g_send_path;

static void fail(const char *name, const char *detail)
{
    printf("{\"check\":\"%s\",\"ok\":false,\"detail\":\"%s\"}\n", name, detail);
    fflush(stdout);
    exit(1);
}
static void vk(VkResult r, const char *what)
{
    if (r != VK_SUCCESS) {
        char d[64];

        snprintf(d, sizeof(d), "VkResult %d", (int)r);
        fail(what, d);
    }
}
static void say(const char *name, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(const char *name, const char *fmt, ...)
{
    char extra[400];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(extra, sizeof(extra), fmt, ap);
    va_end(ap);
    printf("{\"check\":\"%s\",\"ok\":true%s%s}\n", name, extra[0] ? "," : "", extra);
    fflush(stdout);
}

struct ctx {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkPhysicalDeviceMemoryProperties mem;
    VkCommandPool pool;
    PFN_vkGetMemoryFdKHR get_fd;
    PFN_vkGetMemoryFdPropertiesKHR get_fd_props;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT get_modifier;
};

static void *app_ptr;
static int has_ext(VkPhysicalDevice p, const char *name)
{
    uint32_t n = 0, i;
    VkExtensionProperties *e;
    int found = 0;

    vkEnumerateDeviceExtensionProperties(p, NULL, &n, NULL);
    e = calloc(n, sizeof(*e));
    vkEnumerateDeviceExtensionProperties(p, NULL, &n, e);
    for (i = 0; i < n; i++)
        found |= strcmp(e[i].extensionName, name) == 0;
    free(e);
    (void)app_ptr;
    return found;
}

static void setup(struct ctx *c, int *has_ext_out)
{
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    uint32_t n = 0, i, qn = 0;
    VkPhysicalDevice *ps;
    VkQueueFamilyProperties qp[16];
    float prio = 1.0f;
    const char *exts[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier" };
    VkDeviceQueueCreateInfo qci;
    VkDeviceCreateInfo dci;
    VkCommandPoolCreateInfo cpi;

    memset(c, 0, sizeof(*c));
    vk(vkCreateInstance(&ici, NULL, &c->inst), "create_instance");
    vk(vkEnumeratePhysicalDevices(c->inst, &n, NULL), "enumerate");
    ps = calloc(n ? n : 1, sizeof(*ps));
    vk(vkEnumeratePhysicalDevices(c->inst, &n, ps), "enumerate2");
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties pr;

        vkGetPhysicalDeviceProperties(ps[i], &pr);
        if (strstr(pr.deviceName, getenv("VK_XPROC_DEVICE") ? getenv("VK_XPROC_DEVICE") : "Venus")) {
            c->phys = ps[i];
            say("device", "\"name\":\"%s\"", pr.deviceName);
        }
    }
    free(ps);
    if (c->phys == VK_NULL_HANDLE)
        fail("venus_device", "no Venus physical device");
    *has_ext_out = has_ext(c->phys, exts[0]) && has_ext(c->phys, exts[1]) && has_ext(c->phys, exts[2]);
    if (!*has_ext_out)
        return;
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &qn, NULL);
    if (qn > 16)
        qn = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &qn, qp);
    for (i = 0; i < qn; i++)
        if (qp[i].queueFlags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            break;
    if (i == qn)
        fail("queue_family", "none");
    c->qfam = i;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = i;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 3;
    dci.ppEnabledExtensionNames = exts;
    vk(vkCreateDevice(c->phys, &dci, NULL, &c->dev), "create_device");
    vkGetDeviceQueue(c->dev, i, 0, &c->queue);
    vkGetPhysicalDeviceMemoryProperties(c->phys, &c->mem);
    c->get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(c->dev, "vkGetMemoryFdKHR");
    c->get_fd_props = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(c->dev, "vkGetMemoryFdPropertiesKHR");
    c->get_modifier = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(c->dev, "vkGetImageDrmFormatModifierPropertiesEXT");
    if (!c->get_fd || !c->get_fd_props || !c->get_modifier)
        fail("fd_entry_points", "vkGetMemoryFdKHR / vkGetMemoryFdPropertiesKHR missing");
    memset(&cpi, 0, sizeof(cpi));
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = i;
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    vk(vkCreateCommandPool(c->dev, &cpi, NULL, &c->pool), "command_pool");
}

static uint32_t pick_type(struct ctx *c, uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;

    for (i = 0; i < c->mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (c->mem.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

struct obj {
    VkBuffer buf;
    VkImage img;
    VkDeviceMemory mem;
    uint8_t *map;
    VkDeviceSize size;
    int fd;
};

static VkExternalMemoryHandleTypeFlagBits DMABUF = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

static void make_buffer(struct ctx *c, struct obj *o, VkDeviceSize size, int importfd)
{
    VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = DMABUF };
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = size,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkMemoryRequirements mr;
    VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    VkExportMemoryAllocateInfo exp = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = DMABUF };
    VkImportMemoryFdInfoKHR imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .handleType = DMABUF, .fd = importfd };
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryFdPropertiesKHR fp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
    uint32_t bits;
    void *m;

    memset(o, 0, sizeof(*o));
    o->fd = -1;
    o->size = size;
    vk(vkCreateBuffer(c->dev, &bi, NULL, &o->buf), "create_external_buffer");
    vkGetBufferMemoryRequirements(c->dev, o->buf, &mr);
    bits = mr.memoryTypeBits;
    if (importfd >= 0) {
        vk(c->get_fd_props(c->dev, DMABUF, importfd, &fp), "get_memory_fd_properties");
        bits &= fp.memoryTypeBits;
    }
    ai.memoryTypeIndex = pick_type(c, bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX)
        fail("buffer_memory_type", "no host-visible coherent type in the buffer's memoryTypeBits");
    ai.allocationSize = mr.size;
    ded.buffer = o->buf;
    if (importfd >= 0) {
        imp.pNext = &ded;
        ai.pNext = &imp;
    } else {
        exp.pNext = &ded;
        ai.pNext = &exp;
    }
    vk(vkAllocateMemory(c->dev, &ai, NULL, &o->mem), importfd >= 0 ? "import_buffer_memory" : "allocate_exportable_buffer_memory");
    vk(vkBindBufferMemory(c->dev, o->buf, o->mem, 0), "bind_buffer");
    vk(vkMapMemory(c->dev, o->mem, 0, VK_WHOLE_SIZE, 0, &m), "map_buffer");
    o->map = m;
}

/* A modifier image: tiling DRM_FORMAT_MODIFIER_EXT.  Exporter: the modifier list {LINEAR}.  Importer (explicit_pitch != 0): the explicit LINEAR plane-0 layout of the exporter's image. */
struct imgspec { uint32_t w, h; VkFormat format; };
static const struct imgspec SPEC[2] = { { IMG0_W, IMG0_H, VK_FORMAT_R8G8B8A8_UNORM }, { IMG1_W, IMG1_H, VK_FORMAT_B8G8R8A8_UNORM } };
static uint32_t img_bytes(int which) { return SPEC[which].w * SPEC[which].h * 4u; }

static void make_image(struct ctx *c, struct obj *o, int which, int importfd, uint64_t explicit_pitch)
{
    static const uint64_t linear = 0;     /* DRM_FORMAT_MOD_LINEAR */
    VkImageDrmFormatModifierListCreateInfoEXT list = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, .drmFormatModifierCount = 1, .pDrmFormatModifiers = &linear };
    VkSubresourceLayout plane = { .offset = 0, .rowPitch = explicit_pitch };
    VkImageDrmFormatModifierExplicitCreateInfoEXT expl = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, .drmFormatModifier = 0, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &plane };
    VkExternalMemoryImageCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = DMABUF };
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = SPEC[which].format,
                             .extent = { SPEC[which].w, SPEC[which].h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements mr;
    VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    VkExportMemoryAllocateInfo exp = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = DMABUF };
    VkImportMemoryFdInfoKHR imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .handleType = DMABUF, .fd = importfd };
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryFdPropertiesKHR fp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
    VkImageDrmFormatModifierPropertiesEXT mp = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT };
    uint32_t bits;
    void *m;

    memset(o, 0, sizeof(*o));
    o->fd = -1;
    ext.pNext = explicit_pitch ? (void *)&expl : (void *)&list;
    ii.pNext = &ext;
    vk(vkCreateImage(c->dev, &ii, NULL, &o->img), explicit_pitch ? "create_imported_modifier_image" : "create_external_modifier_image");
    vk(c->get_modifier(c->dev, o->img, &mp), "get_image_drm_format_modifier");
    if (mp.drmFormatModifier != 0)
        fail("image_modifier_is_linear", "modifier is not DRM_FORMAT_MOD_LINEAR");
    vkGetImageMemoryRequirements(c->dev, o->img, &mr);
    o->size = mr.size;
    bits = mr.memoryTypeBits;
    if (importfd >= 0) {
        vk(c->get_fd_props(c->dev, DMABUF, importfd, &fp), "get_memory_fd_properties_image");
        bits &= fp.memoryTypeBits;
    }
    ai.memoryTypeIndex = pick_type(c, bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX)
        fail("image_memory_type", "no host-visible coherent type in the image's memoryTypeBits");
    ai.allocationSize = mr.size;
    ded.image = o->img;
    if (importfd >= 0) {
        imp.pNext = &ded;
        ai.pNext = &imp;
    } else {
        exp.pNext = &ded;
        ai.pNext = &exp;
    }
    vk(vkAllocateMemory(c->dev, &ai, NULL, &o->mem), importfd >= 0 ? "import_image_memory" : "allocate_exportable_image_memory");
    vk(vkBindImageMemory(c->dev, o->img, o->mem, 0), "bind_image");
    vk(vkMapMemory(c->dev, o->mem, 0, VK_WHOLE_SIZE, 0, &m), "map_image");
    o->map = m;
}

static uint64_t image_pitch(struct ctx *c, struct obj *o)
{
    VkImageSubresource sub = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 };
    VkSubresourceLayout l;

    (void)c;
    vkGetImageSubresourceLayout(c->dev, o->img, &sub, &l);
    return l.rowPitch;
}

static void export_fd(struct ctx *c, struct obj *o)
{
    VkMemoryGetFdInfoKHR gi = { .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = o->mem, .handleType = DMABUF };

    vk(c->get_fd(c->dev, &gi, &o->fd), "get_memory_fd");
    if (o->fd < 0)
        fail("get_memory_fd", "negative descriptor");
}

static uint8_t pat(int which, uint32_t i) { return (uint8_t)(which * 91u + i * 7u + (i >> 8) * 13u + 1u); }

/* rows of image `which` in a mapping whose rows are `pitch` bytes apart: byte x of row r holds pat(no, r * rowbytes + x) */
static void fill_img(uint8_t *map, int which, uint64_t pitch, int no)
{
    uint32_t r, x, rb = SPEC[which].w * 4u;

    for (r = 0; r < SPEC[which].h; r++)
        for (x = 0; x < rb; x++)
            map[r * pitch + x] = pat(no, r * rb + x);
}
static uint32_t check_img(const uint8_t *map, int which, uint64_t pitch, int no)
{
    uint32_t r, x, rb = SPEC[which].w * 4u, bad = 0;

    for (r = 0; r < SPEC[which].h; r++)
        for (x = 0; x < rb; x++)
            bad += map[r * pitch + x] != pat(no, r * rb + x);
    return bad;
}

/* copy `img` (LAYOUT UNDEFINED, contents = whatever memory holds: the transition keeps linear contents on the host-visible implementation; we do not rely on layout change
 * semantics for the check below, the data was written by the CPU) into `out` and wait */
static void gpu_copy_image_to_buffer(struct ctx *c, VkImage img, VkBuffer out, uint32_t w, uint32_t h)
{
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cb;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
                               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkBufferImageCopy cp = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1 };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence f;

    vk(vkAllocateCommandBuffers(c->dev, &cai, &cb), "alloc_cb");
    vk(vkBeginCommandBuffer(cb, &bi), "begin_cb");
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out, 1, &cp);
    vk(vkEndCommandBuffer(cb), "end_cb");
    si.pCommandBuffers = &cb;
    vk(vkCreateFence(c->dev, &fi, NULL, &f), "fence");
    vk(vkQueueSubmit(c->queue, 1, &si, f), "submit");
    vk(vkWaitForFences(c->dev, 1, &f, VK_TRUE, 60ull * 1000000000ull), "wait_fence");
    vkDestroyFence(c->dev, f, NULL);
    vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
}

/* VK_XPROC_GPUFILL=wait|nowait (S2 measurement): image 0's rows are written by a GPU COPY (staging buffer -> image, pat(6)) instead of the CPU, and with "nowait" the exporter hands the
 * descriptors on right after vkQueueSubmit: does a consumer of the dma-buf see the GPU's write without any extra synchronisation? */
static void gpu_fill_image(struct ctx *c, VkImage img, uint32_t w, uint32_t h, VkBuffer staging, int wait)
{
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cb;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
                               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkBufferImageCopy cp = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1 };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence f;

    vk(vkAllocateCommandBuffers(c->dev, &cai, &cb), "alloc_cb");
    vk(vkBeginCommandBuffer(cb, &bi), "begin_cb");
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    vkCmdCopyBufferToImage(cb, staging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    vk(vkEndCommandBuffer(cb), "end_cb");
    si.pCommandBuffers = &cb;
    vk(vkCreateFence(c->dev, &fi, NULL, &f), "fence");
    vk(vkQueueSubmit(c->queue, 1, &si, f), "submit");
    if (wait)
        vk(vkWaitForFences(c->dev, 1, &f, VK_TRUE, 60ull * 1000000000ull), "wait_fence");
}

static void send_fds(int sock, const int *fds, int n, const void *data, size_t len)
{
    char control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = { (void *)data, len };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)n) };
    struct cmsghdr *cm;

    memset(control, 0, sizeof(control));
    cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n);
    memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)n);
    if (sendmsg(sock, &mh, 0) != (ssize_t)len)
        fail("send_fds", strerror(errno));
}

static int recv_fds(int sock, int *fds, int max, void *data, size_t len)
{
    char control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = { data, len };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *cm;
    int n = 0;

    if (recvmsg(sock, &mh, 0) != (ssize_t)len)
        fail("recv_fds", strerror(errno));
    for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int k = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int)), i;

            for (i = 0; i < k && n < max; i++)
                memcpy(&fds[n++], CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
        }
    return n;
}

static void wait_token(int sock, char want)
{
    char c = 0;

    if (read(sock, &c, 1) != 1 || c != want)
        fail("handshake", "peer closed or sent an unexpected token");
}
static void token(int sock, char c)
{
    if (write(sock, &c, 1) != 1)
        fail("handshake", "write");
}

static int child_main(int sock)
{
    struct ctx c;
    struct obj buf, img[2], out;
    int fds[3], has, n, k;
    uint64_t pitch[2];
    uint32_t i, bad;

    setup(&c, &has);
    if (!has)
        fail("child_extensions", "dma-buf / modifier extensions missing in the importer");
    n = recv_fds(sock, fds, 3, pitch, sizeof(pitch));
    if (n != 3)
        fail("child_receive", "expected 3 descriptors");
    make_buffer(&c, &buf, BUF_BYTES, fds[0]);
    say("child_import_buffer", "\"bytes\":%d", BUF_BYTES);
    for (bad = 0, i = 0; i < BUF_BYTES / 2; i++)
        bad += buf.map[i] != pat(1, i);
    if (bad)
        fail("child_sees_exporters_buffer_bytes", "mismatch");
    say("child_sees_exporters_buffer_bytes", "\"bytes\":%d", BUF_BYTES / 2);
    for (i = BUF_BYTES / 2; i < BUF_BYTES; i++)
        buf.map[i] = pat(2, i);
    for (k = 0; k < 2; k++)
        make_image(&c, &img[k], k, fds[1 + k], pitch[k]);          /* explicit LINEAR plane layout of the exporter's image */
    say("child_import_images", "\"pitch0\":%llu,\"pitch1\":%llu", (unsigned long long)pitch[0], (unsigned long long)pitch[1]);
    make_buffer(&c, &out, IMG_MAX_BYTES, -1);
    for (k = 0; k < 2; k++) {
        char name[48];

        snprintf(name, sizeof(name), "child_gpu_copy_image%d", k);
        memset(out.map, 0, IMG_MAX_BYTES);
        gpu_copy_image_to_buffer(&c, img[k].img, out.buf, SPEC[k].w, SPEC[k].h);
        for (bad = 0, i = 0; i < img_bytes(k); i++)
            bad += out.map[i] != pat(3 + k, i);
        if (bad)
            fail(name, "pixels differ");                /* the GPU read the image rows at the exporter's pitch */
        say(name, "\"bytes\":%u", img_bytes(k));
    }
    fill_img(img[0].map, 0, pitch[0], 5);              /* the importer writes through its mapping of image 0 */
    token(sock, 'C');                               /* all of the child's writes are done */
    if (g_outlive) {
        wait_token(sock, 'G');                      /* the exporter has destroyed everything and closed its descriptors */
        for (bad = 0, i = 0; i < BUF_BYTES / 2; i++)
            bad += buf.map[i] != pat(1, i);
        for (i = BUF_BYTES / 2; i < BUF_BYTES; i++)
            bad += buf.map[i] != pat(2, i);
        bad += check_img(img[0].map, 0, pitch[0], 5) + check_img(img[1].map, 1, pitch[1], 4);
        if (bad)
            fail("child_data_after_exporter_gone", "mismatch");
        say("child_data_after_exporter_gone", "\"bytes\":%u", BUF_BYTES + img_bytes(0) + img_bytes(1));
        token(sock, 'D');
    }
    vkDeviceWaitIdle(c.dev);
    vkDestroyDevice(c.dev, NULL);
    vkDestroyInstance(c.inst, NULL);
    return 0;
}

int main(int argc, char **argv)
{
    struct ctx c;
    struct obj buf, img[2];
    int has, sv[2], status, fds[3], i, k;
    pid_t pid;
    uint64_t pitch[2];
    uint32_t j, bad;
    VkPhysicalDeviceExternalBufferInfo ebi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkExternalBufferProperties ebp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES };
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, .drmFormatModifier = 0, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkPhysicalDeviceExternalImageFormatInfo eii = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .pNext = &mod, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkPhysicalDeviceImageFormatInfo2 ifi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = &eii, .format = VK_FORMAT_R8G8B8A8_UNORM, .type = VK_IMAGE_TYPE_2D,
                                             .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
    VkExternalImageFormatProperties efp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
    VkImageFormatProperties2 ifp = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &efp };
    VkDrmFormatModifierPropertiesEXT mods[8];
    VkDrmFormatModifierPropertiesListEXT ml = { .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT };
    VkFormatProperties2 fprops = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &ml };
    int linear_listed = 0;

    if (argc >= 3 && strcmp(argv[1], "--child") == 0) {
        g_outlive = argc >= 4 && strcmp(argv[3], "--outlive") == 0;
        return child_main(atoi(argv[2]));
    }
    g_outlive = argc >= 2 && strcmp(argv[1], "--outlive") == 0;
    if (argc >= 3 && strcmp(argv[1], "--send") == 0)
        g_send_path = argv[2];
    setup(&c, &has);
    say("extensions_advertised", "\"dma_buf\":%d", has);
    if (!has)
        fail("extensions_advertised", "VK_KHR_external_memory_fd / VK_EXT_external_memory_dma_buf / VK_EXT_image_drm_format_modifier not advertised by the Venus device");
    vkGetPhysicalDeviceExternalBufferProperties(c.phys, &ebi, &ebp);
    if (!(ebp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) ||
        !(ebp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
        fail("external_buffer_properties", "dma-buf buffers are not exportable+importable");
    say("external_buffer_properties", "\"features\":%u", (unsigned)ebp.externalMemoryProperties.externalMemoryFeatures);
    ml.drmFormatModifierCount = 8;
    ml.pDrmFormatModifierProperties = mods;
    vkGetPhysicalDeviceFormatProperties2(c.phys, VK_FORMAT_R8G8B8A8_UNORM, &fprops);
    for (j = 0; j < ml.drmFormatModifierCount && j < 8; j++)
        linear_listed |= mods[j].drmFormatModifier == 0;
    if (!linear_listed)
        fail("modifier_list", "DRM_FORMAT_MOD_LINEAR is not in the modifier list of R8G8B8A8_UNORM");
    say("modifier_list", "\"count\":%u", ml.drmFormatModifierCount);
    vk(vkGetPhysicalDeviceImageFormatProperties2(c.phys, &ifi, &ifp), "external_image_properties");
    if (!(efp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
        fail("external_image_properties", "dma-buf images are not exportable");
    say("external_image_properties", "\"features\":%u", (unsigned)efp.externalMemoryProperties.externalMemoryFeatures);

    make_buffer(&c, &buf, BUF_BYTES, -1);
    for (j = 0; j < BUF_BYTES / 2; j++)
        buf.map[j] = pat(1, j);
    export_fd(&c, &buf);
    for (k = 0; k < 2; k++) {
        make_image(&c, &img[k], k, -1, 0);
        pitch[k] = image_pitch(&c, &img[k]);
        if (pitch[k] < SPEC[k].w * 4u)
            fail("image_pitch", "row pitch smaller than a row");
        fill_img(img[k].map, k, pitch[k], 3 + k);            /* written through the LINEAR mapping at the image's own row pitch */
        if (k == 0 && getenv("VK_XPROC_GPUFILL")) {
            struct obj stage;
            uint32_t i2, rb = SPEC[0].w * 4u;

            make_buffer(&c, &stage, IMG_MAX_BYTES, -1);
            for (i2 = 0; i2 < rb * SPEC[0].h; i2++)
                stage.map[i2] = pat(6, i2);
            gpu_fill_image(&c, img[0].img, SPEC[0].w, SPEC[0].h, stage.buf, strcmp(getenv("VK_XPROC_GPUFILL"), "nowait") != 0);
        }
        export_fd(&c, &img[k]);
    }
    say("exported", "\"fds\":3,\"pitch0\":%llu,\"pitch1\":%llu", (unsigned long long)pitch[0], (unsigned long long)pitch[1]);

    if (g_send_path) {                              /* S2: the peer is not our child but a FreeBSD process behind the bridge */
        struct sockaddr_un sa = { .sun_family = AF_UNIX };

        sv[0] = socket(AF_UNIX, SOCK_STREAM, 0);
        snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", g_send_path);
        if (sv[0] < 0 || connect(sv[0], (struct sockaddr *)&sa, sizeof(sa)) != 0)
            fail("connect_peer", strerror(errno));
        sv[1] = -1;
        pid = 0;
    } else {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        fail("socketpair", strerror(errno));
    pid = fork();
    if (pid < 0)
        fail("fork", strerror(errno));
    if (pid == 0) {                                 /* the importer is a fresh image: its own DRM open, its own Venus context */
        char arg[16];

        close(sv[0]);
        snprintf(arg, sizeof(arg), "%d", sv[1]);
        execl("/proc/self/exe", argv[0], "--child", arg, g_outlive ? "--outlive" : "--", (char *)NULL);
        _exit(127);
    }
    }
    if (sv[1] >= 0)
        close(sv[1]);
    fds[0] = buf.fd;
    fds[1] = img[0].fd;
    fds[2] = img[1].fd;
    send_fds(sv[0], fds, 3, pitch, sizeof(pitch));
    wait_token(sv[0], 'C');
    for (bad = 0, j = BUF_BYTES / 2; j < BUF_BYTES; j++)
        bad += buf.map[j] != pat(2, j);
    bad += check_img(img[0].map, 0, pitch[0], 5);
    if (bad)
        fail("exporter_sees_importers_writes", "mismatch");
    say("exporter_sees_importers_writes", "\"bytes\":%u", BUF_BYTES / 2 + img_bytes(0));
    if (g_outlive) {
        vkUnmapMemory(c.dev, buf.mem);
        vkDestroyBuffer(c.dev, buf.buf, NULL);
        vkFreeMemory(c.dev, buf.mem, NULL);
        for (k = 0; k < 2; k++) {
            vkUnmapMemory(c.dev, img[k].mem);
            vkDestroyImage(c.dev, img[k].img, NULL);
            vkFreeMemory(c.dev, img[k].mem, NULL);
        }
        for (i = 0; i < 3; i++)
            close(fds[i]);
        vkDestroyCommandPool(c.dev, c.pool, NULL);
        vkDestroyDevice(c.dev, NULL);
        vkDestroyInstance(c.inst, NULL);
        say("exporter_destroyed_everything", "%s", "");
        token(sv[0], 'G');
        wait_token(sv[0], 'D');
    }
    if (g_send_path) {
        say("peer_verified_and_wrote", "\"bytes\":%u", BUF_BYTES + img_bytes(0) + img_bytes(1));
    } else {
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
            fail("child_exit", "the importer failed (see its output above)");
        say("child_exit", "\"status\":0");
    }
    printf("{\"ok\":true,\"outlive\":%d}\n", g_outlive);
    return 0;
}
