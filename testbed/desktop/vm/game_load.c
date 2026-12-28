/* Runs in the guest: what a game does with memory, disk and screen, without a game. check.py builds it on kvmhost.
 *   game_load files DIR MIB      writes the resource files (half of each block compresses), once
 *   game_load play DIR GPU_MIB OWN_MIB READ_MIB LEVELS BUFFERS
 *                                an X11 program with a window, as Shadow of the Tomb Raider is. It takes the device that game would take, shows a
 *                                frame at every refresh and loads LEVELS levels, each time giving back all its buffers and making BUFFERS new ones of
 *                                4 KiB to 32 MiB, GPU_MIB together: 8 threads read resources, unpack them into the program's own OWN_MIB and copy
 *                                them to the GPU. The first level reads READ_MIB, the others a tenth, each place in the files once, and says how much
 *                                of it had been thrown out of memory in the meantime ("read_again"). One line of JSON per level. After the last one
 *                                it goes on showing frames until SIGTERM, then says how even they were ("end") and quits without freeing anything.
 *                                SIGUSR1: it goes fullscreen, as a game's own setting does. SIGUSR2: back into its window, in front of the others.
 *   game_load show TITLE         only the window and its frames, until SIGTERM
 *   game_load frames wayland|x11 PAUSE_MS TITLE [BUILD_MS]
 *                                an OpenGL program with a window of 800x120 (SDL 3): a frame at every refresh, or PAUSE_MS after the last one. BUILD_MS: each
 *                                frame is drawn with a new shader, as long as one that takes the GPU server about that time to build
 *   game_load big MIB GROW_MIB HOLD_S
 *                                takes MIB of GPU memory (0: all that Venus reports) from every heap that has a type, while 4 other programs grow by
 *                                GROW_MIB in all, and keeps it for HOLD_S seconds
 * Exit status 0: everything arrived, every byte checked is right, and nothing was refused that the program was told it can have, killed or left behind.
 * The picture is one of three colours, the next every half second, with a white square that moves (vm/game.py looks at it on the screen).
 * Each frame of every window has its number at the top (stamp_colour), which bed/sony.c reads from what the display shows.
 * What the console's game did (pf276): 1.8 GiB read for the first level, up to 2 GiB of its own memory, 4,400 buffers of 4.9 to 6.7 GiB together. */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

/* xcb, loaded at run time: kvmhost has no headers for it */
typedef struct xcb_connection_t xcb_connection_t;
typedef uint32_t xcb_window_t, xcb_visualid_t;
typedef struct { unsigned sequence; } xcb_cookie;
struct xcb_iterator { void *data; int rem, index; };
struct xcb_screen { uint32_t root, colormap, white, black, masks; uint16_t width, height, width_mm, height_mm, min_maps, max_maps; uint32_t visual; };
struct xcb_atom { uint8_t type, pad; uint16_t sequence; uint32_t length, atom; };
struct xcb_message { uint8_t type, format; uint16_t sequence; uint32_t window, kind, data[5]; };
struct xcb_geometry { uint8_t type, depth; uint16_t sequence; uint32_t length, root; int16_t x, y; uint16_t width, height, border; };
static struct {
    xcb_connection_t *(*connect)(const char *, int *);
    const void *(*get_setup)(xcb_connection_t *);
    struct xcb_iterator (*setup_roots_iterator)(const void *);
    uint32_t (*generate_id)(xcb_connection_t *);
    xcb_cookie (*create_window)(xcb_connection_t *, uint8_t, uint32_t, uint32_t, int16_t, int16_t, uint16_t, uint16_t, uint16_t, uint16_t, uint32_t, uint32_t, const void *);
    xcb_cookie (*change_property)(xcb_connection_t *, uint8_t, uint32_t, uint32_t, uint32_t, uint8_t, uint32_t, const void *);
    xcb_cookie (*map_window)(xcb_connection_t *, uint32_t);
    xcb_cookie (*get_geometry)(xcb_connection_t *, uint32_t);
    struct xcb_geometry *(*get_geometry_reply)(xcb_connection_t *, xcb_cookie, void **);
    xcb_cookie (*intern_atom)(xcb_connection_t *, uint8_t, uint16_t, const char *);
    struct xcb_atom *(*intern_atom_reply)(xcb_connection_t *, xcb_cookie, void **);
    xcb_cookie (*send_event)(xcb_connection_t *, uint8_t, uint32_t, uint32_t, const char *);
    void *(*poll_for_event)(xcb_connection_t *);
    int (*flush)(xcb_connection_t *);
} xcb;
#include <vulkan/vulkan_xcb.h>

#define MIB (1ull << 20)
#define FILE_MIB 256ull
#define THREADS 8
#define FRAMES 3                              /* frames the program is ahead of the screen */
#define SLOT (8 * MIB)                        /* staging per thread: the largest resource */
#define PIECE (64 * MIB)                      /* one GPU buffer */
#define WORDS(bytes) ((bytes) / 8)
#define CALLS(X) X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkCreateDevice) X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkAllocateMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdClearColorImage) X(vkCreateSemaphore) \
    X(vkGetInstanceProcAddr) X(vkFreeMemory) X(vkDeviceWaitIdle) X(vkCmdFillBuffer) X(vkCmdPipelineBarrier) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences)
#define DECLARE(name) static PFN_##name name;
CALLS(DECLARE)

static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memory;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int wrong;                      /* bytes that were not right */
static atomic_uint refused;                   /* allocations that were refused */

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static _Noreturn void die(const char *what, long code)
{
    printf("{\"error\": \"%s: %ld\"}\n", what, code);
    fflush(stdout);
    _exit(2);
}
#define VK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) die(#call, r_); } while (0)

/* A line "name value" or "name: value" of a file in /proc. */
static long long proc(const char *path, const char *name)
{
    char line[256];
    long long value = 0;
    const size_t n = strlen(name);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, name, n) && (line[n] == ' ' || line[n] == ':')) { value = atoll(line + n + 1); break; }
    if (f) fclose(f);
    return value;
}

/* The word at a place in the files or in GPU memory: 32 of every 64 KiB are noise, the rest compresses. */
static uint64_t word(uint64_t index)
{
    uint64_t x = index & 0x1000 ? index : index >> 9;
    x = (x ^ x >> 30) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ x >> 27) * 0x94d049bb133111ebull;
    return x ^ x >> 31;
}

/* ---- the longest time a thread that only sleeps 10 ms was late: a freeze of the guest, and how much of it the thread was ready and had no CPU, or read a page ---- */
static atomic_bool stop_beat;
static double worst_beat, worst_no_cpu;
static long worst_reads;
static atomic_int why;                        /* the last refusal */

static double no_cpu(int stat)
{
    char text[96] = "";
    unsigned long long ran, queued = 0;
    if (pread(stat, text, sizeof text - 1, 0) <= 0 || sscanf(text, "%llu %llu", &ran, &queued) != 2) return -1e-3;
    return queued / 1e9;
}

static void *beat(void *unused)
{
    (void)unused;
    const int stat = open("/proc/thread-self/schedstat", O_RDONLY);
    struct rusage use;
    double queued = no_cpu(stat);
    getrusage(RUSAGE_THREAD, &use);
    long reads = use.ru_majflt;
    for (double last = now(); !stop_beat; ) {
        usleep(10000);
        const double t = now(), q = no_cpu(stat);
        getrusage(RUSAGE_THREAD, &use);
        if (t - last > worst_beat) {
            worst_beat = t - last;
            worst_no_cpu = q < 0 ? q : q - queued;
            worst_reads = use.ru_majflt - reads;
        }
        last = t;
        queued = q;
        reads = use.ru_majflt;
    }
    close(stat);
    return NULL;
}

/* ---- Vulkan ---- */
/* Takes the device Shadow of the Tomb Raider would take (gpu_pick.c has its rule), which must be Venus. */
static void open_device(bool window)
{
    void *vk = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!vk) die("libvulkan.so.1", 0);
#define LOAD(name) if (!(name = (PFN_##name)dlsym(vk, #name))) die(#name, 0);
    CALLS(LOAD)
    const char *const surface[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME }, *const swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    const VkApplicationInfo application = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    const VkInstanceCreateInfo create = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application,
                                          .enabledExtensionCount = window ? 2 : 0, .ppEnabledExtensionNames = surface };
    VK(vkCreateInstance(&create, NULL, &instance));
    VkPhysicalDevice devices[16];
    uint32_t n = 16;
    VK(vkEnumeratePhysicalDevices(instance, &n, devices));
    unsigned long long most = 0;
    bool best_card = false;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceMemoryProperties m;
        unsigned long long local = 0, other = 0;
        vkGetPhysicalDeviceMemoryProperties(devices[i], &m);
        for (uint32_t h = 0; h < m.memoryHeapCount; h++) *(m.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? &local : &other) += m.memoryHeaps[h].size;
        if ((other > 0) != best_card ? other > 0 : local > most) {
            best_card = other > 0;
            most = local;
            physical = devices[i];
            memory = m;
        }
    }
    VkPhysicalDeviceProperties p = {0};
    if (physical) vkGetPhysicalDeviceProperties(physical, &p);
    if (!strstr(p.deviceName, "Venus")) die(physical ? p.deviceName : "no Vulkan device", n);
    const float one = 1.0f;
    const VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one };
    const VkDeviceCreateInfo info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                                      .enabledExtensionCount = window, .ppEnabledExtensionNames = &swapchain };
    VK(vkCreateDevice(physical, &info, NULL, &device));
    vkGetDeviceQueue(device, 0, 0, &queue);
}

struct buffer { VkBuffer handle; VkDeviceMemory memory; uint64_t *map; };

/* A buffer in @heap (-1: any), mapped when @map. The first refusal is returned. */
static VkResult buffer_make(struct buffer *b, uint64_t bytes, int heap, bool map)
{
    const VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkMemoryRequirements need;
    VkResult r = vkCreateBuffer(device, &info, NULL, &b->handle);
    if (r != VK_SUCCESS) return r;
    vkGetBufferMemoryRequirements(device, b->handle, &need);
    const VkMemoryPropertyFlags want = map ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0;
    uint32_t type = 0;
    while (type < memory.memoryTypeCount && (!(need.memoryTypeBits >> type & 1) || (memory.memoryTypes[type].propertyFlags & want) != want ||
           (heap >= 0 && memory.memoryTypes[type].heapIndex != (uint32_t)heap))) type++;
    r = VK_ERROR_FEATURE_NOT_PRESENT;
    if (type < memory.memoryTypeCount) {
        const VkMemoryAllocateInfo a = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size, .memoryTypeIndex = type };
        r = vkAllocateMemory(device, &a, NULL, &b->memory);
    }
    if (r != VK_SUCCESS) {
        vkDestroyBuffer(device, b->handle, NULL);
        b->handle = VK_NULL_HANDLE;
        return r;
    }
    VK(vkBindBufferMemory(device, b->handle, b->memory, 0));
    if (map) VK(vkMapMemory(device, b->memory, 0, VK_WHOLE_SIZE, 0, (void **)&b->map));
    return VK_SUCCESS;
}

static void buffer_free(struct buffer *b)
{
    if (!b->handle) return;
    vkDestroyBuffer(device, b->handle, NULL);
    vkFreeMemory(device, b->memory, NULL);
    memset(b, 0, sizeof *b);
}

struct commands { VkCommandPool pool; VkCommandBuffer buffer; VkFence fence; };

static void commands_make(struct commands *c)
{
    const VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                           .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK(vkCreateCommandPool(device, &pool, NULL, &c->pool));
    const VkCommandBufferAllocateInfo a = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool, .commandBufferCount = 1 };
    VK(vkAllocateCommandBuffers(device, &a, &c->buffer));
    VK(vkCreateFence(device, &fence, NULL, &c->fence));
}

static void commands_begin(struct commands *c)
{
    const VkCommandBufferBeginInfo b = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK(vkBeginCommandBuffer(c->buffer, &b));
}

static void commands_run(struct commands *c)
{
    const VkMemoryBarrier seen = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT };
    vkCmdPipelineBarrier(c->buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &seen,
                         0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(c->buffer));
    const VkSubmitInfo s = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c->buffer };
    pthread_mutex_lock(&queue_lock);
    VK(vkQueueSubmit(queue, 1, &s, c->fence));
    pthread_mutex_unlock(&queue_lock);
    VK(vkWaitForFences(device, 1, &c->fence, VK_TRUE, UINT64_MAX));
    VK(vkResetFences(device, 1, &c->fence));
}

/* ---- the number on a frame ---- */
/* A strip of square cells, two of them high: magenta, cyan, yellow, then 40 bits (white is 1), yellow, cyan, magenta. The bits, highest first: which program (8),
 * the number (24), a sum of both (8). The colour of a cell: bit 2 red, bit 1 green, bit 0 blue. */
enum { CELL = 16, CELLS = 46, STRIP_X = 32 };
static unsigned stamp_colour(unsigned number, unsigned cell)
{
    static const unsigned char head[3] = { 5, 3, 6 };
    const unsigned program = getpid() & 255, sum = (program * 31 + (number & 0xffffff) + (number >> 8 & 0xffff) * 7 + (number >> 16 & 255) * 13 + 90) & 255;
    const uint64_t bits = (uint64_t)program << 32 | (uint64_t)(number & 0xffffff) << 8 | sum;
    return cell < 3 ? head[cell] : cell >= CELLS - 3 ? head[CELLS - 1 - cell] : bits >> (CELLS - 4 - cell) & 1 ? 7 : 0;
}

/* ---- the window ---- */
static struct {
    xcb_connection_t *x;
    uint32_t id, root, count, width, height;
    VkSurfaceKHR surface;
    VkSwapchainKHR chain;
    VkImage images[8];
    uint32_t used;                            /* bit i: images[i] was shown before */
    struct buffer square;                     /* the white square, then a cell of each of the 8 colours */
    PFN_vkCreateSwapchainKHR create;
    PFN_vkDestroySwapchainKHR destroy;
    PFN_vkGetSwapchainImagesKHR get;
    PFN_vkAcquireNextImageKHR acquire;
    PFN_vkQueuePresentKHR present;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR caps;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR formats;
    PFN_vkCreateXcbSurfaceKHR surface_make;
} win;
static volatile sig_atomic_t told_to_quit;
static atomic_int told_to_show;                /* a signal: SIGUSR1, SIGUSR2 or none */
static struct { atomic_bool stop; double worst; unsigned frames, late; struct { double at, ms, part_ms; const char *part; } lates[200]; } show;     /* late: more than 100 ms after the frame before; at: when that one was shown (CLOCK_REALTIME); part: what took longest */

static void window_open(const char *title)
{
    void *lib = dlopen("libxcb.so.1", RTLD_NOW);
    if (!lib) die("libxcb.so.1", 0);
#define XCB(name) if (!(*(void **)&xcb.name = dlsym(lib, "xcb_" #name))) die("xcb_" #name, 0);
    XCB(connect) XCB(get_setup) XCB(setup_roots_iterator) XCB(generate_id) XCB(create_window) XCB(change_property) XCB(map_window) XCB(get_geometry)
    XCB(get_geometry_reply) XCB(poll_for_event) XCB(flush) XCB(intern_atom) XCB(intern_atom_reply) XCB(send_event)
    win.x = xcb.connect(NULL, NULL);
    const struct xcb_screen *screen = xcb.setup_roots_iterator(xcb.get_setup(win.x)).data;
    if (!screen) die("no X server", 0);
    win.id = xcb.generate_id(win.x);
    win.root = screen->root;
    xcb.create_window(win.x, 0, win.id, screen->root, 160, 120, 800, 600, 0, 1, screen->visual, 0, NULL);
    xcb.change_property(win.x, 0, win.id, 39 /* WM_NAME */, 31 /* STRING */, 8, strlen(title), title);
    const uint32_t hints[18] = { 1 | 2 | 512, 160, 120, 800, 600, [17] = 10 };       /* WM_NORMAL_HINTS: the user's place and size, for the window without its frame */
    xcb.change_property(win.x, 0, win.id, 40, 41, 32, 18, hints);
    xcb.map_window(win.x, win.id);
    xcb.flush(win.x);
#define GET(field, name) if (!(win.field = (PFN_##name)vkGetInstanceProcAddr(instance, #name))) die(#name, 0);
    GET(create, vkCreateSwapchainKHR) GET(destroy, vkDestroySwapchainKHR) GET(get, vkGetSwapchainImagesKHR) GET(acquire, vkAcquireNextImageKHR)
    GET(present, vkQueuePresentKHR) GET(caps, vkGetPhysicalDeviceSurfaceCapabilitiesKHR) GET(formats, vkGetPhysicalDeviceSurfaceFormatsKHR)
    GET(surface_make, vkCreateXcbSurfaceKHR)
    const VkXcbSurfaceCreateInfoKHR s = { .sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, .connection = win.x, .window = win.id };
    VK(win.surface_make(instance, &s, NULL, &win.surface));
    VK(buffer_make(&win.square, 64 * 64 * 4 + 8 * 2 * CELL * CELL * 4, -1, true));
    memset(win.square.map, 0xff, 64 * 64 * 4);
}

/* Asks the window manager, as programs do. */
static void ask(const char *what, uint32_t a, const char *b, uint32_t d)
{
    const char *names[2] = { what, b };
    uint32_t atoms[2] = {0};
    for (int i = 0; i < 2 && names[i]; i++) {
        struct xcb_atom *r = xcb.intern_atom_reply(win.x, xcb.intern_atom(win.x, 0, (uint16_t)strlen(names[i]), names[i]), NULL);
        if (!r) die(names[i], 0);
        atoms[i] = r->atom;
        free(r);
    }
    const struct xcb_message m = { .type = 33 /* ClientMessage */, .format = 32, .window = win.id, .kind = atoms[0], .data = { a, atoms[1], 0, d } };
    xcb.send_event(win.x, 0, win.root, 0x180000 /* to the window manager */, (const char *)&m);
}

static void show_as(bool full)
{
    ask("_NET_WM_STATE", full, "_NET_WM_STATE_FULLSCREEN", 1);
    ask("_NET_ACTIVE_WINDOW", 2 /* as a task bar asks */, NULL, 0);
    xcb.flush(win.x);
}

static void swapchain_make(void)
{
    VkSurfaceFormatKHR formats[64];
    VkSurfaceCapabilitiesKHR caps;
    uint32_t n = 64, pick = 0;
    VK(win.formats(physical, win.surface, &n, formats));
    for (uint32_t i = n; i-- > 0; ) if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) pick = i;
    VK(win.caps(physical, win.surface, &caps));
    const VkSwapchainKHR old = win.chain;
    const VkSwapchainCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = win.surface, .minImageCount = caps.minImageCount > 3 ? caps.minImageCount : 3,
        .imageFormat = formats[pick].format, .imageColorSpace = formats[pick].colorSpace, .imageExtent = caps.currentExtent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE, .oldSwapchain = old };
    VK(win.create(device, &info, NULL, &win.chain));
    if (old) win.destroy(device, old, NULL);
    win.width = caps.currentExtent.width;
    win.height = caps.currentExtent.height;
    const bool bgra = formats[pick].format == VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t *cell = (uint32_t *)win.square.map + 64 * 64;
    for (unsigned colour = 0; colour < 8; colour++)
        for (unsigned i = 0; i < 2 * CELL * CELL; i++)
            *cell++ = 0xff000000u | (colour >> 1 & 1) * 0xff00u | (colour >> 2) * (bgra ? 0xff0000u : 0xffu) | (colour & 1) * (bgra ? 0xffu : 0xff0000u);
    win.count = 8;
    win.used = 0;
    VK(win.get(device, win.chain, &win.count, win.images));
}

static void image_barrier(VkCommandBuffer c, VkImage image, VkImageLayout from, VkImageLayout to)
{
    const VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* What the frame did last, and the part of it that took longest. */
static struct { double from, ms; const char *name; } part;
static void part_end(const char *name)
{
    const double t = now(), ms = (t - part.from) * 1000;
    if (ms > part.ms) part.ms = ms, part.name = name;
    part.from = t;
}

/* One frame after the other, as a game's render thread. */
static void *render(void *unused)
{
    static const VkClearColorValue colours[3] = { {{ .8f, .1f, .1f, 1 }}, {{ .1f, .8f, .1f, 1 }}, {{ .1f, .1f, .8f, 1 }} };
    const VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    const VkImageSubresourceRange whole = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    struct { struct commands c; VkSemaphore free, done; bool pending; } f[FRAMES] = {0};
    (void)unused;
    for (int i = 0; i < FRAMES; i++) {
        commands_make(&f[i].c);
        VK(vkCreateSemaphore(device, &semaphore, NULL, &f[i].free));
        VK(vkCreateSemaphore(device, &semaphore, NULL, &f[i].done));
    }
    swapchain_make();
    const double start = now();
    double last = 0;
    for (unsigned n = 0; !show.stop; n++) {
        const unsigned at = n % FRAMES;
        uint32_t image;
        for (void *event; (event = xcb.poll_for_event(win.x)); ) free(event);
        const int told = atomic_exchange(&told_to_show, 0);
        if (told) show_as(told == SIGUSR1);
        if (f[at].pending) {
            VK(vkWaitForFences(device, 1, &f[at].c.fence, VK_TRUE, UINT64_MAX));
            VK(vkResetFences(device, 1, &f[at].c.fence));
            f[at].pending = false;
        }
        part_end("its GPU work");
        VkResult r = win.acquire(device, win.chain, UINT64_MAX, f[at].free, VK_NULL_HANDLE, &image);
        part_end("a free image");
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            pthread_mutex_lock(&queue_lock);
            vkDeviceWaitIdle(device);
            pthread_mutex_unlock(&queue_lock);
            swapchain_make();
            last = 0;                                                         /* a new size is not a late frame */
            continue;
        }
        if (r != VK_SUBOPTIMAL_KHR) VK(r);
        const VkCommandBuffer c = f[at].c.buffer;
        const double t = now() - start;
        commands_begin(&f[at].c);
        image_barrier(c, win.images[image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(c, win.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colours[(unsigned)(t * 2) % 3], 1, &whole);
        image_barrier(c, win.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkBufferImageCopy square = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)((uint64_t)(t * 200) % (win.width - 64)), (int32_t)win.height / 2 - 32, 0 }, .imageExtent = { 64, 64, 1 } };
        vkCmdCopyBufferToImage(c, win.square.handle, win.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &square);
        VkBufferImageCopy cells[CELLS];
        for (unsigned i = 0; i < CELLS; i++)
            cells[i] = (VkBufferImageCopy){ .bufferOffset = 64 * 64 * 4 + stamp_colour(n, i) * 2 * CELL * CELL * 4,
                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageOffset = { STRIP_X + i * CELL, 0, 0 }, .imageExtent = { CELL, 2 * CELL, 1 } };
        if (win.width >= STRIP_X + CELLS * CELL && win.height >= 2 * CELL)
            vkCmdCopyBufferToImage(c, win.square.handle, win.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, CELLS, cells);
        image_barrier(c, win.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        VK(vkEndCommandBuffer(c));
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &f[at].free,
            .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &c, .signalSemaphoreCount = 1, .pSignalSemaphores = &f[at].done };
        const VkPresentInfoKHR p = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &f[at].done,
            .swapchainCount = 1, .pSwapchains = &win.chain, .pImageIndices = &image };
        part_end("recording");
        pthread_mutex_lock(&queue_lock);
        part_end("the loading threads' submits");
        VK(vkQueueSubmit(queue, 1, &submit, f[at].c.fence));
        part_end("submitting");
        r = win.present(queue, &p);
        pthread_mutex_unlock(&queue_lock);
        part_end("showing");
        f[at].pending = true;
        struct xcb_geometry *g = xcb.get_geometry_reply(win.x, xcb.get_geometry(win.x, win.id), NULL);
        const bool resized = g && (g->width != win.width || g->height != win.height);
        free(g);
        part_end("the X server");
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR || resized) {
            pthread_mutex_lock(&queue_lock);
            vkDeviceWaitIdle(device);
            pthread_mutex_unlock(&queue_lock);
            swapchain_make();
            last = 0;
            continue;
        }
        VK(r);
        const double shown = now();
        if (last && shown - last > show.worst) show.worst = shown - last;
        if (last && shown - last > 0.1) {
            if (show.late < sizeof show.lates / sizeof *show.lates) {
                struct timespec wall;
                clock_gettime(CLOCK_REALTIME, &wall);
                show.lates[show.late].at = wall.tv_sec + wall.tv_nsec / 1e9 - (now() - last);
                show.lates[show.late].ms = (shown - last) * 1000;
                show.lates[show.late].part_ms = part.ms;
                show.lates[show.late].part = part.name;
            }
            show.late++;
        }
        last = shown;
        part.ms = 0;
        show.frames++;
    }
    return NULL;
}

/* ---- files, play ---- */
static int files(const char *dir, uint64_t mib)
{
    uint64_t *block = malloc(MIB);
    char path[4096];
    for (uint64_t at = 0; at < mib; at += FILE_MIB) {
        snprintf(path, sizeof path, "%s/%03llu", dir, (unsigned long long)(at / FILE_MIB));
        const int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        for (uint64_t m = at; m < at + FILE_MIB; m++) {
            for (uint64_t w = 0; w < WORDS(MIB); w++) block[w] = word(m * WORDS(MIB) + w);
            if (fd < 0 || write(fd, block, MIB) != (ssize_t)MIB) die(path, errno);
        }
        if (fsync(fd) || close(fd)) die(path, errno);
    }
    printf("{\"files_mib\": %llu}\n", (unsigned long long)mib);
    return 0;
}

static struct {
    int fd[256];
    unsigned nfiles, nbuffers, level;
    uint64_t *own, own_bytes;
    struct buffer *buffers, staging[THREADS];
    uint64_t *bytes, *place, load;            /* per buffer: its size, where in the files its resource starts; of every MiB, load bytes come from the disk */
    uint64_t *gone;                           /* per buffer: pages of its resource that had been thrown out before the level began */
    uint64_t files, next_place;               /* bytes of all files; where the next level starts to read */
    atomic_ullong again;                      /* pages thrown out in this level and read from the disk for a second time */
    struct commands commands[THREADS];
    atomic_uint next;
    unsigned refused;                         /* before this level */
    uint64_t told;                            /* MiB in all heaps, as the program was told when it started */
    _Atomic uint64_t held;                    /* bytes in this level's buffers */
    atomic_uint beyond;                       /* buffers it did not get when it had more than it was told: that is no fault */
    atomic_ullong read;
    atomic_ullong waited_us;                  /* the loaders' first writes to pages of the game's own memory in this level, all threads together: nearly all of it is swap */
    pthread_barrier_t begin, end;
    struct slowest { double s, at, no_cpu; long reads; uint64_t bytes; } slowest[THREADS];      /* the buffer that took longest: at (CLOCK_REALTIME) its end, without a CPU, pages read meanwhile */
} game;

/* Sizes as a game's: most of them small, most of the memory in the big ones. Scaled so that they fill gpu_mib. */
static void sizes(uint64_t gpu_mib)
{
    double sum = 0;
    for (unsigned i = 0; i < game.nbuffers; i++) {
        const uint64_t dice = word(i * 8191 + 77);
        const unsigned kind = dice % 100;
        const double base = kind < 60 ? 64 << 10 : kind < 90 ? 1 << 20 : 8 << 20;
        sum += game.bytes[i] = base * (1 + (dice >> 32) % 1024 / 341.0);
    }
    for (unsigned i = 0; i < game.nbuffers; i++) {
        const uint64_t bytes = game.bytes[i] * (gpu_mib * (double)MIB / sum);
        game.bytes[i] = bytes < 4096 ? 4096 : bytes > 32 * MIB ? 32 * MIB : bytes & ~4095ull;
    }
}

/* What buffer @i's resource has on the disk. */
static uint64_t resource(unsigned i)
{
    const uint64_t size = game.bytes[i], bytes = (size * game.load / MIB + 4095) & ~4095ull;
    return bytes > SLOT ? SLOT : bytes > size ? size : bytes;
}

/* The part of @bytes at @at that lies in one file. */
static uint64_t in_file(uint64_t at, uint64_t bytes)
{
    const uint64_t left = FILE_MIB * MIB - at % (FILE_MIB * MIB);
    return bytes < left ? bytes : left;
}

/* Pages of a resource that were in memory once and were thrown out: cachestat(2). */
static uint64_t thrown_out(uint64_t at, uint64_t bytes)
{
    uint64_t pages = 0;
    for (uint64_t n; bytes; at = (at + n) % game.files, bytes -= n) {
        struct { uint64_t off, len; } range = { at % (FILE_MIB * MIB), n = in_file(at, bytes) };
        struct { uint64_t cached, dirty, writeback, evicted, recently; } seen;
        if (syscall(451, game.fd[at / (FILE_MIB * MIB)], &range, &seen, 0)) die("cachestat", errno);
        pages += seen.evicted;
    }
    return pages;
}

/* The level's resources: one after the other in the files, in another order than the buffers', from where the last level stopped. */
static void places(void)
{
    const unsigned step = 1777;                                               /* a prime: every buffer comes up once */
    if (game.nbuffers % step == 0) die("buffers", game.nbuffers);
    for (unsigned n = 0, i = 0; n < game.nbuffers; n++, i = (i + step) % game.nbuffers) {
        game.place[i] = game.next_place;
        game.gone[i] = thrown_out(game.place[i], resource(i));
        game.next_place = (game.next_place + resource(i)) % game.files;
    }
}

/* Makes buffers until the level has them all. What it reads from the disk goes through its own memory to the GPU, as a game unpacks it. */
static void *loader(void *arg)
{
    const unsigned me = (uintptr_t)arg;
    struct commands *c = &game.commands[me];
    uint8_t *raw = malloc(SLOT);
    const int stat = open("/proc/thread-self/schedstat", O_RDONLY);
    for (;;) {
        pthread_barrier_wait(&game.begin);
        for (unsigned i; (i = atomic_fetch_add(&game.next, 1)) < game.nbuffers; ) {
            const uint64_t dice = word(i * 3 + game.level * 1000003ull), size = game.bytes[i], bytes = resource(i), place = game.place[i];
            struct rusage use;
            getrusage(RUSAGE_THREAD, &use);
            const long reads = use.ru_majflt;
            const double queued = no_cpu(stat), t = now();
            const VkResult r = buffer_make(&game.buffers[i], size, -1, false);
            const double took = now() - t;
            if (took > game.slowest[me].s) {
                struct timespec wall;
                clock_gettime(CLOCK_REALTIME, &wall);
                getrusage(RUSAGE_THREAD, &use);
                game.slowest[me] = (struct slowest){ took, wall.tv_sec + wall.tv_nsec / 1e9, no_cpu(stat) - queued, use.ru_majflt - reads, size };
            }
            if (r != VK_SUCCESS) {
                /* beside the buffers: the loaders' staging, and the window's images, fullscreen, too */
                atomic_fetch_add((game.held + size) / MIB + THREADS * SLOT / MIB + 192 > game.told ? &game.beyond : &refused, 1);
                atomic_store(&why, r);
                continue;
            }
            atomic_fetch_add(&game.held, size);
            uint64_t again = 0;
            for (uint64_t at = 0, step; at < bytes; at += step) {
                const uint64_t from = (place + at) % game.files;
                step = in_file(from, bytes - at < MIB ? bytes - at : MIB);
                again += thrown_out(from, step);
                if (pread(game.fd[from / (FILE_MIB * MIB)], raw + at, step, from % (FILE_MIB * MIB)) != (ssize_t)step) die("read", errno);
            }
            atomic_fetch_add(&game.read, bytes);
            if (again > game.gone[i]) atomic_fetch_add(&game.again, again - game.gone[i]);
            const uint64_t *in = (uint64_t *)raw;
            uint64_t *own = game.own + WORDS((dice % (game.own_bytes - SLOT)) & ~4095ull), *stage = game.staging[me].map;
            const double touch = now();
            for (uint64_t w = 0; w < WORDS(bytes); w += 512) *(volatile uint64_t *)&own[w] = 0;
            atomic_fetch_add(&game.waited_us, (now() - touch) * 1e6);
            for (uint64_t w = 0, from = WORDS(place); w < WORDS(bytes); w++, from++) {
                if (from == WORDS(game.files)) from = 0;
                if (in[w] != word(from)) { atomic_fetch_add(&wrong, 1); break; }
                own[w] = in[w] ^ i;
                stage[w] = in[w];
            }
            commands_begin(c);
            vkCmdCopyBuffer(c->buffer, game.staging[me].handle, game.buffers[i].handle, 1, &(VkBufferCopy){ .size = bytes });
            if (size > bytes) vkCmdFillBuffer(c->buffer, game.buffers[i].handle, size - 4096 < bytes ? bytes : size - 4096, VK_WHOLE_SIZE, i);
            commands_run(c);
        }
        pthread_barrier_wait(&game.end);
    }
}

/* Every sixteenth buffer: its first 4 KiB are what the disk had, its last word is its number. */
static void check_buffers(void)
{
    struct commands *c = &game.commands[0];
    uint64_t *seen = game.staging[0].map;
    for (unsigned i = game.level % 16; i < game.nbuffers; i += 16) {
        const VkBuffer b = game.buffers[i].handle;
        if (!b) continue;
        const uint64_t size = game.bytes[i], bytes = resource(i);
        commands_begin(c);
        vkCmdCopyBuffer(c->buffer, b, game.staging[0].handle, 1, &(VkBufferCopy){ .size = 4096 });
        vkCmdCopyBuffer(c->buffer, b, game.staging[0].handle, 1, &(VkBufferCopy){ .srcOffset = size - 4, .dstOffset = 4096, .size = 4 });
        commands_run(c);
        bool good = bytes >= size || bytes >= SLOT || *(uint32_t *)(seen + 512) == i;
        for (unsigned w = 0; w < 512 && good; w++) good = seen[w] == word(WORDS(game.place[i]) + w);
        if (!good) atomic_fetch_add(&wrong, 1);
    }
}

static void quit(int sig)
{
    (void)sig;
    told_to_quit = 1;
}

static void show_later(int sig)
{
    told_to_show = sig;
}

static int play(const char *dir, uint64_t gpu_mib, uint64_t own_mib, uint64_t read_mib, unsigned levels, unsigned nbuffers)
{
    char path[4096];
    signal(SIGTERM, quit);
    signal(SIGUSR1, show_later);
    signal(SIGUSR2, show_later);
    for (; game.nfiles < 256; game.nfiles++) {
        snprintf(path, sizeof path, "%s/%03u", dir, game.nfiles);
        if ((game.fd[game.nfiles] = open(path, O_RDONLY)) < 0) break;
        posix_fadvise(game.fd[game.nfiles], 0, 0, POSIX_FADV_DONTNEED);
    }
    if (!game.nfiles) die("no files", errno);
    game.files = game.nfiles * FILE_MIB * MIB;
    open_device(true);
    window_open("cube: a game's load");                 /* vulkan_windows.py finds windows by "cube" */
    pthread_t threads[THREADS], pulse, picture;
    pthread_create(&pulse, NULL, beat, NULL);
    pthread_create(&picture, NULL, render, NULL);
    /* like an engine: one large reservation, committed bit by bit */
    game.own_bytes = own_mib * MIB;
    game.own = mmap(NULL, 16 * game.own_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (game.own == MAP_FAILED || mprotect(game.own, game.own_bytes, PROT_READ | PROT_WRITE)) die("reserve", errno);
    for (uint32_t i = 0; i < memory.memoryHeapCount; i++) game.told += memory.memoryHeaps[i].size / MIB;
    game.nbuffers = nbuffers;
    game.buffers = calloc(nbuffers, sizeof *game.buffers);
    game.bytes = calloc(nbuffers, sizeof *game.bytes);
    game.place = calloc(nbuffers, sizeof *game.place);
    game.gone = calloc(nbuffers, sizeof *game.gone);
    sizes(gpu_mib);
    pthread_barrier_init(&game.begin, NULL, THREADS + 1);
    pthread_barrier_init(&game.end, NULL, THREADS + 1);
    for (uintptr_t i = 0; i < THREADS; i++) {
        VK(buffer_make(&game.staging[i], SLOT, -1, true));
        commands_make(&game.commands[i]);
        pthread_create(&threads[i], NULL, loader, (void *)i);
    }
    const char *names[] = { "pswpin", "pswpout", "pgmajfault", "oom_kill", "swap_ra", "swap_ra_hit" };
    enum { NAMES = sizeof names / sizeof *names };
    bool good = true;
    for (game.level = 0; game.level < levels && !told_to_quit; game.level++) {
        long long before[NAMES];
        for (int i = 0; i < NAMES; i++) before[i] = proc("/proc/vmstat", names[i]);
        const double start = now();
        for (unsigned i = 0; i < nbuffers; i++) buffer_free(&game.buffers[i]);
        const double freed = now();
        game.load = read_mib * MIB / gpu_mib / (game.level ? 10 : 1);
        game.next = game.read = game.again = game.held = game.beyond = game.waited_us = 0;
        places();
        memset(game.slowest, 0, sizeof game.slowest);
        pthread_barrier_wait(&game.begin);
        for (uint64_t at = 0; !game.level && at < game.own_bytes; at += 4096) game.own[WORDS(at)] = word(at);     /* its own data */
        pthread_barrier_wait(&game.end);
        const double loaded = now();
        check_buffers();
        struct slowest slowest = game.slowest[0];
        uint64_t got = 0;
        for (unsigned i = 1; i < THREADS; i++) if (game.slowest[i].s > slowest.s) slowest = game.slowest[i];
        for (unsigned i = 0; i < nbuffers; i++) if (game.buffers[i].handle) got += game.bytes[i];
        const long long own = proc("/proc/self/status", "RssAnon") + proc("/proc/self/status", "VmSwap");
        printf("{\"level\": %u, \"seconds\": %.2f, \"free_s\": %.2f, \"read_mib\": %llu, \"read_again_percent\": %.2f, \"gpu_mib\": %llu, \"asked_mib\": %llu, \"slowest_buffer_ms\": %.0f, "
               "\"own_mib\": %lld, \"told_mib\": %llu, \"beyond_told\": %u, \"frames\": %u, \"late_frames\": %u, \"worst_frame_ms\": %.0f, \"freeze_ms\": %.0f, \"freeze_no_cpu_ms\": %.0f, \"freeze_page_reads\": %ld, \"wrong\": %d, \"refused\": %d, \"why\": %d",
               game.level, loaded - start, freed - start, game.read / MIB, game.read ? 100.0 * 4096 * game.again / game.read : 0.0, (unsigned long long)(got / MIB), (unsigned long long)gpu_mib, slowest.s * 1000,
               own >> 10, (unsigned long long)game.told, game.beyond, show.frames, show.late, show.worst * 1000, worst_beat * 1000, worst_no_cpu * 1000, worst_reads, wrong, refused - game.refused, why);
        game.refused = refused;
        printf(", \"own_wait_ms\": %.0f, \"slowest\": {\"at\": %.2f, \"kib\": %llu, \"no_cpu_ms\": %.0f, \"page_reads\": %ld}", game.waited_us / 1e3, slowest.at, (unsigned long long)slowest.bytes >> 10,
               slowest.no_cpu * 1000, slowest.reads);
        for (int i = 0; i < NAMES; i++) {
            const long long d = proc("/proc/vmstat", names[i]) - before[i];
            printf(", \"%s\": %lld", names[i], d);
            if (i == 3 && d) good = false;
        }
        printf("}\n");
        fflush(stdout);
    }
    while (!told_to_quit) usleep(20000);
    show.stop = true;
    pthread_join(picture, NULL);
    good = good && !wrong && !refused && game.level == levels;
    printf("{\"end\": true, \"levels\": %u, \"frames\": %u, \"late_frames\": %u, \"worst_frame_ms\": %.0f, \"freeze_ms\": %.0f, \"wrong\": %d, "
           "\"refused\": %d, \"late\": [", game.level, show.frames, show.late, show.worst * 1000, worst_beat * 1000, wrong, refused);
    for (unsigned i = 0; i < show.late && i < sizeof show.lates / sizeof *show.lates; i++)
        printf("%s[%.1f, %.0f, \"%s\", %.0f]", i ? ", " : "", show.lates[i].at, show.lates[i].ms, show.lates[i].part, show.lates[i].part_ms);
    printf("]}\n");
    fflush(stdout);
    _exit(good ? 0 : 1);                                /* as a game that is closed: nothing is freed first */
}

/* ---- show, frames: windows with numbered frames and nothing else ---- */
static int shown(void)
{
    printf("{\"program\": %u, \"frames\": %u}\n", getpid() & 255, show.frames);
    return 0;
}

static int show_only(const char *title)
{
    pthread_t picture;
    signal(SIGTERM, quit);
    signal(SIGUSR1, show_later);
    signal(SIGUSR2, show_later);
    open_device(true);
    window_open(title);
    pthread_create(&picture, NULL, render, NULL);
    while (!told_to_quit) usleep(20000);
    show.stop = true;
    pthread_join(picture, NULL);
    return shown();
}

static struct {
    unsigned (*CreateShader)(unsigned), (*CreateProgram)(void);
    void (*ShaderSource)(unsigned, int, const char *const *, const int *), (*CompileShader)(unsigned), (*AttachShader)(unsigned, unsigned), (*LinkProgram)(unsigned);
    void (*GetProgramiv)(unsigned, unsigned, int *), (*UseProgram)(unsigned), (*DeleteShader)(unsigned), (*DeleteProgram)(unsigned), (*Rectf)(float, float, float, float);
} gl;

/* Fills the scissor with a shader that nobody has built before. */
static void new_shader(unsigned lines)
{
    static char text[1 << 18];
    const char *source = text;
    size_t n = sprintf(text, "void main() { vec4 c = gl_FragCoord * 0.01;\n");
    int linked = 0;
    for (unsigned i = 0; i < lines && n < sizeof(text) - 256; i++)
        n += sprintf(text + n, "c = sin(c.yzwx * %u.%03u + vec4(0.%03u, 0.1, 0.2, 0.%03u));\n", 1 + i % 7, (show.frames * 7 + i) % 1000, (show.frames + i * 3) % 1000, getpid() % 1000);
    sprintf(text + n, "gl_FragColor = abs(c) * 0.3; }\n");
    const unsigned shader = gl.CreateShader(0x8b30 /* GL_FRAGMENT_SHADER */), program = gl.CreateProgram();
    gl.ShaderSource(shader, 1, &source, NULL);
    gl.CompileShader(shader);
    gl.AttachShader(program, shader);
    gl.LinkProgram(program);
    gl.GetProgramiv(program, 0x8b82 /* GL_LINK_STATUS */, &linked);
    if (!linked) die("a new shader", 0);
    gl.UseProgram(program);
    gl.Rectf(-1, -1, 1, 1);
    gl.UseProgram(0);
    gl.DeleteShader(shader);
    gl.DeleteProgram(program);
}

static int frames(const char *driver, unsigned pause_ms, const char *title, unsigned build_ms)
{
    static struct {
        bool (*Init)(uint32_t);
        bool (*SetHint)(const char *, const char *);
        void *(*CreateWindow)(const char *, int, int, uint64_t);
        void *(*GL_CreateContext)(void *);
        bool (*GL_SetSwapInterval)(int);
        bool (*GL_SwapWindow)(void *);
        void *(*GL_GetProcAddress)(const char *);
        bool (*GetWindowSizeInPixels)(void *, int *, int *);
        bool (*SetWindowFullscreen)(void *, bool);
        bool (*PollEvent)(void *);
    } sdl;
    void *lib = dlopen("libSDL3.so.0", RTLD_NOW);
    if (!lib) die("libSDL3.so.0", 0);
#define SDL(name) if (!(*(void **)&sdl.name = dlsym(lib, "SDL_" #name))) die("SDL_" #name, 0);
    SDL(Init) SDL(SetHint) SDL(CreateWindow) SDL(GL_CreateContext) SDL(GL_SetSwapInterval) SDL(GL_SwapWindow) SDL(GL_GetProcAddress)
    SDL(GetWindowSizeInPixels) SDL(SetWindowFullscreen) SDL(PollEvent)
    signal(SIGTERM, quit);
    signal(SIGUSR1, show_later);
    signal(SIGUSR2, show_later);
    sdl.SetHint("SDL_VIDEO_DRIVER", driver);
    if (!sdl.Init(0x20 /* video */)) die("SDL_Init", 0);
    void *window = sdl.CreateWindow(title, 800, 120, 2 /* OpenGL */);
    if (!window || !sdl.GL_CreateContext(window)) die("a window with OpenGL", 0);
    sdl.GL_SetSwapInterval(build_ms ? 0 : 1);   /* one that builds goes on behind a fullscreen window, too */
    void (*clear_colour)(float, float, float, float), (*clear)(unsigned), (*scissor)(int, int, int, int), (*enable)(unsigned);
    *(void **)&clear_colour = sdl.GL_GetProcAddress("glClearColor");
    *(void **)&clear = sdl.GL_GetProcAddress("glClear");
    *(void **)&scissor = sdl.GL_GetProcAddress("glScissor");
    *(void **)&enable = sdl.GL_GetProcAddress("glEnable");
    enable(0x0c11 /* GL_SCISSOR_TEST */);
#define GL(name) if (!(*(void **)&gl.name = sdl.GL_GetProcAddress("gl" #name))) die("gl" #name, 0);
    GL(CreateShader) GL(CreateProgram) GL(ShaderSource) GL(CompileShader) GL(AttachShader) GL(LinkProgram) GL(GetProgramiv) GL(UseProgram) GL(DeleteShader) GL(DeleteProgram) GL(Rectf)
    unsigned lines = 1;
    double shown_at = now();
    for (uint64_t event[16]; !told_to_quit; show.frames++) {
        int width, height;
        while (sdl.PollEvent(event)) ;
        const int told = atomic_exchange(&told_to_show, 0);
        if (told) sdl.SetWindowFullscreen(window, told == SIGUSR1);
        sdl.GetWindowSizeInPixels(window, &width, &height);
        scissor(0, 0, width, height);
        clear_colour(0.2f, 0.2f, 0.25f, 1);
        clear(0x4000 /* GL_COLOR_BUFFER_BIT */);
        if (build_ms) {
            scissor(0, 0, width, 40);
            new_shader(lines);
        }
        for (unsigned i = 0; i < CELLS; i++) {
            const unsigned colour = stamp_colour(show.frames, i);
            scissor(STRIP_X + i * CELL, height - 2 * CELL, CELL, 2 * CELL);
            clear_colour(colour >> 2, colour >> 1 & 1, colour & 1, 1);
            clear(0x4000);
        }
        if (!sdl.GL_SwapWindow(window)) die("SDL_GL_SwapWindow", 0);
        if (build_ms) {
            const double took = (now() - shown_at) * 1000;
            shown_at = now();
            if (took > 1.5 * build_ms) lines = lines > 1 ? lines / 2 : 1;
            else if (took < build_ms && show.frames % 3 == 0 && lines < 200) lines++;
        }
        if (pause_ms) usleep(pause_ms * 1000);
    }
    return shown();
}

/* ---- big: GPU memory from every heap while other programs grow ---- */
static void grower(uint64_t bytes, int ready)
{
    uint64_t *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) _exit(3);
    for (uint64_t w = 0; w < WORDS(bytes); w += 512) {                        /* 64 MiB a second */
        m[w] = word(w);
        if (w % WORDS(4 * MIB) == 0) usleep(62500);
    }
    close(ready);                                                             /* the GPU program waits for this */
    pause();
}

static int big(uint64_t mib, uint64_t grow_mib, unsigned hold_s)
{
    const long long available = proc("/proc/meminfo", "MemAvailable"), killed = proc("/proc/vmstat", "oom_kill");
    int ready[2];
    pid_t programs[4];
    if (pipe(ready)) die("pipe", errno);
    for (int i = 0; i < 4; i++)
        if (!(programs[i] = fork())) grower(grow_mib * MIB / 4, ready[1]);
    close(ready[1]);
    /* the GPU part is a program of its own: its exit has to give everything back */
    int result[2];
    if (pipe(result)) die("pipe", errno);
    const pid_t gpu = fork();
    if (!gpu) {
        open_device(false);
        pthread_t pulse;
        pthread_create(&pulse, NULL, beat, NULL);
        struct commands c;
        uint64_t heaps_mib = 0;
        commands_make(&c);
        for (uint32_t t = 0; !mib && t < memory.memoryHeapCount; t++) heaps_mib += memory.memoryHeaps[t].size / MIB;
        mib = mib ? mib : heaps_mib - 2 * PIECE / MIB;                        /* less what the check buffer and the rounding take */
        const unsigned want = mib * MIB / PIECE;
        struct buffer *held = calloc(want, sizeof *held), check = {0};
        VK(buffer_make(&check, PIECE, -1, true));
        unsigned n = 0, from[VK_MAX_MEMORY_HEAPS] = {0};
        double slowest = 0;
        VkResult r = VK_SUCCESS;
        for (uint32_t heap = 0; heap < memory.memoryHeapCount; heap++)
            while (n < want) {
                const double t = now();
                if ((r = buffer_make(&held[n], PIECE, heap, false)) != VK_SUCCESS) break;
                commands_begin(&c);
                vkCmdFillBuffer(c.buffer, held[n].handle, 0, PIECE, 0x5a000000u + n);
                commands_run(&c);
                if (now() - t > slowest) slowest = now() - t;
                n++;
                from[heap]++;
            }
        char done;
        while (read(ready[0], &done, 1) == 1) ;                               /* until every program has grown (or died) */
        int bad = 0;
        for (unsigned i = 0; i < n; i++) {
            commands_begin(&c);
            vkCmdCopyBuffer(c.buffer, held[i].handle, check.handle, 1, &(VkBufferCopy){ .size = PIECE });
            commands_run(&c);
            const uint32_t *seen = (const uint32_t *)check.map;
            for (uint64_t w = 0; w < PIECE / 4; w += 1024) if (seen[w] != 0x5a000000u + i) { bad++; break; }
        }
        sleep(hold_s);
        stop_beat = true;
        pthread_join(pulse, NULL);
        char text[512];
        int len = snprintf(text, sizeof text, "\"gpu_mib\": %llu, \"asked_mib\": %llu, \"heaps\": [", n * PIECE / MIB, (unsigned long long)mib);
        for (uint32_t h = 0; h < memory.memoryHeapCount; h++)
            len += snprintf(text + len, sizeof text - len, "%s{\"mib\": %llu, \"local\": %d, \"got_mib\": %llu}", h ? ", " : "",
                            (unsigned long long)memory.memoryHeaps[h].size >> 20, memory.memoryHeaps[h].flags & 1, from[h] * PIECE / MIB);
        len += snprintf(text + len, sizeof text - len, "], \"refused\": %d, \"wrong\": %d, \"slowest_piece_ms\": %.0f, \"freeze_ms\": %.0f",
                        n < want ? r : 0, bad, slowest * 1000, worst_beat * 1000);
        if (write(result[1], text, len) != len) _exit(4);
        _exit(n == want && !bad && worst_beat < 1.0 ? 0 : 1);                 /* no vkDestroy*: as a game that is closed */
    }
    close(result[1]);
    close(ready[0]);
    char text[513] = "";
    ssize_t len = 0;
    for (ssize_t got; len < 512 && (got = read(result[0], text + len, 512 - len)) > 0; ) len += got;
    text[len] = 0;
    int status;
    waitpid(gpu, &status, 0);
    int died = 0;
    for (int i = 0; i < 4; i++) {
        if (waitpid(programs[i], NULL, WNOHANG)) died++;
        else { kill(programs[i], SIGKILL); waitpid(programs[i], NULL, 0); }
    }
    long long lost = 0;
    for (int i = 0; i < 50; i++) {                                            /* 5 s for the pages to come back */
        lost = (available - proc("/proc/meminfo", "MemAvailable")) >> 10;
        if (lost < 128) break;
        usleep(100000);
    }
    const long long kills = proc("/proc/vmstat", "oom_kill") - killed;
    printf("{%s%s\"gpu_exit\": %d, \"programs_died\": %d, \"oom_kill\": %lld, \"not_back_mib\": %lld}\n", text, len ? ", " : "",
           WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status), died, kills, lost > 0 ? lost : 0);
    return WIFEXITED(status) && !WEXITSTATUS(status) && !died && !kills && lost < 128 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "files")) return files(argv[2], strtoull(argv[3], NULL, 0));
    if (argc == 8 && !strcmp(argv[1], "play"))
        return play(argv[2], strtoull(argv[3], NULL, 0), strtoull(argv[4], NULL, 0), strtoull(argv[5], NULL, 0), atoi(argv[6]), atoi(argv[7]));
    if (argc == 3 && !strcmp(argv[1], "show")) return show_only(argv[2]);
    if ((argc == 5 || argc == 6) && !strcmp(argv[1], "frames")) return frames(argv[2], atoi(argv[3]), argv[4], argc == 6 ? atoi(argv[5]) : 0);
    if (argc == 5 && !strcmp(argv[1], "big")) return big(strtoull(argv[2], NULL, 0), strtoull(argv[3], NULL, 0), atoi(argv[4]));
    fprintf(stderr, "usage: game_load files DIR MIB | play DIR GPU_MIB OWN_MIB READ_MIB LEVELS BUFFERS | show TITLE | frames wayland|x11 PAUSE_MS TITLE [BUILD_MS] | big MIB GROW_MIB HOLD_S\n");
    return 2;
}
