/* The guest session of the test bed's compositor. On the console the compositor loads the core, gives it memory and boots the guest
 * (session_ps5.c); on FreeBSD the core is a kernel module and lklctl boots it (testbed/desktop/vm/drive.py), so this only
 *   - gives gpud the guest's pages, as session_ps5_dumb.c and session_ps5_rammap.c do: the core on FreeBSD names them by physical
 *     address, and /dev/mem maps those;
 *   - says when gpud is ready for the guest ($BED_READY appears) and learns when the guest is gone ($BED_HALTED appears).
 *   - hands controllers to the core: on FreeBSD its interface belongs to a process that attached to it, vm/pads.c ($BED_BRIDGE).
 *   - leaves a core file when it crashed, for compositor-backtrace.txt: its own fatal handler only exits.
 * The rest answers "nothing": no core log, no diagnostics. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wlr/util/log.h>
#include "bridge.h"
#include "pad_events.h"
#include "ps5wl_gpud.h"
#include "runtime.h"
#include "session_ops.h"
#include "session_start_async.h"

static int mem = -1;

static void *map_anywhere(uint64_t bytes, uint64_t alignment)
{
    const size_t span = (size_t)(bytes + alignment);
    char *raw = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    char *at = (char *)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (at > raw) munmap(raw, (size_t)(at - raw));
    munmap(at + bytes, (size_t)(raw + span - (at + bytes)));
    return at;
}

/* ---- pages for the GPU (session_ps5_dumb.c) ---- */
static int guest_reserve(void *opaque, uint64_t bytes, uint64_t alignment, void **va)
{
    (void)opaque;
    return (*va = map_anywhere(bytes, alignment)) ? 0 : -ENOMEM;
}
static int guest_map(void *opaque, void *va, uint64_t physical, uint64_t bytes)
{
    (void)opaque;
    return mmap(va, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, mem, (off_t)physical) == va ? 0 : -ENOMEM;
}
static int guest_unmap(void *opaque, void *va, uint64_t bytes, bool keep)
{
    (void)opaque;
    if (!keep) return munmap(va, (size_t)bytes) ? -EIO : 0;
    return mmap(va, (size_t)bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == va ? 0 : -EIO;
}
static int guest_room(void *opaque, uint64_t bytes) { (void)opaque; (void)bytes; return 1; }

/* ---- pages vrend reads and writes in place (session_ps5_rammap.c) ---- */
struct window { void *va; size_t bytes; };
static atomic_uint windows;
static int runs_attach(void *opaque, const struct ps5wl_gpud_rammap_run *runs, unsigned n, void **addresses, void **token)
{
    (void)opaque;
    uint64_t bytes = 0;
    for (unsigned i = 0; i < n; i++) bytes += runs[i].length;
    struct window *w = malloc(sizeof(*w));
    if (!w || !(w->va = map_anywhere(bytes, 4096))) {
        free(w);
        return -ENOMEM;
    }
    w->bytes = (size_t)bytes;
    char *at = w->va;
    for (unsigned i = 0; i < n; i++) {
        if (guest_map(NULL, at, runs[i].offset, runs[i].length)) {
            munmap(w->va, w->bytes);
            free(w);
            return -ENOMEM;
        }
        addresses[i] = at;
        at += runs[i].length;
    }
    atomic_fetch_add(&windows, 1);
    *token = w;
    return 0;
}
static int runs_detach(void *opaque, void *token)
{
    (void)opaque;
    struct window *w = token;
    if (munmap(w->va, w->bytes)) return -EIO;
    free(w);
    atomic_fetch_sub(&windows, 1);
    return 0;
}
/* The barrier HALT waits on lives in the core's PS5 half; this core frees its pages without asking. */
static int runs_query(void *opaque, unsigned *state) { (void)opaque; *state = 1u; return 0; }
static int runs_answer(void *opaque) { (void)opaque; return 0; }
static unsigned runs_live(void *opaque) { (void)opaque; return atomic_load(&windows); }
static void runs_forget(void *opaque, void *token) { (void)runs_detach(opaque, token); }
static void runs_released(void *opaque) { (void)opaque; }

int ps5wl_host_heap_guest_begin(void);          /* the process heap goes on in the guest's pages (alloc_site.c) */
static int bed_attach(void *ctx) { (void)ctx; return 0; }
static int bed_boot(void *ctx)
{
    (void)ctx;
    static const struct ps5wl_gpud_guest_ops guest = {.reserve = guest_reserve, .map = guest_map, .unmap = guest_unmap, .room = guest_room};
    static const struct ps5wl_gpud_rammap_ops runs = {.attach = runs_attach, .detach = runs_detach, .query = runs_query, .done = runs_answer,
                                                      .fail = runs_answer, .live = runs_live, .forget = runs_forget, .released = runs_released};
    mem = open("/dev/mem", O_RDWR | O_CLOEXEC);
    if (mem < 0) return -errno;
    int rc = ps5wl_gpud_guest_enable(&guest, NULL);
    if (!rc) rc = ps5wl_host_heap_guest_begin();
    if (!rc) rc = ps5wl_gpud_rammap_enable(&runs, NULL, UINT64_C(1) << 40);     /* physical addresses, not offsets into the guest's memory */
    wlr_log(rc ? WLR_ERROR : WLR_INFO, "bed: guest pages for gpud rc=%d", rc);
    const char *ready = getenv("BED_READY");
    if (!rc && ready) close(open(ready, O_WRONLY | O_CREAT, 0600));
    return rc;
}
static int bed_guest_state(void *ctx)
{
    (void)ctx;
    const char *halted = getenv("BED_HALTED");
    return halted && !access(halted, F_OK) ? PS5WL_GUEST_STOPPED : PS5WL_GUEST_RUNNING;
}
static int bed_halt(void *ctx, unsigned timeout_ms) { (void)timeout_ms; return bed_guest_state(ctx) == PS5WL_GUEST_STOPPED ? 0 : -EBUSY; }
static int bed_detach(void *ctx) { (void)ctx; return 0; }

const struct ps5wl_session_ops *ps5wl_session_ops_default(void)
{
    static const struct ps5wl_session_ops ops = {.name = "test bed", .attach = bed_attach, .boot = bed_boot, .guest_state = bed_guest_state,
                                                 .halt = bed_halt, .detach = bed_detach};
    return &ops;
}

/* The first thing the fatal handler (safety.c) does is to write this line. */
void __real_ps5log_emergency_write(const char *text, size_t bytes);
void __wrap_ps5log_emergency_write(const char *text, size_t bytes);
void __wrap_ps5log_emergency_write(const char *text, size_t bytes)
{
    static const char fatal[] = "ps5wl FATAL signal=";
    __real_ps5log_emergency_write(text, bytes);
    if (bytes < sizeof(fatal) || memcmp(text, fatal, sizeof(fatal) - 1)) return;
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, SIGABRT);
    signal(SIGABRT, SIG_DFL);
    pthread_sigmask(SIG_UNBLOCK, &one, NULL);
    pthread_kill(pthread_self(), SIGABRT);
}

#if BED_OLD_CENSUS
void ps5wl_mmap_census_add(void *address, size_t size, void *pc);
void ps5wl_mmap_census_add(void *address, size_t size, void *pc) { (void)address; (void)size; (void)pc; }
void ps5wl_mmap_census_remove(void *address, size_t size);
void ps5wl_mmap_census_remove(void *address, size_t size) { (void)address; (void)size; }
void ps5wl_heap_account_text(void (*emit)(void *, const char *), void *opaque, unsigned what);
void ps5wl_heap_account_text(void (*emit)(void *, const char *), void *opaque, unsigned what) { (void)emit; (void)opaque; (void)what; }
#endif

int ps5wl_boot_errno;
char ps5wl_boot_error[512];
int ps5wl_session_virgl_enabled(void);
int ps5wl_session_virgl_enabled(void) { return 1; }
int ps5wl_core_ctl(unsigned op, void *args);
void ps5wl_kernel_copy_sync_enable(void);
void ps5wl_kernel_copy_sync_enable(void) {}
int ps5wl_core_ctl(unsigned op, void *args) { (void)op; (void)args; return -ENOSYS; }
bool ps5wl_session_log_ready(void) { return false; }
void ps5wl_session_core_hb_direct(void) {}
void ps5wl_session_log_booted(void) {}
void ps5wl_session_log_poll(void) {}
int ps5wl_session_diag_start(struct wl_event_loop *loop) { (void)loop; return 0; }
void ps5wl_session_diag_request(void) {}
void ps5wl_session_final_log_drain(void) {}
int ps5wl_session_diag_stop(void) { return 0; }
void ps5wl_session_diag_cleanup(void) {}
void ps5wl_session_pre_halt_capture(void) {}
void ps5wl_session_deep_request(unsigned cls, const char *reason) { (void)cls; (void)reason; }
int ps5wl_session_halt_boot_once(void) { return 0; }

/* As session_ps5.c fills the core's requests. */
static int bridge(struct lkl_ctl_bridge_args *args)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static int fd = -1;
    struct bed_bridge call = {.args = *args};
    call.args.size = sizeof(call.args);
    pthread_mutex_lock(&lock);
    if (fd < 0) {
        struct sockaddr_un at = {.sun_family = AF_UNIX};
        strlcpy(at.sun_path, getenv("BED_BRIDGE") ? getenv("BED_BRIDGE") : "", sizeof(at.sun_path));
        fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (connect(fd, (struct sockaddr *)&at, sizeof(at))) { close(fd); fd = -1; }
    }
    const bool answered = fd >= 0 && send(fd, &call, sizeof(call), MSG_NOSIGNAL) == sizeof(call) && recv(fd, &call, sizeof(call), 0) == sizeof(call);
    pthread_mutex_unlock(&lock);
    if (!answered) return -ENXIO;
    *args = call.args;
    return call.rc;
}
int ps5wl_session_post_input(unsigned kind, const struct ps5wl_pad_event *events, unsigned count)
{
    struct lkl_ctl_bridge_args args = {.action = LKL_BRIDGE_A_INPUT, .input_kind = kind, .input_n = count};
    if (!count || count > LKL_INPUT_BATCH_MAX) return -EINVAL;
    for (unsigned i = 0; i < count; i++) args.input[i] = (struct lkl_input_event){events[i].type, events[i].code, events[i].value};
    return bridge(&args);
}
int ps5wl_session_pad_present(unsigned slot, bool connected, const char *name)
{
    struct lkl_ctl_bridge_args args = {.action = LKL_BRIDGE_A_PAD_PRESENT, .input_kind = lkl_input_gamepad_kind(slot), .input_n = connected};
    if (connected && name) strlcpy(args.pad_name, name, sizeof(args.pad_name));
    return bridge(&args);
}
int ps5wl_session_pad_rumble(struct ps5wl_pad_rumble *rumble)
{
    struct lkl_ctl_bridge_args args = {.action = LKL_BRIDGE_A_PAD_RUMBLE};
    const int rc = bridge(&args);
    for (unsigned i = 0; !rc && i < LKL_INPUT_GAMEPADS; i++) rumble[i] = (struct ps5wl_pad_rumble){args.rumble[i].strong, args.rumble[i].weak};
    return rc;
}
int ps5wl_session_storage(bool freeze, unsigned timeout_ms) { (void)freeze; (void)timeout_ms; return 0; }
int ps5wl_session_pad_ds4_rumble(unsigned slot, uint64_t addr, uint8_t strong, uint8_t weak) { (void)slot; (void)addr; (void)strong; (void)weak; return 0; }
int ps5wl_session_script_submit(const char *data, size_t len) { (void)data; (void)len; return -ENOSYS; }
void ps5wl_session_trace_request(void) {}

/* The compositor's sound output is not part of this check. */
int ps5wl_audio_start(void);
void ps5wl_audio_stop(void);
int ps5wl_audio_start(void) { return 0; }
void ps5wl_audio_stop(void) {}
