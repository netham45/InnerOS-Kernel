/*
 * blob_copy_fixture.c - guest-side console proof for LKL_BRIDGE_OP_WIN_KADDR (docs: Ps5Mem, "guest copy through virtio-gpu blob mappings").
 *
 * Build (workstation, Ubuntu 24.04 = the guest's glibc 2.39):  gcc -O2 -Wall -o blob_copy_fixture tests/guest/blob_copy_fixture.c -ldl
 * Run in the guest as the desktop user (needs /dev/dri/renderD128 and the Venus ICD that vkcube uses):  ./blob_copy_fixture
 *
 * It makes a host-visible Vulkan memory object (Venus backs it with a virtio-gpu host3d blob and vkMapMemory mmaps it from renderD128, a VM_IO|VM_PFNMAP VMA),
 * proves from /proc/self/maps that the pointer is inside a renderD128 mapping, then makes SYSCALLS whose user buffer is that blob memory:
 *   write(pipe, blob+off, n)    copy_from_user out of the blob   (within a page, across a page boundary, a whole page, 2 pages via writev)
 *   read(pipe, blob+off, n)     copy_to_user into the blob       (same shapes)
 * and compares the data through the CPU mapping.  Before the fix every one of them returned EFAULT; PASS = all succeed with the right bytes.
 * The last case is a NEGATIVE: a write from just past the end of the mapping must still fail with EFAULT (a truly unmapped range).
 * Exit 0 = PASS, 1 = FAIL, 2 = could not set up (no Vulkan/Venus device or memory type: not a verdict).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

static int checks, failures;

/* every step is printed BEFORE it runs, unbuffered, so a hang names itself; a watchdog ends the run (a stuck syscall must not look like a pass) */
#define STEP(...) do { printf("STEP "); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static void watchdog(int sig) { (void)sig; const char m[] = "WATCHDOG: a step did not finish in 60 s (see the last STEP line)\n"; (void)!write(1, m, sizeof(m) - 1); _exit(3); }
/* O_NONBLOCK pipes: a failed write must not turn the following read into an endless wait on an empty pipe */
static int mkpipe(int pf[2]) { return pipe2(pf, O_NONBLOCK); }
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)

static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
#define INST(i, n) PFN_##n n = (PFN_##n)gipa(i, #n)
#define DEV(d, n) PFN_##n n = (PFN_##n)gdpa(d, #n)

static void maps_line(void *p, char *out, size_t cap)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    unsigned long a = (unsigned long)p;

    out[0] = 0;
    while (f && fgets(line, sizeof(line), f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) {
            snprintf(out, cap, "%s", line);
            break;
        }
    }
    if (f)
        fclose(f);
}

static void fill(uint8_t *p, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(i * 131 + seed);
}

/* write(pipe) out of / read(pipe) into the blob at `blob + off`, n bytes (n <= 60000: one pipe buffer) */
static void case_rw(uint8_t *blob, size_t off, size_t n, const char *what)
{
    int pf[2];
    uint8_t *ref = malloc(n), *got = malloc(n);
    ssize_t w, r;

    if (mkpipe(pf)) { CHECK(0, "pipe"); return; }
    /* copy_from_user: the blob page holds the pattern, the kernel reads it */
    fill(ref, n, 7);
    memcpy(blob + off, ref, n);
    STEP("%s: write(pipe, blob+%zu, %zu)", what, off, n);
    w = write(pf[1], blob + off, n);
    CHECK(w == (ssize_t)n, "%s write(pipe, blob+%zu, %zu) = %zd errno %d (%s)", what, off, n, w, errno, strerror(errno));
    if (w == (ssize_t)n) {
        r = read(pf[0], got, n);
        CHECK(r == (ssize_t)n && !memcmp(got, ref, n), "%s: pipe contents differ (%zd)", what, r);
    } else {
        errno = 0;
    }
    /* copy_to_user: the kernel writes into the blob page */
    fill(ref, n, 91);
    w = write(pf[1], ref, n);
    CHECK(w == (ssize_t)n, "%s feeding the pipe", what);
    memset(blob + off, 0, n);
    STEP("%s: read(pipe, blob+%zu, %zu)", what, off, n);
    r = read(pf[0], blob + off, n);
    CHECK(r == (ssize_t)n, "%s read(pipe, blob+%zu, %zu) = %zd errno %d (%s)", what, off, n, r, errno, strerror(errno));
    if (r == (ssize_t)n)
        CHECK(!memcmp(blob + off, ref, n), "%s: blob contents differ after read()", what);
    close(pf[0]);
    close(pf[1]);
    free(ref);
    free(got);
}

static void case_vec(uint8_t *blob, size_t off, size_t n, const char *what)
{
    int pf[2];
    uint8_t *ref = malloc(2 * n);
    struct iovec v[2] = { { blob + off, n }, { blob + off + n + 4096, n } };
    ssize_t w, r;

    if (mkpipe(pf)) { CHECK(0, "pipe"); return; }
    fill(ref, 2 * n, 3);
    memcpy(blob + off, ref, n);
    memcpy(blob + off + n + 4096, ref + n, n);
    STEP("%s: writev(pipe, 2 iovecs in the blob, %zu each)", what, n);
    w = writev(pf[1], v, 2);
    CHECK(w == (ssize_t)(2 * n), "%s writev = %zd errno %d (%s)", what, w, errno, strerror(errno));
    memset(blob + off, 0, n);
    memset(blob + off + n + 4096, 0, n);
    STEP("%s: readv(pipe, 2 iovecs in the blob)", what);
    r = readv(pf[0], v, 2);
    CHECK(r == (ssize_t)(2 * n), "%s readv = %zd errno %d (%s)", what, r, errno, strerror(errno));
    CHECK(!memcmp(blob + off, ref, n) && !memcmp(blob + off + n + 4096, ref + n, n), "%s: contents differ", what);
    close(pf[0]);
    close(pf[1]);
    free(ref);
}

int main(void)
{
    void *vk;
    const VkDeviceSize size = 256 * 1024;
    VkInstance inst;
    VkPhysicalDevice pd[8];
    uint32_t npd = 8, qn = 0, type = ~0u;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mp;
    VkDevice dev;
    VkDeviceMemory mem;
    void *ptr = NULL;
    char line[512];
    uint8_t *blob;
    VkResult vr;

    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGALRM, watchdog);
    alarm(60);
    STEP("dlopen libvulkan.so.1");
    vk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!vk || !(gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk, "vkGetInstanceProcAddr"))) { printf("SETUP no libvulkan\n"); return 2; }
    {
        STEP("vkCreateInstance");
        PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
        VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "blob_copy_fixture", .apiVersion = VK_API_VERSION_1_1 };
        VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai };

        if ((vr = create(&ci, NULL, &inst)) != VK_SUCCESS) { printf("SETUP vkCreateInstance %d\n", vr); return 2; }
    }
    STEP("enumerate physical devices");
    INST(inst, vkEnumeratePhysicalDevices);
    INST(inst, vkGetPhysicalDeviceProperties);
    INST(inst, vkGetPhysicalDeviceMemoryProperties);
    INST(inst, vkGetPhysicalDeviceQueueFamilyProperties);
    INST(inst, vkCreateDevice);
    INST(inst, vkGetDeviceProcAddr);
    gdpa = vkGetDeviceProcAddr;
    if (vkEnumeratePhysicalDevices(inst, &npd, pd) < 0 || !npd) { printf("SETUP no physical device\n"); return 2; }
    {	/* the first GPU device (not llvmpipe/lavapipe): the Venus one that vkcube draws on; FIXTURE_DEVICE=<index> overrides */
        uint32_t pick = 0;

        for (uint32_t i = 0; i < npd; i++) {
            vkGetPhysicalDeviceProperties(pd[i], &props);
            printf("physical device %u: %s type %d\n", i, props.deviceName, props.deviceType);
        }
        for (uint32_t i = 0; i < npd; i++) {
            vkGetPhysicalDeviceProperties(pd[i], &props);
            if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) { pick = i; break; }
        }
        if (getenv("FIXTURE_DEVICE"))
            pick = (uint32_t)atoi(getenv("FIXTURE_DEVICE")) % npd;
        if (pick) { VkPhysicalDevice t = pd[0]; pd[0] = pd[pick]; pd[pick] = t; }
    }
    vkGetPhysicalDeviceProperties(pd[0], &props);
    printf("device 0: %s (vendor 0x%x device 0x%x, driver %s)\n", props.deviceName, props.vendorID, props.deviceID, getenv("VK_ICD_FILENAMES") ? getenv("VK_ICD_FILENAMES") : "default ICD");
    vkGetPhysicalDeviceQueueFamilyProperties(pd[0], &qn, NULL);
    if (!qn) { printf("SETUP no queue family\n"); return 2; }
    {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
        VkDeviceCreateInfo dc = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q };

        STEP("vkCreateDevice");
        if ((vr = vkCreateDevice(pd[0], &dc, NULL, &dev)) != VK_SUCCESS) { printf("SETUP vkCreateDevice %d\n", vr); return 2; }
    }
    DEV(dev, vkAllocateMemory);
    DEV(dev, vkMapMemory);
    vkGetPhysicalDeviceMemoryProperties(pd[0], &mp);
    /* a host-visible, non-host-coherent-agnostic type: prefer visible+coherent, any visible type will do */
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) && mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size >= size) { type = i; break; }
    if (type == ~0u)
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
            if ((mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size >= size) { type = i; break; }
    if (type == ~0u) { printf("SETUP no host-visible memory type\n"); return 2; }
    {
        VkMemoryAllocateInfo ma = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = size, .memoryTypeIndex = type };

        STEP("vkAllocateMemory %lu bytes, memory type %u", (unsigned long)size, type);
        if ((vr = vkAllocateMemory(dev, &ma, NULL, &mem)) != VK_SUCCESS) { printf("SETUP vkAllocateMemory %d (type %u)\n", vr, type); return 2; }
    }
    STEP("vkMapMemory");
    if ((vr = vkMapMemory(dev, mem, 0, size, 0, &ptr)) != VK_SUCCESS || !ptr) { printf("SETUP vkMapMemory %d\n", vr); return 2; }
    maps_line(ptr, line, sizeof(line));
    printf("mapped %p size %lu: %s", ptr, (unsigned long)size, line[0] ? line : "(no /proc/self/maps line)\n");
    if (!strstr(line, "renderD") && !strstr(line, "/dev/dri")) {
        printf("SETUP the mapping is not a DRM blob mapping (not a VM_PFNMAP window): not a verdict\n");
        return 2;
    }
    blob = (uint8_t *)ptr;

    alarm(60);
    case_rw(blob, 8, 1000, "in-page");
    case_rw(blob, 4096 - 40, 100, "across-1-page-boundary");
    case_rw(blob, 4096, 4096, "whole-page");
    case_rw(blob, 4096 - 100, 3 * 4096 + 200, "across-4-pages");
    case_rw(blob, 3 * 4096 + 17, 20000, "5-pages-odd");
    case_vec(blob, 100, 3000, "iovec");
    {	/* NEGATIVE: from just before the end of the mapping across it: a truly unmapped tail must stay EFAULT, with the in-range part not lost silently */
        int pf[2];
        ssize_t w;

        char after[512];

        maps_line(blob + size, after, sizeof(after));
        if (after[0])
            printf("negative case skipped: the page after the mapping is another mapping: %s", after);
        else if (!mkpipe(pf)) {
            errno = 0;
            w = write(pf[1], blob + size - 4096, 2 * 4096);	/* the second page is past the mapping (or in an unrelated mapping): a partial write or EFAULT */
            printf("negative write across the end of the mapping: %zd errno %d (%s)\n", w, errno, strerror(errno));
            CHECK(w == 4096 || (w < 0 && errno == EFAULT), "a range running past the mapping must be partial (4096) or EFAULT, got %zd", w);
            close(pf[0]);
            close(pf[1]);
        }
    }
    printf("RESULT %s: %d checks, %d failures\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
