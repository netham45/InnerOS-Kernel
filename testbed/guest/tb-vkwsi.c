/* Guest Vulkan (Venus) window probe for the memory test bed: a Vulkan swapchain image read back through the X server.
 *
 *   tb-vkwsi [--size S] [--seconds D] [--name NAME]
 *
 * Presents frames of one known colour to an X11 window (Xwayland) through Venus' X11 WSI, then reads the
 * window back with XGetImage: Xwayland/glamor reads the presented Vulkan image through OpenGL (virgl), so a
 * Venus buffer is read back through the desktop's GL. After every tenth frame no more are presented until the
 * window shows it. Until then every read must be one whole frame, never older than the one read before; a check
 * fails on any other colour, on two frames at once, on a step back, or when the window stands still for 30 s.
 * How long it takes is not a failure (max_shown_ms: the slowest): on a busy host with a software GPU the four
 * queued frames and the reads themselves take seconds. One JSON line every second and at the end; exit 0 only if
 * every check matched and no Vulkan call failed.
 *
 * "older than before" with a guest Mesa before 26.0 can be Mesa's own fault: its Venus driver draws into an image
 * again without waiting for the X server's copy of it, so a newer frame shows early (fixed by Mesa 849e3552e805). */
#define _GNU_SOURCE
#define VK_USE_PLATFORM_XLIB_KHR 1
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

static const char *name = "tb-vkwsi";
static volatile sig_atomic_t stop;
static struct { uint64_t frames, checks, mismatched_checks, bad_pixels, vk_errors; int last_error; double max_shown_ms; } st;

#define STILL_S 30.0                        /* a window that shows no newer frame for this long is stuck */
#define STILL_NS 30000000000ull

static double clock_s(clockid_t id)
{
    struct timespec t;
    clock_gettime(id, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static double now_s(void) { return clock_s(CLOCK_REALTIME); }           /* the reports' time, shared with the host */
static double mono_s(void) { return clock_s(CLOCK_MONOTONIC); }         /* durations: the guest's time may be set */

static void on_signal(int sig) { (void)sig; stop = 1; }

static void report(const char *event)
{
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"%s\",\"frames\":%" PRIu64 ",\"checks\":%" PRIu64 ",\"mismatched_checks\":%" PRIu64
           ",\"bad_pixels\":%" PRIu64 ",\"vk_errors\":%" PRIu64 ",\"last_error\":%d,\"max_shown_ms\":%.0f}\n",
           now_s(), name, event, st.frames, st.checks, st.mismatched_checks, st.bad_pixels, st.vk_errors, st.last_error, st.max_shown_ms);
    fflush(stdout);
}

static int ok(VkResult r, const char *what)
{
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
        return 1;
    st.vk_errors++;
    st.last_error = r;
    if (st.vk_errors <= 20)
        printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"vk_error\",\"call\":\"%s\",\"result\":%d}\n", now_s(), name, what, r);
    return 0;
}

static void colour(uint64_t frame, uint8_t rgb[3])
{
    rgb[0] = (uint8_t)(frame * 37 + 11);
    rgb[1] = (uint8_t)(frame * 91 + 23);
    rgb[2] = (uint8_t)(frame * 13 + 47);
}

/* How many frames before `last` had this colour, -1 if none of the last 256 (the colours repeat after that). */
static int frames_back(unsigned long pixel, uint64_t last)
{
    for (uint64_t back = 0; back < 256 && back <= last; back++) {
        uint8_t rgb[3];
        colour(last - back, rgb);
        if (pixel == (((unsigned long)rgb[0] << 16) | ((unsigned long)rgb[1] << 8) | rgb[2]))
            return (int)back;
    }
    return -1;
}

int main(int argc, char **argv)
{
    int size = 256, seconds = 30;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--size") && i + 1 < argc) size = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else { fprintf(stderr, "usage: %s [--size S] [--seconds D] [--name NAME]\n", argv[0]); return 2; }
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    Display *display = XOpenDisplay(NULL);
    if (!display) { printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"XOpenDisplay\"}\n", name); return 1; }
    Window window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0, (unsigned)size, (unsigned)size, 0, 0, 0);
    XStoreName(display, window, name);
    XSelectInput(display, window, StructureNotifyMask);
    XMapWindow(display, window);
    for (XEvent event;;) {
        XNextEvent(display, &event);
        if (event.type == MapNotify)
            break;
    }

    const char *instance_extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XLIB_SURFACE_EXTENSION_NAME };
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "tb-vkwsi", .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = 2, .ppEnabledExtensionNames = instance_extensions };
    VkInstance instance;
    if (!ok(vkCreateInstance(&ici, NULL, &instance), "vkCreateInstance")) { report("fatal"); return 1; }
    VkXlibSurfaceCreateInfoKHR sci = { .sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR, .dpy = display, .window = window };
    VkSurfaceKHR surface;
    if (!ok(vkCreateXlibSurfaceKHR(instance, &sci, NULL, &surface), "vkCreateXlibSurfaceKHR")) { report("fatal"); return 1; }
    uint32_t count = 8;
    VkPhysicalDevice physicals[8], physical = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(instance, &count, physicals);
    VkPhysicalDeviceProperties dp;
    for (uint32_t i = 0; i < count && !physical; i++) {
        vkGetPhysicalDeviceProperties(physicals[i], &dp);
        if (strstr(dp.deviceName, "Venus"))
            physical = physicals[i];
    }
    if (!physical) { printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"no Venus device\"}\n", name); return 1; }
    uint32_t qcount = 16, family = UINT32_MAX;
    VkQueueFamilyProperties qf[16];
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &qcount, qf);
    for (uint32_t i = 0; i < qcount && family == UINT32_MAX; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(physical, i, surface, &present);
        if (present && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            family = i;
    }
    if (family == UINT32_MAX) { printf("{\"name\":\"%s\",\"event\":\"fatal\",\"step\":\"no present queue\"}\n", name); return 1; }
    float priority = 1;
    const char *device_extensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1,
        .pQueuePriorities = &priority };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = device_extensions };
    VkDevice device;
    if (!ok(vkCreateDevice(physical, &dci, NULL, &device), "vkCreateDevice")) { report("fatal"); return 1; }
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    uint32_t nformats = 32;
    VkSurfaceFormatKHR formats[32];
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &nformats, formats);
    VkSurfaceFormatKHR format = formats[0];
    for (uint32_t i = 0; i < nformats; i++)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM)
            format = formats[i];
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
    VkSwapchainCreateInfoKHR swci = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface,
        .minImageCount = caps.minImageCount + 1 > 3 ? caps.minImageCount + 1 : 3, .imageFormat = format.format,
        .imageColorSpace = format.colorSpace, .imageExtent = { (uint32_t)size, (uint32_t)size }, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_FALSE };
    if (caps.maxImageCount && swci.minImageCount > caps.maxImageCount)
        swci.minImageCount = caps.maxImageCount;
    VkSwapchainKHR swapchain;
    if (!ok(vkCreateSwapchainKHR(device, &swci, NULL, &swapchain), "vkCreateSwapchainKHR")) { report("fatal"); return 1; }
    uint32_t nimages = 8;
    VkImage images[8];
    vkGetSwapchainImagesKHR(device, swapchain, &nimages, images);
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool pool;
    vkCreateCommandPool(device, &pci, NULL, &pool);
    VkCommandBuffer cmd;
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    vkAllocateCommandBuffers(device, &cai, &cmd);
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore acquired, rendered;
    vkCreateSemaphore(device, &semi, NULL, &acquired);
    vkCreateSemaphore(device, &semi, NULL, &rendered);
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    vkCreateFence(device, &fi, NULL, &fence);
    printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"start\",\"device\":\"%s\",\"format\":%d,\"images\":%u,\"size\":%d}\n",
           now_s(), name, dp.deviceName, format.format, nimages, size);
    fflush(stdout);

    double start = mono_s(), last = start;
    while (!stop && mono_s() - start < seconds) {
        uint8_t rgb[3];
        colour(st.frames, rgb);
        uint32_t index;
        if (!ok(vkAcquireNextImageKHR(device, swapchain, STILL_NS, acquired, VK_NULL_HANDLE, &index), "vkAcquireNextImageKHR"))
            break;
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        vkBeginCommandBuffer(cmd, &bi);
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier to_dst = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = images[index],
            .subresourceRange = range };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);
        VkClearColorValue clear = { .float32 = { rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f, 1.0f } };
        vkCmdClearColorImage(cmd, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
        VkImageMemoryBarrier to_present = to_dst;
        to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_present.dstAccessMask = 0;
        to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &to_present);
        vkEndCommandBuffer(cmd);
        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired,
            .pWaitDstStageMask = &wait_stage, .commandBufferCount = 1, .pCommandBuffers = &cmd, .signalSemaphoreCount = 1,
            .pSignalSemaphores = &rendered };
        if (!ok(vkQueueSubmit(queue, 1, &si, fence), "vkQueueSubmit"))
            break;
        VkPresentInfoKHR present = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered,
            .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index };
        if (!ok(vkQueuePresentKHR(queue, &present), "vkQueuePresentKHR"))
            break;
        if (!ok(vkWaitForFences(device, 1, &fence, VK_TRUE, STILL_NS), "vkWaitForFences"))
            break;
        vkResetFences(device, 1, &fence);
        st.frames++;
        if (st.frames % 10 == 0) {
            /* Presentation is queued (FIFO): the window shows the last presented frame once the X server has taken every
             * frame before it. Read the window back until it does. */
            vkQueueWaitIdle(queue);
            uint64_t bad;
            unsigned long want = ((unsigned long)rgb[0] << 16) | ((unsigned long)rgb[1] << 8) | rgb[2], got;
            const char *wrong = NULL;
            int seen = INT_MAX;             /* frames back at the last read */
            double t_check = mono_s(), t_moved = t_check;
            for (;;) {
                XImage *image = XGetImage(display, window, 0, 0, (unsigned)size, (unsigned)size, AllPlanes, ZPixmap);
                unsigned long first = image ? XGetPixel(image, size / 32, size / 32) & 0xffffff : 0;
                int whole = image != NULL;
                bad = image ? 0 : 256;
                got = first;
                for (int y = 0; image && y < 16; y++)
                    for (int x = 0; x < 16; x++) {
                        unsigned long pixel = XGetPixel(image, x * size / 16 + size / 32, y * size / 16 + size / 32) & 0xffffff;
                        if (pixel != want) {
                            if (!bad)
                                got = pixel;
                            bad++;
                        }
                        whole &= pixel == first;
                    }
                if (image)
                    XDestroyImage(image);
                if (!bad)
                    break;
                int back = whole ? frames_back(first, st.frames - 1) : -1;
                if (back < 0 || back > seen) {
                    wrong = !image ? "unreadable" : !whole ? "torn" : back < 0 ? "no frame" : "older than before";
                    break;
                }
                if (back < seen) {
                    seen = back;
                    t_moved = mono_s();
                } else if (mono_s() - t_moved > STILL_S) {
                    wrong = "stuck";
                    break;
                }
                usleep(20000);
            }
            double shown_ms = (mono_s() - t_check) * 1e3;
            if (!wrong && shown_ms > st.max_shown_ms)
                st.max_shown_ms = shown_ms;
            st.checks++;
            st.mismatched_checks += wrong != NULL;
            st.bad_pixels += bad;
            if (wrong && st.mismatched_checks <= 10)
                printf("{\"t\":%.3f,\"name\":\"%s\",\"event\":\"mismatch\",\"wrong\":\"%s\",\"frame\":%" PRIu64 ",\"bad_pixels\":%" PRIu64
                       ",\"got\":\"%06lx\",\"want\":\"%06lx\"}\n", now_s(), name, wrong, st.frames, bad, got, want);
        }
        if (mono_s() - last >= 1) {
            last = mono_s();
            report("progress");
        }
    }
    vkDeviceWaitIdle(device);
    report("done");
    int failed = st.vk_errors || st.mismatched_checks || !st.checks;
    vkDestroyFence(device, fence, NULL);
    vkDestroySemaphore(device, acquired, NULL);
    vkDestroySemaphore(device, rendered, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroySwapchainKHR(device, swapchain, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroySurfaceKHR(instance, surface, NULL);
    vkDestroyInstance(instance, NULL);
    XCloseDisplay(display);
    return failed ? 3 : 0;
}
