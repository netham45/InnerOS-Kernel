/* The console's system libraries for the test bed: enough of them that the PS5 build of the compositor, with gpud inside it, runs as a
 * FreeBSD process. The compositor and gpud are the shipped sources; only what Sony's libraries answer is written here.
 *
 *   VideoOut      one display of $BED_DISPLAY (WIDTHxHEIGHT), 59.94 Hz and 119.88 Hz when asked, one flip in flight. It keeps the SDK's rules that matter: a set is
 *                 registered once with at least two buffers, a flip names a registered buffer, a buffer on screen can't be unregistered.
 *                 What it shows is read from the buffer that is on screen: a connection to $BED_SCREEN gets that picture, every fourth pixel
 *                 both ways, as "WIDTH HEIGHT FLIPS\n" and RGB bytes.
 *                 The numbers the test programs draw on their frames (vm/stamp.h) are read from every picture when it comes on the screen and again
 *                 when the next one replaces it, and written to $BED_STAMPS (stamps_read).
 *   direct memory one shared-memory object; a physical address is an offset into it.
 *   input         no keyboard, mouse or controller: the check posts input into the core's own devices.
 * Not modelled: tiling (lavapipe's images are linear), HDR, the system's own events, memory types, page-table and flexible-memory limits. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pthread_np.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/memrange.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "ps5.h"
#include "video_mode.h"
#include "direct_scanout.h"
#include "runtime.h"

#define ERROR_INVALID ((int)0x80020016)
#define ERROR_NO_MEMORY ((int)0x8002000c)
#define VO_ERROR ((int)0x80290001)

/* ---- direct memory ---- */
#define POOL_BYTES (UINT64_C(4) << 30)          /* sparse: only what is touched costs memory */
#define PAGE UINT64_C(0x4000)
#define MAP_FIXED_FLAG 0x10
struct extent { uint64_t start, end; struct extent *next; };
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t pool_once = PTHREAD_ONCE_INIT;
static struct extent *taken;                    /* sorted */
static int pool_fd = -1;

static void pool_open(void)
{
    pool_fd = shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
    if (pool_fd < 0 || ftruncate(pool_fd, (off_t)POOL_BYTES)) {
        perror("bed: direct memory");
        abort();
    }
}

int64_t sceKernelGetDirectMemorySize(void) { return (int64_t)POOL_BYTES; }

/* The first free place of `bytes` in [from, to), and the link it goes behind; UINT64_MAX without one. */
static uint64_t pool_find(uint64_t from, uint64_t to, uint64_t bytes, uint64_t align, struct extent ***link)
{
    uint64_t at = (from + align - 1) & ~(align - 1);
    struct extent **p = &taken;
    for (; *p; p = &(*p)->next) {
        if (at + bytes <= (*p)->start) break;
        if ((*p)->end > at) at = ((*p)->end + align - 1) & ~(align - 1);
    }
    *link = p;
    return at + bytes <= to ? at : UINT64_MAX;
}

int sceKernelAllocateDirectMemory(int64_t from, int64_t to, size_t bytes, size_t align, int type, int64_t *physical)
{
    (void)type;
    if (!bytes || bytes % PAGE) return ERROR_INVALID;
    if (align < PAGE) align = PAGE;
    struct extent *e = malloc(sizeof(*e)), **link;
    pthread_mutex_lock(&pool_lock);
    const uint64_t at = pool_find((uint64_t)from, (uint64_t)to < POOL_BYTES ? (uint64_t)to : POOL_BYTES, bytes, align, &link);
    if (at != UINT64_MAX) {
        *e = (struct extent){at, at + bytes, *link};
        *link = e;
    }
    pthread_mutex_unlock(&pool_lock);
    if (at == UINT64_MAX) {
        free(e);
        return ERROR_NO_MEMORY;
    }
    *physical = (int64_t)at;
    return 0;
}

int sceKernelReleaseDirectMemory(intptr_t start, size_t bytes)
{
    pthread_once(&pool_once, pool_open);
    int rc = ERROR_INVALID;
    pthread_mutex_lock(&pool_lock);
    for (struct extent **p = &taken; *p; p = &(*p)->next)
        if ((*p)->start == (uint64_t)start && (*p)->end == (uint64_t)start + bytes) {
            struct extent *e = *p;
            *p = e->next;
            free(e);
            (void)fspacectl(pool_fd, SPACECTL_DEALLOC, &(struct spacectl_range){start, (off_t)bytes}, 0, NULL);
            rc = 0;
            break;
        }
    pthread_mutex_unlock(&pool_lock);
    return rc;
}

int sceKernelAvailableDirectMemorySize(int64_t from, int64_t to, size_t align, int64_t *start, size_t *bytes)
{
    (void)align;
    uint64_t at = (uint64_t)from, best = 0, best_at = 0;
    const uint64_t end = (uint64_t)to < POOL_BYTES ? (uint64_t)to : POOL_BYTES;
    pthread_mutex_lock(&pool_lock);
    for (struct extent *e = taken;; e = e->next) {
        const uint64_t limit = e && e->start < end ? e->start : end;
        if (limit > at && limit - at > best) { best = limit - at; best_at = at; }
        if (!e) break;
        if (e->end > at) at = e->end;
    }
    pthread_mutex_unlock(&pool_lock);
    *start = (int64_t)best_at;
    *bytes = best;
    return best ? 0 : ERROR_NO_MEMORY;
}

/* A range of `bytes` at `*address`: fixed there, or the first free place above it, aligned. */
static int place(void **address, size_t bytes, int prot, int flags, int fd, off_t offset, size_t align)
{
    const int share = fd < 0 ? MAP_PRIVATE | MAP_ANON : MAP_SHARED;
    if (flags & MAP_FIXED_FLAG)
        return mmap(*address, bytes, prot, share | MAP_FIXED, fd, offset) == *address ? 0 : ERROR_NO_MEMORY;
    if (align < PAGE) align = PAGE;
    char *raw = mmap(*address, bytes + align, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (raw == MAP_FAILED) return ERROR_NO_MEMORY;
    char *at = (char *)(((uintptr_t)raw + align - 1) & ~(uintptr_t)(align - 1));
    if (at > raw) munmap(raw, (size_t)(at - raw));
    munmap(at + bytes, (size_t)(raw + bytes + align - (at + bytes)));
    if ((fd >= 0 || prot != PROT_NONE) && mmap(at, bytes, prot, share | MAP_FIXED, fd, offset) != at) {
        munmap(at, bytes);
        return ERROR_NO_MEMORY;
    }
    *address = at;
    return 0;
}

/* A guest image in one piece is named by its address in this process (layer/tb_pool_layer.c): the same pages once more, at a place of their own. */
static int map_guest_again(void **address, size_t bytes, const char *from, size_t align)
{
    int rc = place(address, bytes, PROT_NONE, 0, -1, 0, align);
    const int memory = rc ? -1 : open("/dev/mem", O_RDWR | O_CLOEXEC);
    for (size_t at = 0, run; !rc && at < bytes; at += run) {
        uint64_t start = 0;
        for (run = 0; at + run < bytes; run += 4096) {
            struct mem_extract page = {.me_vaddr = (uintptr_t)from + at + run};
            (void)*(volatile const char *)(from + at + run);    /* the kernel knows only pages that were touched */
            if (ioctl(memory, MEM_EXTRACT_PADDR, &page) || page.me_state != ME_STATE_MAPPED) {
                fprintf(stderr, "bed: a page of a guest image has no address: %s\n", strerror(errno));
                abort();
            }
            if (!run) start = page.me_paddr;
            else if (page.me_paddr != start + run) break;
        }
        if (mmap((char *)*address + at, run, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, memory, (off_t)start) == MAP_FAILED) rc = ERROR_NO_MEMORY;
    }
    if (memory >= 0) close(memory);
    return rc;
}

int sceKernelMapDirectMemory(void **address, size_t bytes, int prot, int flags, intptr_t physical, size_t align)
{
    (void)prot;                                 /* CPU and GPU, read and write: every caller's */
    if ((uint64_t)physical >= POOL_BYTES) return map_guest_again(address, bytes, (const char *)physical, align);
    pthread_once(&pool_once, pool_open);
    return place(address, bytes, PROT_READ | PROT_WRITE, flags, pool_fd, physical, align);
}
int32_t sceKernelReserveVirtualRange(void **address, size_t bytes, int flags, size_t align) { return place(address, bytes, PROT_NONE, flags, -1, 0, align); }

/* Flexible memory: the title's, less what the console's system had of it for modules, libc and thread stacks when its heap was full (Borderlands 4's shaders on v0.1.370: the
 * heap got 296 MiB).  Only the process heap maps it here. */
#define SYSTEM_FLEXIBLE_MIB 276u
static _Atomic size_t flexible_used;
int32_t sceKernelMapFlexibleMemory(void **address, size_t bytes, int prot, int flags)
{
    (void)prot;
    const int rc = place(address, bytes, PROT_READ | PROT_WRITE, flags, -1, 0, PAGE);
    if (!rc) flexible_used += bytes;
    return rc;
}
int32_t sceKernelReleaseFlexibleMemory(void *address, size_t bytes)
{
    if (munmap(address, bytes)) return ERROR_INVALID;
    flexible_used -= bytes;
    return 0;
}
int sceKernelMunmap(void *address, size_t bytes) { return munmap(address, bytes) ? ERROR_INVALID : 0; }
int sceKernelMprotect(const void *address, size_t bytes, int prot) { return mprotect((void *)(uintptr_t)address, bytes, prot & 3) ? ERROR_INVALID : 0; }
int sceKernelConfiguredFlexibleMemorySize(size_t *bytes) { *bytes = (size_t)PS5WL_HOST_FLEXIBLE_MIB << 20; return 0; }
int sceKernelAvailableFlexibleMemorySize(size_t *bytes)
{
    const size_t all = (size_t)(PS5WL_HOST_FLEXIBLE_MIB - SYSTEM_FLEXIBLE_MIB) << 20, used = flexible_used;
    *bytes = all > used ? all - used : 0;
    return 0;
}

/* ---- the display ---- */
#define SLOTS 16
#define SETS 16
static struct {
    pthread_mutex_t lock;
    pthread_cond_t flipped;
    bool open, started;
    unsigned width, height;
    long period_ns;
    uint64_t vblanks;
    void *slot[SLOTS];
    int set_of[SLOTS];
    bool set[SETS];
    uint64_t format[SETS];
    int pending, shown;                         /* slots; -1: none */
    int64_t pending_arg, shown_arg;
    unsigned events;                            /* completed flips not taken yet */
    uint64_t flips;
    unsigned shots;                             /* pictures being read: their buffer stays registered and mapped */
    uint32_t widths[SETS], heights[SETS];       /* of the pictures in a set */
} vo = {.lock = PTHREAD_MUTEX_INITIALIZER, .flipped = PTHREAD_COND_INITIALIZER, .pending = -1, .shown = -1, .period_ns = 16683350};

/* ---- the numbers on the pictures ---- */
struct stamp { unsigned program, number, x, y, width; bool good; };
#define STAMPS 12
static struct {
    FILE *out;
    struct stamp at[STAMPS];                    /* where they were in the last picture: looked at first, the whole picture is searched every eighth time */
    int n;
    char said[STAMPS * 48];                     /* about the picture on the screen */
    int slot;
} stamps = {.slot = -1};

/* Bit 2 red, bit 1 green, bit 0 blue, each full or none; 8: another colour. */
static unsigned pure(uint32_t pixel, bool bgra)
{
    unsigned bits = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        const unsigned level = pixel >> shift & 255;
        if (level > 200) bits |= 1u << shift / 8;
        else if (level > 55) return 8;
    }
    return bgra ? bits : (bits & 2) | (bits & 1) << 2 | bits >> 2;
}

/* The strip whose first cell has pixel @x of this row. */
static bool stamp_read(const uint32_t *row, unsigned width, bool bgra, unsigned x, struct stamp *s)
{
    enum { CELLS = 46, BITS = 40 };             /* vm/stamp.h */
    unsigned first = x, yellow, end;
    if (pure(row[x], bgra) != 5) return false;
    while (first && pure(row[first - 1], bgra) == 5) first--;
    while (x < width && pure(row[x], bgra) == 5) x++;
    const unsigned rough = x - first;
    if (rough < 4 || first + 3 * rough >= width || pure(row[first + rough * 3 / 2], bgra) != 3) return false;
    for (yellow = first + rough * 5 / 2; yellow < width && pure(row[yellow], bgra) == 6; yellow++) {}
    if (yellow == first + rough * 5 / 2) return false;
    /* its other end: three measured cells say where to within one */
    const unsigned guess = first + (yellow - first) * CELLS / 3;
    for (end = guess > 2 * rough ? guess - 2 * rough : 0; end < width && end < guess + 2 * rough; end++)
        if (pure(row[end], bgra) == 5 && (end + 1 == width || pure(row[end + 1], bgra) != 5)) break;
    *s = (struct stamp){.x = first, .width = end + 1 - first};
    if (end >= width || end >= guess + 2 * rough) return true;
    uint64_t bits = 0;
    for (unsigned cell = 3; cell < 3 + BITS; cell++) {
        const unsigned colour = pure(row[first + (2 * cell + 1) * s->width / (2 * CELLS)], bgra);
        if (colour != 0 && colour != 7) return true;
        bits = bits << 1 | (colour == 7);
    }
    s->program = bits >> 32;
    s->number = bits >> 8 & 0xffffff;
    s->good = (bits & 255) == ((s->program * 31 + s->number + (s->number >> 8) * 7 + (s->number >> 16) * 13 + 90) & 255);
    return true;
}

/* What the shown picture's strips say: " PROGRAM:NUMBER@X,Y,WIDTH" each, "?" for a strip nobody can read. vo.lock is held. */
static void stamps_read(char *text, size_t bytes)
{
    struct stamp found[STAMPS], s;
    int n = 0, set = vo.set_of[vo.shown];
    const uint32_t *pixels = vo.slot[vo.shown];
    const unsigned width = vo.widths[set], height = vo.heights[set];
    const bool bgra = vo.format[set] == ps5_vo_pixel_format(PS5_VO_BGRA8);
    for (int i = 0; i < stamps.n; i++) {
        const struct stamp *was = &stamps.at[i];
        if (was->y >= height || was->x + 2 >= width || !stamp_read(pixels + (size_t)was->y * width, width, bgra, was->x + 2, &s)) continue;
        s.y = was->y;
        found[n++] = s;
    }
    if (n < stamps.n || !n || vo.flips % 8 == 0) {
        n = 0;
        for (unsigned y = 8; y < height && n < STAMPS; y += 16) {
            const uint32_t *row = pixels + (size_t)y * width;
            for (unsigned x = 8; x < width && n < STAMPS; x += 8) {
                if (pure(row[x], bgra) != 5 || !stamp_read(row, width, bgra, x, &s)) continue;
                s.y = y;
                x = s.x + s.width;
                found[n++] = s;
            }
        }
    }
    memcpy(stamps.at, found, sizeof(*found) * (size_t)n);
    stamps.n = n;
    size_t at = 0;
    *text = 0;
    for (int i = 0; i < n && at < bytes; i++)
        at += (size_t)(found[i].good ? snprintf(text + at, bytes - at, " %u:%u@%u,%u,%u", found[i].program, found[i].number, found[i].x, found[i].y, found[i].width) :
                                       snprintf(text + at, bytes - at, " ?@%u,%u,%u", found[i].x, found[i].y, found[i].width));
}

/* One line for a picture that isn't the one before again: "shown", and "changed" when it reads differently at the end of its time on the screen than at its start.
 * Both have the time, the flip, the slot and the numbers. */
static void stamps_note(const char *what)
{
    struct timespec now;
    char text[sizeof(stamps.said)];
    if (!stamps.out || vo.shown < 0 || !vo.slot[vo.shown]) return;
    stamps_read(text, sizeof(text));
    if (stamps.slot == vo.shown && !strcmp(text, stamps.said)) return;
    clock_gettime(CLOCK_REALTIME, &now);
    fprintf(stamps.out, "%s %lld.%03ld %llu %d%s\n", what, (long long)now.tv_sec, now.tv_nsec / 1000000, (unsigned long long)vo.flips, vo.shown, text);
    strcpy(stamps.said, text);
    stamps.slot = vo.shown;
}

static void *vblank_main(void *unused)
{
    (void)unused;
    pthread_set_name_np(pthread_self(), "bed-vblank");
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        pthread_mutex_lock(&vo.lock);
        next.tv_nsec += vo.period_ns;
        pthread_mutex_unlock(&vo.lock);
        if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        pthread_mutex_lock(&vo.lock);
        if (vo.pending >= 0) {
            stamps_note("changed");
            vo.shown = vo.pending;
            vo.shown_arg = vo.pending_arg;
            vo.pending = -1;
            vo.flips++;
            vo.events++;
            stamps_note("shown");
        }
        vo.vblanks++;
        pthread_cond_broadcast(&vo.flipped);
        pthread_mutex_unlock(&vo.lock);
    }
    return NULL;
}

/* What the television shows, every fourth pixel both ways. */
static void send_picture(int client)
{
    pthread_mutex_lock(&vo.lock);
    const unsigned w = vo.width / 4, h = vo.height / 4;
    const uint32_t *pixels = vo.shown >= 0 ? vo.slot[vo.shown] : NULL;
    const bool bgra = pixels && vo.format[vo.set_of[vo.shown]] == ps5_vo_pixel_format(PS5_VO_BGRA8);
    unsigned char *rgb = calloc((size_t)w * h, 3);
    for (unsigned y = 0; pixels && y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            const uint32_t p = pixels[(size_t)y * 4 * vo.width + x * 4];
            unsigned char *out = rgb + ((size_t)y * w + x) * 3;
            out[0] = bgra ? p >> 16 : p;
            out[1] = p >> 8;
            out[2] = bgra ? p : p >> 16;
        }
    char head[64];
    const int n = snprintf(head, sizeof(head), "%u %u %llu\n", w, h, (unsigned long long)vo.flips);
    pthread_mutex_unlock(&vo.lock);
    if (write(client, head, (size_t)n) == n)
        for (size_t at = 0, bytes = (size_t)w * h * 3; at < bytes;) {
            const ssize_t sent = write(client, rgb + at, bytes - at);
            if (sent <= 0) break;
            at += (size_t)sent;
        }
    free(rgb);
}

static void *screen_main(void *path)
{
    pthread_set_name_np(pthread_self(), "bed-screen");
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", (const char *)path);
    unlink(address.sun_path);
    const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 4)) {
        perror("bed: screen socket");
        abort();
    }
    for (;;) {
        const int client = accept(listener, NULL, NULL);
        if (client < 0) continue;
        send_picture(client);
        close(client);
    }
    return NULL;
}

int sceVideoOutOpen(int user, int type, int index, const void *option)
{
    (void)user; (void)type; (void)index; (void)option;
    const char *size = getenv("BED_DISPLAY"), *screen = getenv("BED_SCREEN"), *numbers = getenv("BED_STAMPS");
    pthread_mutex_lock(&vo.lock);
    int rc = vo.open ? VO_ERROR : 1;
    if (!vo.open) {
        if (!size || sscanf(size, "%ux%u", &vo.width, &vo.height) != 2) { vo.width = 1920; vo.height = 1080; }
        vo.open = true;
    }
    if (!vo.started) {
        pthread_t thread;
        vo.started = true;
        if (numbers && (stamps.out = fopen(numbers, "we"))) setvbuf(stamps.out, NULL, _IOLBF, 0);
        if (pthread_create(&thread, NULL, vblank_main, NULL) || (screen && pthread_create(&thread, NULL, screen_main, (void *)(uintptr_t)screen))) abort();
    }
    pthread_mutex_unlock(&vo.lock);
    return rc;
}

int sceVideoOutClose(int handle)
{
    (void)handle;
    pthread_mutex_lock(&vo.lock);
    memset(vo.slot, 0, sizeof(vo.slot));
    memset(vo.set, 0, sizeof(vo.set));
    vo.pending = vo.shown = -1;
    vo.open = false;
    pthread_mutex_unlock(&vo.lock);
    return 0;
}

int sceVideoOutGetResolutionStatus(int handle, struct ps5_video_resolution_status *status)
{
    (void)handle;
    *status = (struct ps5_video_resolution_status){.full_width = vo.width, .full_height = vo.height, .pane_width = vo.width, .pane_height = vo.height,
                                                   .refresh_rate = vo.period_ns < 10000000 ? 13 : 3};
    return 0;
}
int sceVideoOutGetOutputStatus(int handle, struct ps5_video_output_status *status)
{
    (void)handle;
    *status = (struct ps5_video_output_status){.resolution = vo.height >= 2160 ? PS5_OUTPUT_2160P : 1, .dynamic_range = 1,
                                               .refresh_rate = vo.period_ns < 10000000 ? 13 : 3};
    return 0;
}
int sceVideoOutIsOutputSupported(int handle, uint64_t mode, const void *options, void *reserved, uint64_t reserved1)
{
    (void)handle;
    if (options || reserved || reserved1) return VO_ERROR;
    return mode == PS5_OUTPUT_MODE_DEFAULT || mode == PS5_OUTPUT_MODE_119_88 ? 1 : (int)0x8029001e;
}
int sceVideoOutConfigureOutput(int handle, uint64_t mode, const void *options, void *reserved, uint64_t reserved1)
{
    const int rc = sceVideoOutIsOutputSupported(handle, mode, options, reserved, reserved1);
    if (rc != 1) return rc;
    pthread_mutex_lock(&vo.lock);
    vo.period_ns = mode == PS5_OUTPUT_MODE_119_88 ? 8341675 : 16683350;
    pthread_mutex_unlock(&vo.lock);
    return 0;
}
int sceVideoOutWaitVblank(int handle)
{
    (void)handle;
    pthread_mutex_lock(&vo.lock);
    for (const uint64_t now = vo.vblanks; vo.vblanks == now;) pthread_cond_wait(&vo.flipped, &vo.lock);
    pthread_mutex_unlock(&vo.lock);
    return 0;
}
int sceVideoOutAddFlipEvent(struct kevent *queue, int handle, void *data) { (void)queue; (void)handle; (void)data; return 0; }
int sceVideoOutSetFlipRate(int handle, int rate) { (void)handle; (void)rate; return 0; }
int sceVideoOutGetHdmiRawEdid_(void *edid, size_t bytes) { (void)edid; (void)bytes; return VO_ERROR; }

int sceVideoOutGetFlipStatus(int handle, void *status)
{
    (void)handle;
    uint64_t *words = status;
    pthread_mutex_lock(&vo.lock);
    memset(words, 0, 16 * sizeof(*words));
    words[0] = vo.flips;
    words[3] = (uint64_t)vo.shown_arg;
    pthread_mutex_unlock(&vo.lock);
    return 0;
}

void sceVideoOutSetBufferAttribute2(struct ps5_video_attr *attr, uint64_t format, uint32_t tiling, uint32_t width, uint32_t height, uint64_t option,
                                    uint32_t dcc, uint64_t clear)
{
    (void)tiling; (void)option; (void)dcc; (void)clear;
    memset(attr, 0, sizeof(*attr));
    memcpy(attr->reserved, &format, sizeof(format));
    memcpy(attr->reserved + sizeof(format), (uint32_t[]){width, height}, 2 * sizeof(width));
}

int sceVideoOutRegisterBuffers2(int handle, int set, int first, struct ps5_video_buffer *buffers, int n, struct ps5_video_attr *attr, int category,
                                void *option)
{
    (void)handle; (void)category; (void)option;
    int rc = VO_ERROR;
    pthread_mutex_lock(&vo.lock);
    bool ok = set >= 0 && set < SETS && !vo.set[set] && first >= 0 && n >= 2 && first + n <= SLOTS;
    for (int i = 0; ok && i < n; i++)
        ok = !vo.slot[first + i] && buffers[i].data && !((uintptr_t)buffers[i].data & 0xffff);
    if (ok) {
        for (int i = 0; i < n; i++) {
            vo.slot[first + i] = buffers[i].data;
            vo.set_of[first + i] = set;
        }
        memcpy(&vo.format[set], attr->reserved, sizeof(uint64_t));
        memcpy(&vo.widths[set], attr->reserved + sizeof(uint64_t), sizeof(uint32_t));
        memcpy(&vo.heights[set], attr->reserved + sizeof(uint64_t) + sizeof(uint32_t), sizeof(uint32_t));
        vo.set[set] = true;
        rc = 0;
    }
    pthread_mutex_unlock(&vo.lock);
    return rc;
}

int sceVideoOutUnregisterBuffers(int handle, int set)
{
    (void)handle;
    int rc = VO_ERROR;
    pthread_mutex_lock(&vo.lock);
    if (set >= 0 && set < SETS && vo.set[set]) {
        rc = 0;
        for (int s = 0; s < SLOTS; s++)
            if (vo.slot[s] && vo.set_of[s] == set && (s == vo.shown || s == vo.pending)) rc = VO_ERROR;
        for (int s = 0; !rc && s < SLOTS; s++)
            if (vo.slot[s] && vo.set_of[s] == set) vo.slot[s] = NULL;
        if (!rc) vo.set[set] = false;
    }
    pthread_mutex_unlock(&vo.lock);
    if (rc) fprintf(stderr, "bed: VideoOut refused to unregister set %d\n", set);
    return rc;
}

int sceVideoOutSubmitFlip(int handle, int slot, uint32_t mode, int64_t arg)
{
    (void)handle; (void)mode;
    int rc = VO_ERROR;
    pthread_mutex_lock(&vo.lock);
    if (slot >= 0 && slot < SLOTS && vo.slot[slot] && vo.pending < 0) {
        vo.pending = slot;
        vo.pending_arg = arg;
        rc = 0;
    }
    pthread_mutex_unlock(&vo.lock);
    return rc;
}

int sceKernelCreateEqueue(struct kevent **queue, const char *name) { (void)name; *queue = (struct kevent *)&vo; return 0; }
int sceKernelDeleteEqueue(struct kevent *queue) { (void)queue; return 0; }
int sceKernelWaitEqueue(struct kevent *queue, struct kevent *events, int n, int *count, unsigned *timeout_us)
{
    (void)queue; (void)n;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += (long)(*timeout_us % 1000000) * 1000;
    until.tv_sec += *timeout_us / 1000000 + until.tv_nsec / 1000000000;
    until.tv_nsec %= 1000000000;
    memset(events, 0, sizeof(*events));
    pthread_mutex_lock(&vo.lock);
    while (!vo.events && !pthread_cond_timedwait(&vo.flipped, &vo.lock, &until)) {}
    *count = vo.events ? 1 : 0;
    if (vo.events) vo.events--;
    pthread_mutex_unlock(&vo.lock);
    return *count ? 0 : (int)0x8002003c;
}

/* ---- the foreground app, its user, and no input devices ---- */
int sceSystemServiceGetAppIdOfRunningBigApp(void) { return 7; }
int sceKernelGetAppInfo(pid_t pid, struct ps5_app_info *info) { (void)pid; memset(info, 0, sizeof(*info)); info->app_id = 7; return 0; }
int sceSystemServiceHideSplashScreen(void) { return 0; }
int sceSystemServiceGetStatus(void *status) { (void)status; return VO_ERROR; }
int sceSystemServiceReceiveEvent(void *event) { (void)event; return VO_ERROR; }
int sceSystemServiceEnableSuspendNotification(void) { return 0; }
int sceSystemServiceDisableSuspendNotification(void) { return 0; }
int sceSystemServiceDeclareReadyForSuspend(void) { return 0; }
int sceSystemServiceLoadExec(const char *path, const char **argv) { (void)path; (void)argv; _exit(0); }
int sceUserServiceInitialize(void *option) { (void)option; return 0; }
int sceUserServiceGetForegroundUser(int *user) { *user = 1; return 0; }
int sceUserServiceGetLoginUserIdList(int users[4]) { users[0] = 1; users[1] = users[2] = users[3] = -1; return 0; }
int sceKeyboardInit(void) { return 0; }
int sceKeyboardOpen(int user, int type, int index, void *option) { (void)user; (void)type; (void)index; (void)option; return VO_ERROR; }
int sceKeyboardClose(int handle) { (void)handle; return 0; }
int sceKeyboardReadState(int handle, void *state) { (void)handle; (void)state; return VO_ERROR; }
int sceMouseInit(void) { return 0; }
int sceMouseOpen(int user, int type, int index, void *option) { (void)user; (void)type; (void)index; (void)option; return VO_ERROR; }
int sceMouseRead(int handle, void *data, int n) { (void)handle; (void)data; (void)n; return VO_ERROR; }
int sceMouseClose(int handle) { (void)handle; return 0; }
int scePadInit(void) { return 0; }
int sceMbusSetHidPermittedUsableMode(int mode) { (void)mode; return 0; }
/* Player 1's controller, a DualSense, is a file ($BED_PAD): vm/run.py writes what it does and reads what its motors were told. */
struct bed_pad { uint32_t buttons; uint8_t lx, ly, rx, ry, l2, r2, connected, large, small; };
static struct bed_pad *bed_pad(void)
{
    static struct bed_pad *pad;
    const char *path = getenv("BED_PAD");
    if (pad || !path) return pad;
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    void *va = fd < 0 ? MAP_FAILED : mmap(NULL, sizeof(*pad), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd >= 0) close(fd);
    return pad = va == MAP_FAILED ? NULL : va;
}
int scePadOpen(int user, int type, int index, void *option) { (void)type; (void)index; (void)option; return user == 1 && bed_pad() ? 1 : VO_ERROR; }
int scePadClose(int handle) { (void)handle; return 0; }
int scePadReadState(int handle, struct ps5_pad_data *data)
{
    (void)handle;
    const struct bed_pad pad = *(volatile struct bed_pad *)bed_pad();
    *data = (struct ps5_pad_data){.buttons = pad.buttons, .lx = pad.lx, .ly = pad.ly, .rx = pad.rx, .ry = pad.ry, .l2 = pad.l2, .r2 = pad.r2, .connected = pad.connected};
    return 0;
}
int scePadGetDeviceId(int handle, int *id) { (void)handle; *id = 1; return 0; }
int scePadGetDeviceInfo(int device, void *info) { (void)device; memcpy((char *)info + 16, "\x4c\x05\xe6\x0c", 4); return 0; }      /* 054c:0ce6 (pad_model.h) */
int scePadSetLightBar(int handle, const struct ps5_pad_color *color) { (void)handle; (void)color; return 0; }
int scePadSetVibrationMode(int handle, int mode) { (void)handle; (void)mode; return 0; }
int scePadSetVibration(int handle, const struct ps5_pad_vibration *vibration)
{
    (void)handle;
    bed_pad()->large = vibration->large_motor;
    bed_pad()->small = vibration->small_motor;
    return 0;
}
