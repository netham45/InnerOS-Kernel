/*
 * core_snd_host.c - user-space test of the virtio-snd device (core/dev/dev_snd.c, dev_snd_pa.c on the dev_virtio.c transport) with the real core/host layer, against mocked FreeBSD imports:
 *   - a guest virtio-mmio driver (negotiation, four queues in LKL RAM, descriptor chains of any shape, used-ring completion, eventq buffers);
 *   - an in-process fake PulseAudio SERVER on a real AF_UNIX socket (one thread per connection, native protocol 35 subset with an independent tagstruct parser, a simulated sink with
 *     flow control, UNDERFLOW and DRAIN acknowledgement), which records every command and every memblock byte and can misbehave in every way the tests need;
 *   - the FreeBSD imports (kern_socket/connectat/sendit/soreceive, fget/finstall/fdrop, the kq_op thunk contract) over real descriptors and poll(2).
 * Covers the contracts of core/dev/dev_snd.h: every request type and state transition, hostile descriptors and chain shapes, flow control with exact credit accounting, bit-exact PCM at the
 * server, pacing, XRUN events, server death at every protocol step and mid-stream, reconnect, hung / slow-dripping / garbage servers (fuzz), teardown while streaming, concurrency, add
 * failures, and that every descriptor/thread/allocation returns to the baseline.
 * Build/run: python3 tests/core_snd_host.py [--repeat N] [--tsan] [--only NAME]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_dev.h"
#include "dev_snd.h"                               /* u8..u64 (the lkl typedefs), the PA client's entry points for the parser test */

static int g_checks, g_fail;
#define CHECK(cond) do { __atomic_add_fetch(&g_checks, 1, __ATOMIC_RELAXED); if (!(cond)) { __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED); \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
static int wait_for(int (*pred)(void), int timeout_ms)
{
    int i;

    for (i = 0; i < timeout_ms; i++) {
        if (pred())
            return 1;
        usleep(1000);
    }
    return pred();
}

static int g_fuzz_mult = 1;                        /* LKL_SND_FUZZ=N: N times the iterations of the fuzz tests */
static u32 g_rng = 0x2545f491u;
static u32 rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

#include "core_host_mock.h"

/* No network card here: lkl_dev_fini() ends it. */
void dev_net_fini(void) { }

#include "core_snd_host_kernel.inc"
#include "core_snd_host_server.inc"
#include "core_snd_host_driver.inc"
#include "core_snd_host_tests.inc"
#include "core_snd_host_fuzz.inc"
#include "core_snd_host_heard.inc"
#include "core_snd_host_input.inc"
#include "core_snd_host_rawhid.inc"

/* ============================================================================================================================================================
 * Part 6: main
 * ============================================================================================================================================================ */

static void *exit_probe(void *unused) { (void)unused; pthread_exit(NULL); }

static int g_ran;

static void run(const char *name, void (*fn)(void))
{
    long long t0 = now_ns();
    int f0 = __atomic_load_n(&g_fail, __ATOMIC_RELAXED);

    g_ran++;
    g_lat_default = 0;
    fn();
    fprintf(stderr, "[%s] %s %.2fs\n", __atomic_load_n(&g_fail, __ATOMIC_RELAXED) == f0 ? " ok " : "FAIL", name, (double)(now_ns() - t0) / 1e9);
}

#define RUN(f) run(#f, f)
#define TEST(name, f) do { if (only == NULL || strcmp(only, name) == 0) RUN(f); } while (0)

static void *m_cap_rights_init(int v, void *r, ...) { (void)v; return r; }

int main(int argc, char **argv)
{
    struct lkl_host_cfg cfg = { 0, 0, 0 };
    struct rlimit rl;
    char tmpl[] = "/tmp/lklsndXXXXXX";
    const char *only = argc > 1 ? argv[1] : NULL;
    int fds0;

    setup_mock();
    if (getenv("LKL_SND_FUZZ") != NULL && atoi(getenv("LKL_SND_FUZZ")) > 0)
        g_fuzz_mult = atoi(getenv("LKL_SND_FUZZ"));
    if (getenv("LKL_SND_SEED") != NULL)
        g_rng = (u32)strtoul(getenv("LKL_SND_SEED"), NULL, 0) | 1u;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max > 16384 ? 16384 : rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
    signal(SIGPIPE, SIG_IGN);
    {   /* glibc's pthread_exit dlopens libgcc_s on first use: a transient descriptor in whichever thread exits first, not a leak */
        pthread_t t;

        pthread_create(&t, NULL, exit_probe, NULL);
        pthread_join(t, NULL);
    }
    kabi.version = LKL_KABI_VERSION;
    kabi.size = sizeof(kabi);
    kabi.thread_td_retval = offsetof(struct mock_td, retval);
    kabi.file_f_data = 0;
    kabi.uio_uio_iov = offsetof(struct muio, iov); kabi.uio_uio_iovcnt = offsetof(struct muio, iovcnt);
    kabi.uio_uio_offset = offsetof(struct muio, offset); kabi.uio_uio_resid = offsetof(struct muio, resid);
    kabi.uio_uio_segflg = offsetof(struct muio, segflg); kabi.uio_uio_rw = offsetof(struct muio, rw);
    kabi.uio_uio_td = offsetof(struct muio, td);
    kabi.sizeof_uio = sizeof(struct muio); kabi.sizeof_msghdr = 48; kabi.sizeof_iovec = 16;
    kabi.k_UIO_SYSSPACE = 1;
    dev_test_curthread = mock_curthread;
    if (mkdtemp(tmpl) == NULL)
        return 2;
    snprintf(g_dir, sizeof(g_dir), "%s", tmpl);
    g_dirfd = open(g_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(g_dirfd >= 0);
    g_exp = malloc(TXARENA_BYTES);

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    ki2 = ki;                                          /* what the device sees: the host layer keeps the mock page table */
    ki2.kern_socket = (void *)m_kern_socket; ki2.kern_close = (void *)m_kern_close; ki2.kern_connectat = (void *)m_kern_connectat;
    ki2.kern_sendit = (void *)m_kern_sendit; ki2.soreceive = (void *)m_soreceive;
    ki2.kern_setsockopt = (void *)m_kern_setsockopt; ki2.fget = (void *)m_fget; ki2.fdrop = (void *)m_fdrop; ki2.finstall = (void *)m_finstall;
    ki2.cap_rights_init_ = (void *)m_cap_rights_init;
    ki2.kq_op = (void *)m_kq_op;
    ki2.nanouptime = (void *)m_nanouptime;                  /* the device's (scalable) clock; the host layer keeps the real one */
    g_clk_base_real = now_ns();
    lkl_core_imports = ki2;
    lkl_core_kabi = kabi;
    kabi2 = kabi;
    real_mem_alloc = lkl_core_host_ops.mem_alloc; real_mem_free = lkl_core_host_ops.mem_free;
    real_mutex_alloc = lkl_core_host_ops.mutex_alloc; real_mutex_free = lkl_core_host_ops.mutex_free;
    lkl_core_host_ops.mem_alloc = w_mem_alloc; lkl_core_host_ops.mem_free = w_mem_free;
    lkl_core_host_ops.mutex_alloc = w_mutex_alloc; lkl_core_host_ops.mutex_free = w_mutex_free;
    lkl_core_host_ops.shmem_init(RAM_BYTES);
    g_ram = lkl_core_host_ops.shmem_mmap((void *)0x50000000, 0, RAM_BYTES, LKL_PROT_READ | LKL_PROT_WRITE);
    CHECK(g_ram != NULL && lkl_host_ram_base() == (unsigned long)g_ram && lkl_host_ram_size() == RAM_BYTES);
    {   /* warm-up cycles: the host layer allocates its per-thread records and wait buckets lazily and keeps them pooled; run every kind of thread/event once so the
         * baseline is the steady state (a real leak keeps growing over the repeated cycles of the tests themselves) */
        int w;

        for (w = 0; w < 3; w++) {
            struct scfg warm = { 3000, 0, 1 };
            struct sreq q;
            u32 s, lat;

            srv_reset();
            CHECK(snd_up(&warm) == 0);
            CHECK(up_running());
            q = tx_post(4096);
            CHECK(tx_wait(&q, &s, &lat, 3000) == 0);
            (void)ev_post();
            CHECK(c_stop() == VS_OK && c_release() == VS_OK);
            sleep_ms(20);
            srv_kill_all();
            sleep_ms(20);
            snd_down();
            srv_stop();
            srv_kill_all();
        }
    }
    g_baseline_mock = MOCK_LIVE();
    g_baseline_fds = fd_count();
    fds0 = g_baseline_fds;

    TEST("identity", test_identity);
    TEST("info", test_info);
    TEST("params", test_params);
    TEST("state_machine", test_state_machine);
    TEST("stream_basic", test_stream_basic);
    TEST("stream_recovery", test_stream_recovery);
    TEST("xrun_pending", test_xrun_pending);
    TEST("hold_states", test_hold_states);
    TEST("flow_exact", test_flow_exact);
    TEST("pacing", test_pacing);
    TEST("drain", test_drain);
    TEST("events", test_events);
    TEST("lost", test_lost);
    TEST("reconnect", test_reconnect);
    TEST("hang", test_hang);
    TEST("slow_open", test_slow_open);
    TEST("no_progress", test_no_progress);
    TEST("garbage", test_garbage);
    TEST("notifications", test_notifications);
    TEST("server_variants", test_server_variants);
    TEST("fuzz_requests", test_fuzz_requests);
    TEST("chain_shapes", test_chain_shapes);
    TEST("hostile_tx", test_hostile_tx);
    TEST("rx_queue", test_rx_queue);
    TEST("fuzz_server", test_fuzz_server);
    TEST("fuzz_parser", test_fuzz_parser);
    TEST("teardown", test_teardown);
    TEST("concurrent", test_concurrent);
    TEST("leak_growth", test_leak_growth);
    TEST("add_failures", test_add_failures);
#ifdef LKL_SND_TRACE
    TEST("trace", test_trace);
#endif
    TEST("ahead_cap", test_ahead_cap);
    TEST("pw_timed", test_pw_timed);
    TEST("pw_aplay", test_pw_aplay);
    TEST("pw_late", test_pw_late);
    TEST("pw_sizes", test_pw_sizes);
    TEST("heard_end", test_heard_end);
    TEST("heard_load", test_heard_load);
    TEST("heard_runs", test_heard_runs);
    TEST("heard_pause", test_heard_pause);
    TEST("prepared_no_leak", test_prepared_no_leak);
    TEST("pw_drain", test_pw_drain);
    TEST("pw_peer_tail", test_pw_peer_tail);
    TEST("alsa_model", test_alsa_model);
    TEST("dead", test_dead);
    TEST("stats", test_stats);
    TEST("input_config", test_input_config);
    TEST("input_events", test_input_events);
    TEST("input_gamepads", test_input_gamepads);
#if LKL_TARGET_GPU_CTX_TRACE
    TEST("input_window", test_input_window);
#endif
    TEST("input_order", test_input_order);
    TEST("input_overflow", test_input_overflow);
    TEST("input_reset", test_input_reset);
    TEST("input_add", test_input_add);
    TEST("rawhid_args", test_rawhid_args);
    TEST("rawhid_plug_input", test_rawhid_plug_input);
    TEST("rawhid_output", test_rawhid_output);
    TEST("rawhid_overflow", test_rawhid_overflow);
    TEST("rawhid_unplug_replug", test_rawhid_unplug_replug);
    TEST("rawhid_four", test_rawhid_four);
    TEST("rawhid_reset_halt", test_rawhid_reset_halt);
    TEST("rawhid_concurrent", test_rawhid_concurrent);
    if (only != NULL && strcmp(only, "real_pulse") == 0)                                  /* manual: needs a real PulseAudio daemon (see the test) */
        RUN(test_real_pulse);
    if (only != NULL && strcmp(only, "real_pulse_pw") == 0)
        RUN(test_real_pulse_pw);
    if (only != NULL && strcmp(only, "real_pulse_events") == 0)
        RUN(test_real_pulse_events);
    /* END_OF_TESTS */
    if (g_ran == 0) {
        fprintf(stderr, "no test is called %s\n", only);
        return 2;
    }

    CHECK(fd_count() == fds0);
    free(g_exp);
    lkl_host_mem_release();
    close(g_dirfd);
    CHECK(lkl_host_fini() == 0);
    CHECK(MOCK_LIVE() == 0);
    rmdir(g_dir);
    {
        char sub[100];

        snprintf(sub, sizeof(sub), "%s/pulse", g_dir);
        rmdir(sub);
        rmdir(g_dir);
    }
    printf("{\"test\":\"core_snd_host\",\"checks\":%d,\"failures\":%d,\"leak_checks\":%d}\n", g_checks, g_fail, g_leak_checks);
    return g_fail == 0 ? 0 : 1;
}
