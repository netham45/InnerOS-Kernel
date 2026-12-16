/* Integration probe: real bridge/window/presenter and Sony adapter tables over ps5_sony_mock.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "lkl_host.h"
#include "lkl_bridge.h"
#include "lkl_dev.h"
#include "window.h"
#include "ps5_tables.h"
#include "lkl_keep.h"
struct lkl_keep lkl_keep;
#include "ps5_fw_golden.h"
#include "ps5_ad_fdnet.h"
#include "ps5_ad_bridgenet.h"
#include "ps5_ad_shmkq.h"
#include "ps5_ad_shmmap.h"
#include "ps5_sony_mock.h"
extern void *(*dev_test_curthread)(void);

static int failures;
static const char *stage = "TABLE";
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL %s %s:%d: %s\n", stage, __FILE__, __LINE__, #x); failures++; goto done; } } while (0)

/* The host-only pthread layer is kept separate from the Sony raw kernel: the bridge,
 * window and device imports are the untouched ps5_tables_build result. */
static long long now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000000ll + t.tv_nsec;
}
#include "core_host_mock.h"

static int irq_calls[16];
static pthread_mutex_t irq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t irq_cv = PTHREAD_COND_INITIALIZER;
static const struct lkl_bridge_ops *bridge_ops;
int lkl_bridge_register_ops(const struct lkl_bridge_ops *ops) { bridge_ops = ops; return 0; }
int lkl_trigger_irq(int irq)
{
    if (irq > 0 && irq < 16) {
        pthread_mutex_lock(&irq_mu);
        irq_calls[irq]++;
        pthread_cond_broadcast(&irq_cv);
        pthread_mutex_unlock(&irq_mu);
    }
    return 0;
}
int lkl_get_free_irq(const char *name) { (void)name; return 7; }
void lkl_put_irq(int n, const char *name) { (void)n; (void)name; }
void ps5_exit_trace_step(unsigned step, int detail) { (void)step; (void)detail; }   /* the exit trace (core/target/ps5/ps5_exit.c, not linked): ps5_ram.c's teardown steps */
static int wait_irq(int number, int before)
{
    struct timespec deadline;
    int moved;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 2;
    pthread_mutex_lock(&irq_mu);
    while (irq_calls[number] <= before)
        if (pthread_cond_timedwait(&irq_cv, &irq_mu, &deadline) == ETIMEDOUT)
            break;
    moved = irq_calls[number] > before;
    pthread_mutex_unlock(&irq_mu);
    return moved;
}
int lkl_is_running(void) { return 0; } /* BOOT: GPU device is added before starting the guest */

/* In a host test no PS5 page-table route is installed; emulate only its routed
 * thunk address and landing, not an arbitrary callback accepted by the mock. */
static unsigned long long route_handler;
unsigned long long ps5_cfi_thunk(unsigned id) { return id == 6 ? SK_TEXT + 0x2b7670ull : 0; }
static int landing_handler(unsigned id, unsigned long long *p)
{
    if (id != 6 || route_handler == 0)
        return 0;
    *p = route_handler;
    return 1;
}

/* Every core host kthread runs in the one Sony 'lkl' process; the controller
 * and mock compositor have distinct descriptor tables. */
struct launch { void (*fn)(void *); void *arg, *td; int ready; pthread_mutex_t mu; pthread_cond_t cv; };
static void *launch_main(void *v)
{
    struct launch *l = v;
    void (*fn)(void *) = l->fn;
    void *arg = l->arg;
    sk_set_proc(&sk_proc_lkl);
    pthread_mutex_lock(&l->mu);
    l->td = sk_curthread();
    l->ready = 1;
    pthread_cond_signal(&l->cv);
    pthread_mutex_unlock(&l->mu);
    fn(arg);
    return NULL;
}
static int launch_kthread(void (*fn)(void *), void *arg, void **proc, void **td, int flags, int pages, const char *pn, const char *fmt, ...)
{
    struct launch l = { .fn = fn, .arg = arg };
    pthread_t p;
    (void)flags; (void)pages; (void)pn; (void)fmt;
    pthread_mutex_init(&l.mu, NULL);
    pthread_cond_init(&l.cv, NULL);
    if (*proc == NULL) *proc = &sk_proc_lkl;
    if (pthread_create(&p, NULL, launch_main, &l) != 0)
        return 12;
    pthread_detach(p);
    pthread_mutex_lock(&l.mu);
    while (!l.ready) pthread_cond_wait(&l.cv, &l.mu);
    *td = l.td;
    pthread_mutex_unlock(&l.mu);
    pthread_cond_destroy(&l.cv);
    pthread_mutex_destroy(&l.mu);
    return 0;
}
static void launch_exit(void)
{
    PI32(sk_curthread(), SK_TD_STATE) = 0;
    pthread_exit(NULL);
}

static int call(int op, struct lkl_bridge_request *r) { return lkl_bridge_call(op, r); }
static int add_ep(int dirfd, const char *name, unsigned *ep)
{
    struct lkl_ctl_bridge_args a = {0};
    int e;
    a.size = sizeof(a);
    a.action = LKL_BRIDGE_A_ADD;
    a.dirfd = dirfd;
    a.kind = LKL_BRIDGE_KIND_STREAM_ABI;
    a.mode = 0660;
    memcpy(a.guest_path, "/run/lkl-bridge/wayland-0", sizeof("/run/lkl-bridge/wayland-0"));
    snprintf(a.host_name, sizeof(a.host_name), "%s", name);
    e = lkl_bridge_ctl(sk_curthread(), &a);
    *ep = a.id;
    return e;
}
static unsigned long b_open(unsigned ep, int *err)
{
    struct lkl_bridge_request r = { .handle = ep };
    *err = call(LKL_BRIDGE_OP_OPEN, &r);
    return *err == 0 ? r.result_handle : 0;
}
static int b_io(int op, unsigned long h, void *data, size_t len)
{
    struct lkl_bridge_request r = { .handle = h, .buffer = data, .length = len };
    return call(op, &r);
}

#define TRANSFER_BYTES (1024u * 1024u)
struct transfer {
    int fd;
    unsigned char *bytes;
    int result;
};
static void *server_drain(void *arg)
{
    struct transfer *t = arg;
    size_t pos = 0;
    while (pos < TRANSFER_BYTES) {
        long n = sk_srv_recv(&sk_proc_srv, t->fd, t->bytes + pos,
                             TRANSFER_BYTES - pos, NULL, 0, NULL, 3000);
        if (n <= 0) { t->result = (int)n; return NULL; }
        pos += (size_t)n;
    }
    t->result = (int)pos;
    return NULL;
}
static void *server_feed(void *arg)
{
    struct transfer *t = arg;
    t->result = sk_srv_send(&sk_proc_srv, t->fd, t->bytes, TRANSFER_BYTES, NULL, 0, 3000);
    return NULL;
}

/* A server on the mock AF_UNIX namespace, not the host's socket(2).  It
 * processes the Wayland subset used by dev_gpu_wl and checks SCM_RIGHTS by
 * inspecting the same shared object's physical frames. */
enum { WL_DISPLAY = 1, WL_REGISTRY, WL_COMPOSITOR, WL_SHM, WL_WM, WL_SURFACE,
       WL_XDG, WL_TOPLEVEL, WL_POOL, WL_BUFFER, WL_CALLBACK };
static struct wl_sim {
    int listener, fd, pending_fd, stop, kill, connections, errors;
    int registry, configured, acked, pools, buffers, attaches, damages, commits, frames;
    int pixel_checked;
    int releases, callbacks;
    uint32_t kind[512], surface, xdg, toplevel, pool_id, buffer[3], attached, cb;
    uint32_t offset[3], width[3], height[3], stride[3], shown;
    unsigned char *pool;
    size_t pool_size;
    unsigned char rx[65536];
    size_t n;
    pthread_t thread;
} wl = { .listener = -1, .fd = -1, .pending_fd = -1 };

struct wl_packet { unsigned char bytes[512]; size_t n; };
static void packet_begin(struct wl_packet *p, uint32_t obj, uint16_t opcode)
{
    memset(p, 0, sizeof(*p));
    memcpy(p->bytes, &obj, 4);
    memcpy(p->bytes + 4, &opcode, 2);
    p->n = 8;
}
static void packet_word(struct wl_packet *p, uint32_t word)
{
    memcpy(p->bytes + p->n, &word, 4);
    p->n += 4;
}
static void packet_string(struct wl_packet *p, const char *s)
{
    size_t n = strlen(s) + 1;
    packet_word(p, (uint32_t)n);
    memcpy(p->bytes + p->n, s, n);
    p->n += (n + 3) & ~(size_t)3;
}
static int packet_send(struct wl_packet *p)
{
    uint16_t n = (uint16_t)p->n;
    memcpy(p->bytes + 6, &n, 2);
    return sk_srv_send(&sk_proc_srv2, wl.fd, p->bytes, p->n, NULL, 0, 1500);
}
static void wl_event(uint32_t obj, uint16_t opcode, uint32_t a)
{
    struct wl_packet p;
    packet_begin(&p, obj, opcode);
    packet_word(&p, a);
    if (packet_send(&p) != 0) wl.errors++;
}
static uint32_t wl_word(const unsigned char *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static void wl_request(uint32_t id, uint16_t op, const unsigned char *arg, size_t n)
{
    uint32_t a = n >= 4 ? wl_word(arg) : 0;
    struct wl_packet p;
    unsigned i;
    if (id >= 512 || wl.kind[id] == 0) { wl.errors++; return; }
    switch (wl.kind[id]) {
    case WL_DISPLAY:
        if (op == 1) {
            wl.kind[a] = WL_REGISTRY;
            wl.registry = (int)a;
            for (i = 1; i <= 3; i++) {
                const char *names[] = {"", "wl_compositor", "wl_shm", "xdg_wm_base"};
                packet_begin(&p, a, 0);
                packet_word(&p, i);
                packet_string(&p, names[i]);
                packet_word(&p, i == 1 ? 4 : i == 2 ? 1 : 3);
                if (packet_send(&p) != 0) wl.errors++;
            }
        } else if (op == 0) {
            wl.kind[a] = WL_CALLBACK;
            wl_event(a, 0, 0);
            wl_event(1, 1, a);
            wl.kind[a] = 0;
        } else wl.errors++;
        break;
    case WL_REGISTRY:
        if (op != 0 || n < 16) { wl.errors++; break; }
        {
            uint32_t name = a, slen = wl_word(arg + 4), at = 8 + ((slen + 3) & ~3u);
            if (at + 8 > n) { wl.errors++; break; }
            a = wl_word(arg + at + 4);
            if (a >= 512 || name < 1 || name > 3) { wl.errors++; break; }
            wl.kind[a] = name == 1 ? WL_COMPOSITOR : name == 2 ? WL_SHM : WL_WM;
        }
        break;
    case WL_COMPOSITOR:
        if (op != 0 || a >= 512) { wl.errors++; break; }
        wl.kind[a] = WL_SURFACE;
        wl.surface = a;
        break;
    case WL_WM:
        if (op == 2 && a < 512) { wl.kind[a] = WL_XDG; wl.xdg = a; }
        break;
    case WL_XDG:
        if (op == 1 && a < 512) { wl.kind[a] = WL_TOPLEVEL; wl.toplevel = a; }
        else if (op == 4) wl.acked++;
        break;
    case WL_TOPLEVEL: break;
    case WL_SHM:
        if (op != 0 || n < 8 || a >= 512 || wl.pending_fd < 0) { wl.errors++; break; }
        wl.pool_id = a;
        wl.kind[a] = WL_POOL;
        wl.pool = sk_shm_view(sk_srv_file(&sk_proc_srv2, wl.pending_fd), &wl.pool_size);
        if (!wl.pool || wl.pool_size != wl_word(arg + 4)) wl.errors++;
        wl.pools++;
        (void)sk_srv_close(&sk_proc_srv2, wl.pending_fd);
        wl.pending_fd = -1;
        break;
    case WL_POOL:
        if (op == 0 && n >= 24) {
            for (i = 0; i < 3 && wl.buffer[i] != 0; i++) {}
            if (i == 3 || a >= 512) { wl.errors++; break; }
            wl.buffer[i] = a;
            wl.kind[a] = WL_BUFFER;
            wl.offset[i] = wl_word(arg + 4);
            wl.width[i] = wl_word(arg + 8);
            wl.height[i] = wl_word(arg + 12);
            wl.stride[i] = wl_word(arg + 16);
            wl.buffers++;
        } else if (op == 1) {
            wl.kind[id] = 0;
            if (wl.pool) sk_shm_unview(wl.pool, wl.pool_size);
            wl.pool = NULL;
            wl_event(1, 1, id);
        }
        break;
    case WL_BUFFER:
        if (op == 0) {
            for (i = 0; i < 3; i++) if (wl.buffer[i] == id) wl.buffer[i] = 0;
            wl.kind[id] = 0;
            wl_event(1, 1, id);
        }
        break;
    case WL_SURFACE:
        if (op == 1) { wl.attached = a; wl.attaches++; }
        if (op == 9) wl.damages++;
        if (op == 3) { wl.cb = a; wl.kind[a] = WL_CALLBACK; wl.callbacks++; }
        if (op == 6) {
            wl.commits++;
            if (!wl.configured && wl.toplevel != 0) {
                wl.configured = 1;
                packet_begin(&p, wl.toplevel, 0);
                packet_word(&p, 64);
                packet_word(&p, 64);
                packet_word(&p, 0);
                if (packet_send(&p) != 0) wl.errors++;
                wl_event(wl.xdg, 0, 101);
            } else if (wl.attached) {
                unsigned slot;
                for (slot = 0; slot < 3 && wl.buffer[slot] != wl.attached; slot++) {}
                if (slot == 3 || !wl.pool || (size_t)wl.offset[slot] + wl.stride[slot] * wl.height[slot] > wl.pool_size)
                    wl.errors++;
                else {
                    size_t byte;
                    if (wl.width[slot] != 64 || wl.height[slot] != 64 || wl.stride[slot] != 256) wl.errors++;
                    else {
                        for (byte = 0; byte < 64u * 64u * 4u; byte++)
                            if (wl.pool[wl.offset[slot] + byte] != (unsigned char)(byte * 13u + (byte >> 6))) break;
                        if (byte != 64u * 64u * 4u) wl.errors++;
                        else wl.pixel_checked++;
                    }
                }
                if (wl.shown && wl.shown != wl.attached) {
                    packet_begin(&p, wl.shown, 0);
                    if (packet_send(&p) != 0) wl.errors++;
                    wl.releases++;
                }
                wl.shown = wl.attached;
                wl.frames++;
                if (wl.cb) {
                    wl_event(wl.cb, 0, (uint32_t)wl.frames);
                    wl_event(1, 1, wl.cb);
                    wl.kind[wl.cb] = 0;
                    wl.cb = 0;
                }
            }
        }
        break;
    case WL_CALLBACK: break;
    default: wl.errors++; break;
    }
}
static void wl_reset(void)
{
    if (wl.pool) sk_shm_unview(wl.pool, wl.pool_size);
    if (wl.pending_fd >= 0) (void)sk_srv_close(&sk_proc_srv2, wl.pending_fd);
    memset(wl.kind, 0, sizeof(wl.kind));
    wl.kind[1] = WL_DISPLAY;
    wl.pool = NULL;
    wl.pool_size = 0;
    wl.pending_fd = -1;
    wl.n = 0;
    wl.surface = wl.xdg = wl.toplevel = wl.pool_id = wl.attached = wl.cb = wl.shown = 0;
    memset(wl.buffer, 0, sizeof(wl.buffer));
    wl.configured = 0;
}
static void *wl_server(void *unused)
{
    (void)unused;
    wl_reset();
    while (!__atomic_load_n(&wl.stop, __ATOMIC_ACQUIRE)) {
        long n;
        int fd = -1, nfds = 0;
        size_t pos;
        if (wl.fd < 0) {
            wl.fd = sk_srv_accept(&sk_proc_srv2, wl.listener, 200);
            if (wl.fd < 0) continue;
            wl.connections++;
            wl_reset();
        }
        if (__atomic_exchange_n(&wl.kill, 0, __ATOMIC_SEQ_CST)) {
            (void)sk_srv_close(&sk_proc_srv2, wl.fd);
            wl.fd = -1;
            wl_reset();
            continue;
        }
        n = sk_srv_recv(&sk_proc_srv2, wl.fd, wl.rx + wl.n, sizeof(wl.rx) - wl.n,
                        &fd, 1, &nfds, 100);
        if (n == -SKE_AGAIN) continue;
        if (n <= 0) {
            (void)sk_srv_close(&sk_proc_srv2, wl.fd);
            wl.fd = -1;
            wl_reset();
            continue;
        }
        if (nfds) {
            if (wl.pending_fd >= 0) wl.errors++;
            else wl.pending_fd = fd;
        }
        wl.n += (size_t)n;
        for (pos = 0; wl.n - pos >= 8;) {
            uint32_t obj = wl_word(wl.rx + pos);
            uint32_t header = wl_word(wl.rx + pos + 4);
            size_t len = header >> 16;
            if (len < 8 || len > sizeof(wl.rx)) { wl.errors++; break; }
            if (wl.n - pos < len) break;
            wl_request(obj, header & 65535u, wl.rx + pos + 8, len - 8);
            pos += len;
        }
        if (pos) {
            memmove(wl.rx, wl.rx + pos, wl.n - pos);
            wl.n -= pos;
        }
    }
    if (wl.fd >= 0) (void)sk_srv_close(&sk_proc_srv2, wl.fd);
    wl.fd = -1;
    wl_reset();
    return NULL;
}
static int wl_wait(int *field, int target, unsigned ms)
{
    long long until = now_ns() + (long long)ms * 1000000ll;
    while (now_ns() < until) {
        if (__atomic_load_n(field, __ATOMIC_ACQUIRE) >= target) return 1;
        usleep(1000);
    }
    return __atomic_load_n(field, __ATOMIC_ACQUIRE) >= target;
}
/* A compact guest virtio-PCI control queue: real GPU commands run through
 * dev_gpu.c and dev_gpu_scanout.c, not calls to a private presenter function. */
struct gpu_desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct gpu_head { uint32_t type, flags; uint64_t fence; uint32_t ctx; uint8_t ring, pad[3]; };
struct gpu_rect { uint32_t x, y, w, h; };
static struct gpu_guest {
    struct lkl_pci_dev *pci;
    struct lkl_dev_pci_ops *ops;
    unsigned long bar;
    unsigned char *ram, *cmd, *resp, *pixels, *used;
    struct gpu_desc *desc;
    uint16_t *avail;
    uint16_t idx, seen;
} guest;
static int gpu_reg(uint32_t off, uint32_t *v, int bytes, int wr)
{
    return lkl_dev_iomem_access((void *)(guest.bar + off), v, bytes, wr);
}
static int gpu_set(uint32_t off, uint32_t v, int bytes) { return gpu_reg(off, &v, bytes, 1); }
static int gpu_get(uint32_t off, uint32_t *v, int bytes) { return gpu_reg(off, v, bytes, 0); }
static int gpu_guest_init(void)
{
    uint32_t val, feature[2];
    unsigned i;
    lkl_core_host_ops.shmem_init(2u << 20);
    guest.ram = lkl_core_host_ops.shmem_mmap((void *)0x50000000, 0, 2u << 20, LKL_PROT_READ | LKL_PROT_WRITE);
    if (!guest.ram || lkl_host_ram_base() != (unsigned long)guest.ram) return -2;
    guest.ops = lkl_core_host_ops.pci_ops;
    guest.pci = guest.ops->add("gpu", guest.ram, 2u << 20);
    if (!guest.pci) return -3;
    val = 6;
    if (guest.ops->write(guest.pci, 4, 2, &val) != 2) return -4;
    guest.bar = (unsigned long)guest.ops->resource_alloc(guest.pci, 0x4000, 0);
    if (!guest.bar || guest.ops->irq_init(guest.pci, 7)) return -5;
    guest.desc = (void *)(guest.ram + 0x0000);
    guest.avail = (void *)(guest.ram + 0x2000);
    guest.used = guest.ram + 0x4000;
    guest.cmd = guest.ram + 0x6000;
    guest.resp = guest.ram + 0x7000;
    guest.pixels = guest.ram + 0x10000;
    memset(guest.ram, 0, 0x20000);
    if (gpu_set(0x14, 0, 1) || gpu_set(0x14, 1, 1) || gpu_set(0x14, 3, 1)) return -6;
    for (i = 0; i < 2; i++) {
        if (gpu_set(0x00, i, 4) || gpu_get(0x04, &feature[i], 4) ||
            gpu_set(0x08, i, 4) || gpu_set(0x0c, feature[i], 4)) return -7;
    }
    if (gpu_set(0x14, 11, 1) || gpu_set(0x16, 0, 2)) return -8;
    if (gpu_get(0x18, &val, 2) || val != 256) return -9;
    if (gpu_set(0x18, 256, 2) ||
        gpu_set(0x20, (uint32_t)(uintptr_t)guest.desc, 4) ||
        gpu_set(0x24, (uint32_t)((uintptr_t)guest.desc >> 32), 4) ||
        gpu_set(0x28, (uint32_t)(uintptr_t)guest.avail, 4) ||
        gpu_set(0x2c, (uint32_t)((uintptr_t)guest.avail >> 32), 4) ||
        gpu_set(0x30, (uint32_t)(uintptr_t)guest.used, 4) ||
        gpu_set(0x34, (uint32_t)((uintptr_t)guest.used >> 32), 4) ||
        gpu_set(0x1c, 1, 2) || gpu_set(0x14, 15, 1)) return -10;
    return 0;
}
static uint32_t gpu_command(const void *command, unsigned size, const void *extra, unsigned more)
{
    long long until;
    uint32_t response = 0;
    if (size + more > 4096) return 0;
    memcpy(guest.cmd, command, size);
    if (more) memcpy(guest.cmd + size, extra, more);
    memset(guest.resp, 0, 256);
    guest.desc[0] = (struct gpu_desc){ .addr = (uint64_t)(uintptr_t)guest.cmd,
                                      .len = size + more, .flags = 1, .next = 1 };
    guest.desc[1] = (struct gpu_desc){ .addr = (uint64_t)(uintptr_t)guest.resp,
                                      .len = 256, .flags = 2 };
    guest.avail[2 + guest.idx % 256] = 0;
    __atomic_store_n(&guest.avail[1], ++guest.idx, __ATOMIC_RELEASE);
    if (gpu_set(0x3000, 0, 2) != 0) return 0;
    until = now_ns() + 3000ll * 1000000ll;
    while (now_ns() < until && __atomic_load_n((uint16_t *)(guest.used + 2), __ATOMIC_ACQUIRE) == guest.seen)
        usleep(200);
    if (__atomic_load_n((uint16_t *)(guest.used + 2), __ATOMIC_ACQUIRE) == guest.seen) return 0;
    guest.seen++;
    memcpy(&response, guest.resp, 4);
    return response;
}
static int gpu_prepare_pixels(void)
{
    struct { struct gpu_head h; uint32_t id, format, w, height; } create = { .h = { .type = 0x101 },
                                                                              .id = 37, .format = 2, .w = 64, .height = 64 };
    struct { struct gpu_head h; uint32_t id, n; } attach = { .h = { .type = 0x106 }, .id = 37, .n = 1 };
    struct { uint64_t addr; uint32_t len, pad; } backing = { (uint64_t)(uintptr_t)guest.pixels, 64 * 64 * 4, 0 };
    struct { struct gpu_head h; struct gpu_rect r; uint32_t scanout, id; } set = {
        .h = { .type = 0x103 }, .r = { 0, 0, 64, 64 }, .scanout = 0, .id = 37 };
    unsigned i;
    for (i = 0; i < 64 * 64 * 4; i++) guest.pixels[i] = (unsigned char)(i * 13u + (i >> 6));
    if (gpu_command(&create, sizeof(create), NULL, 0) != 0x1100 ||
        gpu_command(&attach, sizeof(attach), &backing, sizeof(backing)) != 0x1100 ||
        gpu_command(&set, sizeof(set), NULL, 0) != 0x1100) return -1;
    return 0;
}
static uint32_t gpu_flush(void)
{
    struct { struct gpu_head h; struct gpu_rect r; uint32_t id, pad; } flush = {
        .h = { .type = 0x104 }, .r = { 0, 0, 64, 64 }, .id = 37 };
    return gpu_command(&flush, sizeof(flush), NULL, 0);
}


int main(void)
{
    const struct ps5_bases bases = { .text = SK_TEXT, .data = SK_TEXT };
    struct ps5_table_stats st;
    struct lkl_kimports sony;
    struct lkl_kabi sony_abi;
    struct lkl_host_cfg cfg = {0};
    struct sk_dir *dir;
    struct lkl_bridge_request req = {0};
    struct lkl_bridge_stats bs;
    struct sk_audit_s audit;
    unsigned ep = 0;
    unsigned long h = 0;
    int dirfd = -1, lfd = -1, sfd = -1, e = 0, host_up = 0, bridge_up = 0, dev_up = 0, wl_up = 0;
    struct ps5_fdnet_stats fdnet;
    struct ps5_bridgenet_stats bridgenet;
    struct ps5_shmkq_stats shmkq;
    struct ps5_shmmap_stats shmmap;

    if (ps5_fw_bind_golden()) {
        fprintf(stderr, "golden firmware table binding failed\n");
        return 1;
    }
    sk_kernel_init();
    sk_map_pages(ps5_fw(PS5_FW_SYMBOL_STATHZ), sizeof(int), PROT_READ | PROT_WRITE);
    *(int *)(SK_TEXT + ps5_fw(PS5_FW_SYMBOL_STATHZ)) = 1000;
    setup_mock();
    ps5_tables_build(&bases, &sony, &sony_abi, &st);
    /* These are the complete, actual gate sets, not a summary count. */
#define GATE(f) REQUIRE(sony.f != NULL)
    GATE(kern_socket); GATE(kern_connectat); GATE(kern_sendit); GATE(kern_shutdown);
    GATE(kern_close); GATE(kern_setsockopt); GATE(fget); GATE(fdrop);
    GATE(finstall); GATE(soreceive); GATE(soupcall_set); GATE(soupcall_clear);
    GATE(m_freem); GATE(shm_map); GATE(shm_unmap); GATE(pmap_kextract);
    GATE(shm_file_info); GATE(PHYS_TO_VM_PAGE); GATE(shm_create);
    GATE(kern_ftruncate); GATE(kq_op);
#undef GATE
    REQUIRE(sony_abi.sizeof_msghdr == 48 && sony_abi.sizeof_iovec == 16 && sony_abi.sizeof_uio <= 160);
    REQUIRE(sony_abi.thread_td_retval != LKL_KABI_ABSENT && sony_abi.k_UIO_SYSSPACE != 0);
    REQUIRE(sony_abi.k_UTICK_NS == 1000000);
    printf("PASS TABLE\n"); fflush(stdout);

    stage = "BRIDGE";
    route_handler = (unsigned long long)(uintptr_t)ps5_upcall_dispatch;
    sk_landing_handler = landing_handler;
    host_test_curthread = sk_curthread;
    ki.kproc_kthread_add = launch_kthread;
    ki.kthread_exit = launch_exit;
    kabi.thread_td_kstack = SK_TD_KSTACK;
    kabi.thread_td_kstack_pages = SK_TD_KPAGES;
    kabi.thread_td_tid = SK_TD_TID;
    kabi.thread_td_state = SK_TD_STATE;
    kabi.thread_td_retval = 0x408;
    lkl_core_imports = sony;
    lkl_core_kabi = sony_abi;
    REQUIRE(lkl_host_init(&ki, &kabi, &cfg) == 0);
    host_up = 1;
    REQUIRE(lkl_bridge_register() == 0);
    bridge_up = 1;
    REQUIRE(bridge_ops != NULL);
    req.flags = LKL_BRIDGE_IRQ_DATA;
    req.irq = 5;
    REQUIRE(call(LKL_BRIDGE_OP_REGISTER_IRQ, &req) == 0);
    dirfd = sk_mkdir_fd(&sk_proc_ctl, &dir);
    REQUIRE(dirfd >= 0);
    lfd = sk_srv_listen(&sk_proc_srv, dir, "wayland-0");
    REQUIRE(lfd >= 0);
    REQUIRE(add_ep(dirfd, "wayland-0", &ep) == 0);
    h = b_open(ep, &e);
    REQUIRE(h != 0 && e == 0);
    sfd = sk_srv_accept(&sk_proc_srv, lfd, 1500);
    REQUIRE(sfd >= 0);
    /* No timer or polling thread supplies readiness: only the Sony mock's
     * sockbuf wake invokes the routed upcall. */
    {
        char b[16] = {0};
        long start = sk_wake_upcalls;
        int irq_before = irq_calls[5];
        REQUIRE(b_io(LKL_BRIDGE_OP_RECV, h, b, sizeof(b)) == -11);
        REQUIRE(sk_srv_send(&sk_proc_srv, sfd, "PS5", 3, NULL, 0, 1000) == 0);
        REQUIRE(sk_wake_upcalls > start && wait_irq(5, irq_before));
        REQUIRE(b_io(LKL_BRIDGE_OP_RECV, h, b, sizeof(b)) == 3 && memcmp(b, "PS5", 3) == 0);
        REQUIRE(b_io(LKL_BRIDGE_OP_SEND, h, "BACK", 4) == 4);
        REQUIRE(sk_srv_recv(&sk_proc_srv, sfd, b, sizeof(b), NULL, 0, NULL, 1000) == 4 && memcmp(b, "BACK", 4) == 0);
    }
    {
        unsigned char *src = malloc(TRANSFER_BYTES), *dst = malloc(TRANSFER_BYTES);
        struct transfer x = { .fd = sfd, .bytes = dst, .result = -1 };
        pthread_t worker;
        size_t pos;
        int irq_before;
        long long transfer_deadline = now_ns() + 10ll * 1000000000ll;
        REQUIRE(src && dst);
        for (pos = 0; pos < TRANSFER_BYTES; pos++) src[pos] = (unsigned char)(pos * 31u + (pos >> 13));
        REQUIRE(pthread_create(&worker, NULL, server_drain, &x) == 0);
        pos = 0;
        while (pos < TRANSFER_BYTES) {
            int n = b_io(LKL_BRIDGE_OP_SEND, h, src + pos, TRANSFER_BYTES - pos);
            if (n == -11) {
                irq_before = irq_calls[5];
                (void)wait_irq(5, irq_before);
                REQUIRE(now_ns() < transfer_deadline);
            } else {
                REQUIRE(n > 0);
                pos += (size_t)n;
            }
        }
        pthread_join(worker, NULL);
        REQUIRE(x.result == TRANSFER_BYTES && memcmp(src, dst, TRANSFER_BYTES) == 0);
        x.bytes = src;
        x.result = -1;
        REQUIRE(pthread_create(&worker, NULL, server_feed, &x) == 0);
        pos = 0;
        transfer_deadline = now_ns() + 10ll * 1000000000ll;
        while (pos < TRANSFER_BYTES) {
            int n = b_io(LKL_BRIDGE_OP_RECV, h, dst + pos, TRANSFER_BYTES - pos);
            if (n == -11) {
                irq_before = irq_calls[5];
                (void)wait_irq(5, irq_before);
                REQUIRE(now_ns() < transfer_deadline);
            } else {
                REQUIRE(n > 0);
                pos += (size_t)n;
            }
        }
        pthread_join(worker, NULL);
        REQUIRE(x.result == 0 && memcmp(src, dst, TRANSFER_BYTES) == 0);
        free(src);
        free(dst);
    }
    {
        char b[8];
        REQUIRE(sk_srv_close(&sk_proc_srv, sfd) == 0);
        sfd = -1;
        e = b_io(LKL_BRIDGE_OP_RECV, h, b, sizeof(b));
        REQUIRE(e == 0 || e == -11);
        if (e == -11) {
            int before = irq_calls[5];
            REQUIRE(wait_irq(5, before));
            REQUIRE(b_io(LKL_BRIDGE_OP_RECV, h, b, sizeof(b)) == 0);
        }
        req.handle = h;
        REQUIRE(call(LKL_BRIDGE_OP_CLOSE, &req) == 0);
        h = 0;
        lkl_bridge_stats_get(&bs);
        REQUIRE(bs.conns_live == 0 && bs.upcalls_armed == 0);
    }
    printf("PASS BRIDGE\n"); fflush(stdout);

    stage = "SHM RIGHT";
    h = b_open(ep, &e);
    REQUIRE(h && e == 0);
    sfd = sk_srv_accept(&sk_proc_srv, lfd, 1500);
    REQUIRE(sfd >= 0);
    {
        int fds[2], received = -1, nreceived = 0;
        struct lkl_bridge_right rights[LKL_BRIDGE_MAX_RIGHTS] = {{0}};
        struct lkl_bridge_request rx = { .handle = h, .rights = rights };
        struct lkl_win_info map;
        struct lkl_win_stats ws;
        unsigned char *key, *pool, *view;
        size_t size;
        lkl_u64 obj, pa, previous;
        long n;
        unsigned i;
        int base = irq_calls[5];

        fds[0] = sk_srv_shm_create(&sk_proc_srv, 4096, 0);
        fds[1] = sk_srv_shm_create(&sk_proc_srv, 65536, 0);
        REQUIRE(fds[0] >= 0 && fds[1] >= 0);
        key = sk_shm_view(sk_srv_file(&sk_proc_srv, fds[0]), &size);
        REQUIRE(key && size == 4096);
        memcpy(key, "xkb_keymap {}", 13);
        pool = sk_shm_view(sk_srv_file(&sk_proc_srv, fds[1]), &size);
        REQUIRE(pool && size == 65536);
        for (i = 0; i < 65536; i++) pool[i] = (unsigned char)(i * 17u + (i >> 8));
        REQUIRE(sk_srv_send(&sk_proc_srv, sfd, "KP", 2, fds, 2, 1000) == 0);
        REQUIRE(wait_irq(5, base));
        {
            char wire[8] = {0};
            rx.buffer = wire;
            rx.length = sizeof(wire);
            REQUIRE(call(LKL_BRIDGE_OP_RECV, &rx) == 2);
            REQUIRE(memcmp(wire, "KP", 2) == 0 && rx.nrights == 2);
        }
        REQUIRE(rights[0].kind == LKL_BRIDGE_RIGHT_SHM && rights[0].length == 4096);
        REQUIRE(rights[1].kind == LKL_BRIDGE_RIGHT_SHM && rights[1].length == 65536);
        REQUIRE((rights[0].address & (SK_PAGE - 1)) == 0 && (rights[1].address & (SK_PAGE - 1)) == 0);
        REQUIRE(memcmp((void *)rights[0].address, key, 4096) == 0);
        REQUIRE(memcmp((void *)rights[1].address, pool, 65536) == 0);
        for (i = 0; i < 65536; i += 4096) {
            void *page = NULL;
            REQUIRE(lkl_win_pa(rights[1].address + i, LKL_PROT_READ, &pa) == 0);
            REQUIRE(pa == lkl_core_imports.pmap_kextract(rights[1].address + i));
            REQUIRE(lkl_win_page(rights[1].address + i, LKL_PROT_READ, &page) == 0);
            REQUIRE(page == lkl_core_imports.PHYS_TO_VM_PAGE(pa));
            if (i % SK_PAGE != 0) REQUIRE(pa == previous + 4096);
            previous = pa;
        }
        REQUIRE(sk_srv_close(&sk_proc_srv, fds[0]) == 0);
        REQUIRE(sk_srv_close(&sk_proc_srv, fds[1]) == 0);
        sk_shm_unview(key, 4096);
        sk_shm_unview(pool, 65536);

        req.handle = 0;
        REQUIRE(call(LKL_BRIDGE_OP_OBJ_CREATE, &req) == 0);
        obj = req.result_handle;
        req.handle = obj;
        req.length = 65536;
        REQUIRE(call(LKL_BRIDGE_OP_OBJ_RESIZE, &req) == 0);
        req.offset = 0;
        REQUIRE(call(LKL_BRIDGE_OP_OBJ_MAP, &req) == 0);
        map.id = req.result_handle;
        map.kva = req.address;
        REQUIRE((map.kva & (SK_PAGE - 1)) == 0);
        memcpy((void *)(uintptr_t)map.kva, "guest pool: shared across right", 31);
        {
            char wire = 'G';
            struct lkl_bridge_right outgoing = { .kind = LKL_BRIDGE_RIGHT_OBJ, .handle = obj };
            struct lkl_bridge_request tx = { .handle = h, .buffer = &wire, .length = 1,
                                              .rights = &outgoing, .nrights = 1 };
            REQUIRE(call(LKL_BRIDGE_OP_SEND, &tx) == 1);
        }
        {
            char wire = 0;
            n = sk_srv_recv(&sk_proc_srv, sfd, &wire, 1, &received, 1, &nreceived, 1000);
            REQUIRE(n == 1 && wire == 'G' && nreceived == 1 && received >= 0);
        }
        view = sk_shm_view(sk_srv_file(&sk_proc_srv, received), &size);
        REQUIRE(view && size == 65536 && memcmp(view, (void *)(uintptr_t)map.kva, 65536) == 0);
        sk_shm_unview(view, size);
        REQUIRE(sk_srv_close(&sk_proc_srv, received) == 0);
        REQUIRE(lkl_win_release(map.id) == 0);
        REQUIRE(lkl_win_obj_release(obj) == 0);
        REQUIRE(sk_srv_close(&sk_proc_srv, sfd) == 0);
        sfd = -1;
        req.handle = h;
        REQUIRE(call(LKL_BRIDGE_OP_CLOSE, &req) == 0);
        h = 0;
        REQUIRE(lkl_win_release(rights[0].handle) == 0);
        REQUIRE(lkl_win_release(rights[1].handle) == 0);
        lkl_win_stats_get(&ws);
        REQUIRE(ws.slots_live == 0 && ws.objs_live == 0 && ws.unmap_stuck == 0);
    }
    printf("PASS SHM RIGHT\n"); fflush(stdout);

    stage = "PRESENTER";
    wl.listener = sk_srv_listen(&sk_proc_srv2, dir, "outer");
    REQUIRE(wl.listener >= 0);
    wl.fd = wl.pending_fd = -1;
    REQUIRE(pthread_create(&wl.thread, NULL, wl_server, NULL) == 0);
    wl_up = 1;
    dev_test_curthread = sk_curthread;
    REQUIRE(lkl_dev_init(&sony, &sony_abi, &lkl_core_host_ops) == 0);
    dev_up = 1;
    {
        struct lkl_gpu_cfg gpu = { .size = sizeof(gpu), .dirfd = dirfd,
                                   .wl_dirfd = dirfd, .scanout_w = 64, .scanout_h = 64,
                                   .io_timeout_ms = 1500 };
        memcpy(gpu.socket_name, "vtest", sizeof("vtest"));
        memcpy(gpu.wl_name, "outer", sizeof("outer"));
        e = lkl_dev_gpu_add(&gpu, NULL);
        if (e != 0) fprintf(stderr, "PRESENTER gpu_add=%d\n", e);
        REQUIRE(e == 0);
        REQUIRE(wl_wait(&wl.configured, 1, 4000));
        REQUIRE(wl_wait(&wl.acked, 1, 4000));
        REQUIRE(wl.errors == 0 && wl.connections == 1);
    }
    e = gpu_guest_init();
    if (e != 0) fprintf(stderr, "PRESENTER gpu_guest_init=%d\n", e);
    REQUIRE(e == 0);
    REQUIRE(gpu_prepare_pixels() == 0);
    REQUIRE(gpu_flush() == 0x1100);
    REQUIRE(wl_wait(&wl.frames, 1, 4000));
    REQUIRE(wl_wait(&wl.pixel_checked, 1, 4000));
    REQUIRE(wl.attaches >= 1 && wl.damages >= 1 && wl.callbacks >= 1);
    REQUIRE(gpu_flush() == 0x1100);
    REQUIRE(wl_wait(&wl.frames, 2, 4000));
    REQUIRE(wl.releases >= 1 && wl.errors == 0);
    __atomic_store_n(&wl.kill, 1, __ATOMIC_RELEASE);
    REQUIRE(wl_wait(&wl.connections, 2, 7000));
    REQUIRE(wl_wait(&wl.acked, 2, 4000));
    REQUIRE(gpu_flush() == 0x1100);
    REQUIRE(wl_wait(&wl.frames, 3, 4000));
    REQUIRE(wl.pixel_checked >= 3 && wl.errors == 0);
    printf("PASS PRESENTER\n"); fflush(stdout);

    stage = "LEAKS";


done:
    if (dev_up) lkl_dev_fini();
    if (wl_up) {
        __atomic_store_n(&wl.stop, 1, __ATOMIC_RELEASE);
        pthread_join(wl.thread, NULL);
    }
    if (wl.listener >= 0) (void)sk_srv_close(&sk_proc_srv2, wl.listener);
    if (h) { req.handle = h; (void)call(LKL_BRIDGE_OP_CLOSE, &req); }
    if (sfd >= 0) (void)sk_srv_close(&sk_proc_srv, sfd);
    if (lfd >= 0) (void)sk_srv_close(&sk_proc_srv, lfd);
    if (bridge_up) (void)lkl_bridge_fini();
    if (dirfd >= 0) (void)sk_srv_close(&sk_proc_ctl, dirfd);
    if (host_up) lkl_host_mem_release();
    if (host_up) (void)lkl_host_fini();
    sk_audit(&audit);
    ps5_ad_fdnet_stats(&fdnet);
    ps5_ad_bridgenet_stats(&bridgenet);
    ps5_ad_shmkq_stats(&shmkq);
    ps5_ad_shmmap_stats(&shmmap);
    fprintf(stderr, "AUDIT files=%ld socks=%ld fds=%d/%d/%d/%d shm=%ld maps=%ld/%u kva=%ld kq=%ld knotes=%ld frames=%ld wired=%ld qgroups=%ld dirs=%ld mbufs=%ld records=%u refused=%u/%u/%u/%u host_alloc=%ld blocks=%ld viol=%d stage=%s\n",
        audit.files, audit.socks, audit.fds_ctl, audit.fds_lkl, audit.fds_srv, audit.fds_srv2,
        audit.shmfd, audit.kmappings, shmmap.live, audit.kva, audit.kq, audit.knotes, audit.frames,
        audit.wired, audit.qgroups, audit.dirs, audit.mbufs, fdnet.upcall_live,
        fdnet.refused, bridgenet.refused, shmkq.refused, shmmap.refused,
        MOCK_LIVE(), blocks_live, sk_viol, stage);
    for (int j = 0; j < sk_viol && j < 16; j++) fprintf(stderr, "VIOL %s\n", sk_viol_msg[j]);
    if (audit.files || audit.socks || audit.fds_ctl || audit.fds_lkl || audit.fds_srv || audit.fds_srv2 ||
        audit.mbufs || audit.shmfd || audit.kq || audit.knotes || audit.frames || audit.wired ||
        audit.kva || audit.qgroups || audit.dirs || audit.kmappings || fdnet.upcall_live ||
        fdnet.refused || bridgenet.refused || shmkq.refused || shmmap.refused || shmmap.live ||
        shmmap.lost_pages || sk_viol || MOCK_LIVE() || blocks_live) failures++;
    if (!failures) { printf("PASS LEAKS\n"); fflush(stdout); }
    return failures ? 1 : 0;
}
