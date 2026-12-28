/*
 * core_gpu_host.c - user-space test of the virtio-gpu device (core/dev/dev_gpu.c, dev_gpu_vtest.c on the dev_virtio.c transport) with the window code
 * (core/bridge/window.c) and the real core/host layer, against mocked FreeBSD imports:
 *   - a guest virtio-mmio driver (negotiation, two queues in LKL RAM, descriptor chains of any shape, used-ring completion);
 *   - an in-process mock vtest-4 SERVER on a real AF_UNIX socket (one thread per connection, SCM_RIGHTS descriptors, memfd blobs, pipe doorbells), which records
 *     every command and can misbehave in every way the tests need (die, hang, lie, send the wrong descriptor);
 *   - the FreeBSD imports (kern_socket/connectat/sendit/soreceive, fget/finstall/fdrop, shm_*, the kq_op thunk contract) over real descriptors and poll(2).
 * The GPU is a modern virtio-PCI function (core/dev/dev_vpci.c): the guest side probes it through lkl_dev_pci_ops like arch/lkl/drivers/pci.c does and
 * drives BAR0; core_gpu_host_pci.inc tests the transport itself (config space, BAR sizing, capabilities, ISR, notify, reset, hostile accesses).
 * Covers the contracts of core/dev/dev_gpu.h: capset cache and compare, context create/destroy/quota, SUBMIT_3D bytes, fences (ordering across rings, several
 * outstanding, partial completion), doorbell and socket EOF -> LOST, server loss in every phase, reconnect, blobs (create/map/unmap/unref, byte accounting, window
 * resolution), malformed requests and replies, teardown with live state, and that every descriptor/mapping/allocation returns to the baseline.
 * Build/run: python3 tests/core_gpu_host.py [--repeat N] [--tsan | --asan] [--only ctx_destroy_clean|ctx_destroy_burst].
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
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_dev.h"
#include "window.h"
#include "dev_gpu.h"
_Static_assert(GPU_CTX_TABLE % 64u == 0, "resource importer bitmap covers every GPU context slot");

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

#include "core_host_mock.h"

/* Advance only the device clock, not the fixture waits or renderer. */
static long long gpu_test_clock_offset_s;
static void gpu_test_nanouptime(void *ts)
{
    mock_nanouptime(ts);
    ((long long *)ts)[0] += __atomic_load_n(&gpu_test_clock_offset_s, __ATOMIC_RELAXED);
}

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

/* No network card here: lkl_dev_fini() ends it. */
void dev_net_fini(void) { }

#include "core_gpu_host_kernel.inc"
#include "core_gpu_host_server.inc"
#include "core_gpu_host_driver.inc"
#if LKL_TARGET_RAM_DONATION
#include "pgown.h"
#include "core_gpu_host_donation.inc"
#endif
#include "core_gpu_host_tests.inc"
#include "core_gpu_host_scanout.inc"
#include "core_gpu_host_wl.inc"
#include "core_gpu_host_virgl_tests.inc"
#include "core_gpu_host_guest_tests.inc"
#include "core_gpu_host_pci.inc"
#include "core_gpu_host_pipe.inc"
#include "core_gpu_host_pipe2.inc"

/* ============================================================================================================================================================
 * Part 5: main
 * ============================================================================================================================================================ */

static void *exit_probe(void *unused) { (void)unused; pthread_exit(NULL); }

static int g_ran;

static void run(const char *name, void (*fn)(void))
{
    long long t0 = now_ns();
    int f0 = __atomic_load_n(&g_fail, __ATOMIC_RELAXED);

    g_ran++;
    fn();
    __atomic_store_n(&gpu_staging, LKL_GPU_STAGING, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_zc_present, LKL_GPU_ZC_PRESENT, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_virgl_gate_ms, GPU_VIRGL_GATE_MS, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gpu_zc_cache_max, 8u, __ATOMIC_SEQ_CST);
    fprintf(stderr, "[%s] %s %.2fs\n", __atomic_load_n(&g_fail, __ATOMIC_RELAXED) == f0 ? " ok " : "FAIL", name, (double)(now_ns() - t0) / 1e9);
}

#define RUN(f) run(#f, f)

static void *m_cap_rights_init(int v, void *r, ...) { (void)v; return r; }

int main(int argc, char **argv)
{
    struct lkl_host_cfg cfg = { 0, 0, 0 };
    struct rlimit rl;
    char tmpl[] = "/tmp/lklgpuXXXXXX";
    const char *only = argc > 1 ? argv[1] : NULL;
    int fds0;

    setup_mock();
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max > 40000 ? 40000 : rl.rlim_max;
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
    kabi.mbuf_m_next = offsetof(struct mmbuf, next); kabi.mbuf_m_data = offsetof(struct mmbuf, data); kabi.mbuf_m_len = offsetof(struct mmbuf, len);
    kabi.sizeof_uio = sizeof(struct muio); kabi.sizeof_msghdr = 48; kabi.sizeof_iovec = 16;
    kabi.k_UIO_SYSSPACE = 1;
    dev_test_curthread = mock_curthread;
    if (mkdtemp(tmpl) == NULL)
        return 2;
    snprintf(g_dir, sizeof(g_dir), "%s", tmpl);
    g_dirfd = open(g_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(g_dirfd >= 0);

    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    ki2 = ki;                                          /* what the device and the window see: the host layer keeps the mock page table */
    ki2.nanouptime = gpu_test_nanouptime;
    ki2.kern_socket = (void *)m_kern_socket; ki2.kern_close = (void *)m_kern_close; ki2.kern_shutdown = (void *)m_kern_shutdown; ki2.kern_connectat = (void *)m_kern_connectat;
    ki2.kern_sendit = (void *)m_kern_sendit; ki2.soreceive = (void *)m_soreceive; ki2.m_freem = (void *)m_m_freem; ki2.m_get2 = (void *)m_m_get2;
    ki2.kern_setsockopt = (void *)m_kern_setsockopt; ki2.fget = (void *)m_fget; ki2.fdrop = (void *)m_fdrop; ki2.finstall = (void *)m_finstall;
    ki2.kern_getsockopt = (void *)m_kern_getsockopt;
    ki2.cap_rights_init_ = (void *)m_cap_rights_init;
    ki2.shm_map = (void *)m_shm_map; ki2.shm_unmap = (void *)m_shm_unmap; ki2.pmap_kextract = (void *)m_kextract;
    ki2.shm_file_info = (void *)m_shm_file_info; ki2.PHYS_TO_VM_PAGE = (void *)m_p2vp;
    ki2.kq_op = (void *)m_kq_op;
    ki2.m_get2 = (void *)m_m_get2; ki2.shm_create = (void *)m_shm_create; ki2.kern_ftruncate = (void *)m_kern_ftruncate;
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
    CHECK((lkl_host_ram_base() & ((8ul << 20) - 1)) == 0);       /* the guest's RAM starts 8 MiB aligned on every target: its 16 KiB / 2 MiB GPU pieces are aligned offsets of it */
    CHECK(lkl_win_init() == 0);
    {   /* warm-up cycles: the host layer allocates its per-thread records and wait buckets lazily and keeps them pooled; run every kind of thread/event once so the
         * baseline is the steady state (a real leak keeps growing over the repeated cycles of the tests themselves) */
        int w;

        for (w = 0; w < 3; w++) {
            struct gcfg warm = { 4, 0, 3000, 0, 1, 0, 0, 0, 0 };
            struct vreq q;

            srv_set_cap(0);
            __atomic_store_n(&S.timelines, 64, __ATOMIC_SEQ_CST);
            CHECK(gpu_up(&warm) == 0);
            CHECK(c_ctx_create(1, 4) == VR_OK);
            CHECK(c_blob(1, 1, 2, 3, 1, 4096, 0) == VR_OK);
            {
                u8 b[16] = { 0 };

                q = c_submit_post(1, 0, VF_FENCE | VF_RING, 1, b, 16, 16, 1);
                CHECK(q.head >= 0);
            }
            sleep_ms(20);
            srv_kill_all();
            sleep_ms(20);
            gpu_down();
            srv_stop();
            srv_kill_all();
            srv_release_keepalive();
        }
    }
    g_baseline_mock = MOCK_LIVE();
    g_baseline_fds = fd_count();
    fds0 = g_baseline_fds;

    srv_set_cap(0);
    if (only == NULL || strcmp(only, "identity") == 0) RUN(test_identity);
    if (only == NULL || strcmp(only, "capset") == 0) RUN(test_capset);
    if (only == NULL || strcmp(only, "capset_boot") == 0) RUN(test_capset_boot);
    if (only == NULL || strcmp(only, "guest_capset_after_limits") == 0) RUN(test_guest_capset_after_limits);
    if (only == NULL || strcmp(only, "contexts") == 0) RUN(test_contexts);
    if (only == NULL || strcmp(only, "context_program") == 0) RUN(test_context_program);
    if (only == NULL || strcmp(only, "import_pending") == 0) RUN(test_import_pending);
    if (only == NULL || strcmp(only, "worker_never_waits") == 0) RUN(test_worker_never_waits);
    if (only == NULL || strcmp(only, "export_never_waits") == 0) RUN(test_export_never_waits);
    if (only == NULL || strcmp(only, "worker_never_waits_server") == 0) RUN(test_worker_never_waits_server);
    if (only == NULL || strcmp(only, "release_never_waits") == 0) RUN(test_release_never_waits);
    if (only == NULL || strcmp(only, "dumb_mirror_on_render") == 0) RUN(test_dumb_mirror_on_render);
    if (only == NULL || strcmp(only, "quota") == 0) RUN(test_quota);
    if (only == NULL || strcmp(only, "submit") == 0) RUN(test_submit);
    if (only == NULL || strcmp(only, "fences") == 0) RUN(test_fences);
    if (only == NULL || strcmp(only, "fence_bell_catch_up") == 0) RUN(test_fence_bell_catch_up);
    if (only == NULL || strcmp(only, "lost") == 0) RUN(test_lost);
    if (only == NULL || strcmp(only, "destroy_pending") == 0) RUN(test_destroy_pending);
    if (only == NULL || strcmp(only, "server_ends") == 0) RUN(test_server_ends);
    if (only == NULL || strcmp(only, "why") == 0) RUN(test_why);
    if (only == NULL || strcmp(only, "why_storm") == 0) RUN(test_why_storm);
    if (only == NULL || strcmp(only, "bell_data_eof") == 0) RUN(test_bell_data_eof);
    if (only == NULL || strcmp(only, "blobs") == 0) RUN(test_blobs);
    if (only == NULL || strcmp(only, "blob_budget") == 0) RUN(test_blob_budget);
    if (only == NULL || strcmp(only, "blob_budget_after_lost") == 0) RUN(test_blob_budget_after_lost);
    if (only == NULL || strcmp(only, "blob_report_id") == 0) RUN(test_blob_report_id);
    if (only == NULL || strcmp(only, "blob_isolation") == 0) RUN(test_blob_isolation);
    if (only == NULL || strcmp(only, "scanout_overtakes_renderer") == 0) RUN(test_scanout_overtakes_renderer);
    if (only == NULL || strcmp(only, "import") == 0) RUN(test_import);
    if (only == NULL || strcmp(only, "import_upper_slots") == 0) RUN(test_import_upper_slots);
    if (only == NULL || strcmp(only, "blob_export") == 0) RUN(test_blob_export);
    if (only == NULL || strcmp(only, "blob_server") == 0) RUN(test_blob_server);
    if (only == NULL || strcmp(only, "server_fails") == 0) RUN(test_server_fails);
    if (only == NULL || strcmp(only, "server_hang") == 0) RUN(test_server_hang);
    if (only == NULL || strcmp(only, "long_wait") == 0) RUN(test_long_wait);
    if (only == NULL || strcmp(only, "fixed_wait_checkpoints") == 0) RUN(test_fixed_wait_checkpoints);
    if (only == NULL || strcmp(only, "venus_blob_refusal") == 0) RUN(test_venus_blob_refusal);
    if (only == NULL || strcmp(only, "silent_loss") == 0) RUN(test_silent_loss);
    if (only == NULL || strcmp(only, "reconnect") == 0) RUN(test_reconnect);
    if (only == NULL || strcmp(only, "fuzz_requests") == 0) RUN(test_fuzz_requests);
    if (only == NULL || strcmp(only, "chain_shapes") == 0) RUN(test_chain_shapes);
    if (only == NULL || strcmp(only, "fuzz_server") == 0) RUN(test_fuzz_server);
    if (only == NULL || strcmp(only, "teardown") == 0) RUN(test_teardown);
    if (only == NULL || strcmp(only, "concurrent") == 0) RUN(test_concurrent);
    if (only == NULL || strcmp(only, "leak_growth") == 0) RUN(test_leak_growth);
    if (only == NULL || strcmp(only, "add_failures") == 0) RUN(test_add_failures);
    if (only == NULL || strcmp(only, "pci_config") == 0) RUN(test_pci_config);
    if (only == NULL || strcmp(only, "pci_virtio") == 0) RUN(test_pci_virtio);
    if (only == NULL || strcmp(only, "pci_region") == 0) RUN(test_pci_region);
    if (only == NULL || strcmp(only, "pci_hostile") == 0) RUN(test_pci_hostile);
    if (only == NULL || strcmp(only, "pci_lifecycle") == 0) RUN(test_pci_lifecycle);
    if (only == NULL || strcmp(only, "scanout") == 0) RUN(test_scanout);
    if (only == NULL || strcmp(only, "scanout_rect") == 0) RUN(test_scanout_rect);
    if (only == NULL || strcmp(only, "scanout_reject_capture") == 0) RUN(test_scanout_reject_capture);
    if (only == NULL || strcmp(only, "scanout_large_rect") == 0) RUN(test_scanout_large_rect);
    if (only == NULL || strcmp(only, "scanout_hotplug") == 0) RUN(test_scanout_hotplug);
    if (only == NULL || strcmp(only, "scanout_hostile") == 0) RUN(test_scanout_hostile);
    if (only == NULL || strcmp(only, "scanout_off") == 0) RUN(test_scanout_off);
    if (only == NULL || strcmp(only, "edid") == 0) RUN(test_edid);
    if (only == NULL || strcmp(only, "scanout_blob") == 0) RUN(test_scanout_blob);
    if (only == NULL || strcmp(only, "virgl_default_off") == 0) RUN(test_virgl_default_off);
    if (only == NULL || strcmp(only, "virgl_optional_probe_failure") == 0) RUN(test_virgl_optional_probe_failure);
    if (only == NULL || strcmp(only, "virgl_create_limits") == 0) RUN(test_virgl_create_limits);
    if (only == NULL || strcmp(only, "virgl_dual") == 0) RUN(test_virgl_dual);
    if (only == NULL || strcmp(only, "virgl_venus_import") == 0) RUN(test_virgl_venus_import);
    if (only == NULL || strcmp(only, "virgl_host3d_blob") == 0) RUN(test_virgl_host3d_blob);
    if (only == NULL || strcmp(only, "virgl_long_backing") == 0) RUN(test_virgl_long_backing);
    if (only == NULL || strcmp(only, "virgl_inplace_backing") == 0) RUN(test_virgl_inplace_backing);
    if (only == NULL || strcmp(only, "virgl_stream") == 0) RUN(test_virgl_stream);
    if (only == NULL || strcmp(only, "virgl_stage_chunk_limit") == 0) RUN(test_virgl_stage_chunk_limit);
    if (only == NULL || strcmp(only, "virgl_copy_transfer") == 0) RUN(test_virgl_copy_transfer);
    if (only == NULL || strcmp(only, "virgl_stage_async") == 0) RUN(test_virgl_stage_async);
    if (only == NULL || strcmp(only, "virgl_large_backing") == 0) RUN(test_virgl_large_backing);
    if (only == NULL || strcmp(only, "virgl_backing_server_oom") == 0) RUN(test_virgl_backing_server_oom);
    if (only == NULL || strcmp(only, "virgl_submit_status_legacy") == 0) RUN(test_virgl_submit_status_legacy);
    if (only == NULL || strcmp(only, "virgl_submit_status_wire") == 0) RUN(test_virgl_submit_status_wire);
    if (only == NULL || strcmp(only, "virgl_ctrlq_all_answered") == 0) RUN(test_virgl_ctrlq_all_answered);
    if (only == NULL || strcmp(only, "retirement_held_does_not_block_context") == 0) RUN(test_retirement_held_does_not_block_context);
    if (only == NULL || strcmp(only, "retirement_refused_ref_drop_answered") == 0) RUN(test_retirement_refused_ref_drop_answered);
    if (only == NULL || strcmp(only, "retirement_quarantined_unref_flood") == 0) RUN(test_retirement_quarantined_unref_flood);
    if (only == NULL || strcmp(only, "retirement_held_overflow_answered") == 0) RUN(test_retirement_held_overflow_answered);
    if (only == NULL || strcmp(only, "retirement_close_lost_answered") == 0) RUN(test_retirement_close_lost_answered);
    if (only == NULL || strcmp(only, "virgl_split_end_transfers_pad") == 0) RUN(test_virgl_split_end_transfers_pad);
    if (only == NULL || strcmp(only, "virgl_stream_status_abort") == 0) RUN(test_virgl_stream_status_abort);
    if (only == NULL || strcmp(only, "virgl_renderer_refusal") == 0) RUN(test_virgl_renderer_refusal);
    if (only == NULL || strcmp(only, "virgl_renderer_decline") == 0) RUN(test_virgl_renderer_decline);
    if (only == NULL || strcmp(only, "virgl_scanout_silent_frame") == 0) RUN(test_virgl_scanout_silent_frame);
    if (only == NULL || strcmp(only, "virgl_scanout_headless_rebind") == 0) RUN(test_virgl_scanout_headless_rebind);
    if (only == NULL || strcmp(only, "virgl_async_readback") == 0) RUN(test_virgl_async_readback);
    if (only == NULL || strcmp(only, "virgl_async_host_eof") == 0) RUN(test_virgl_async_host_eof);
    if (only == NULL || strcmp(only, "virgl_async_mirror_loss") == 0) RUN(test_virgl_async_mirror_loss);
    if (only == NULL || strcmp(only, "virgl_context_lifetime") == 0) RUN(test_virgl_context_lifetime);
    if (only == NULL || strcmp(only, "virgl_default_context_reuse") == 0) RUN(test_virgl_default_context_reuse);
    if (only == NULL || strcmp(only, "virgl_mirrored_dumb") == 0) RUN(test_virgl_mirrored_dumb);
    if (only == NULL || strcmp(only, "virgl_scanout_writer_formats") == 0) RUN(test_virgl_scanout_writer_formats);
    if (only == NULL || strcmp(only, "virgl_scanout_real_vectors") == 0) RUN(test_virgl_scanout_real_vectors);
    if (only == NULL || strcmp(only, "virgl_scanout_rb_persist") == 0) RUN(test_virgl_scanout_rb_persist);
#if LKL_GPU_BLOB_TRACE
    if (only == NULL || strcmp(only, "blob_trace") == 0) RUN(test_blob_trace);
#endif
#if LKL_GPU_REGION_STATS
    if (only == NULL || strcmp(only, "region_stats") == 0) RUN(test_region_stats);
#endif
    if (only == NULL || strcmp(only, "gpu_live_line") == 0) RUN(test_gpu_live_line);
#if LKL_TARGET_GPU_CTX_TRACE
    if (only == NULL || strcmp(only, "trace_budget_classes") == 0) RUN(test_trace_budget_classes);
#endif
#if LKL_GPU_SLOW_JOB
    if (only == NULL || strcmp(only, "slow_job") == 0) RUN(test_slow_job);
#endif
#if LKL_TARGET_GPU_CTX_TRACE
    if (only == NULL || strcmp(only, "ctx_cancel_labels") == 0) RUN(test_ctx_cancel_labels);
    if (only == NULL || strcmp(only, "vtest_stall_line") == 0) RUN(test_vtest_stall_line);
#endif
    if (only == NULL || strcmp(only, "async_status_overtake") == 0) RUN(test_async_status_overtake);
    if (only == NULL || strcmp(only, "async_status_share_order") == 0) RUN(test_async_status_share_order);
    if (only == NULL || strcmp(only, "async_status_peer_order") == 0) RUN(test_async_status_peer_order);
    if (only == NULL || strcmp(only, "async_status_venus_not_held") == 0) RUN(test_async_status_venus_not_held);
    if (only == NULL || strcmp(only, "unref_create_overtake") == 0) RUN(test_unref_create_overtake);
    if (only == NULL || strcmp(only, "inplace_stream_single_submit") == 0) RUN(test_inplace_stream_single_submit);
    if (only == NULL || strcmp(only, "unref_inplace_waits") == 0) RUN(test_unref_inplace_waits_for_server);
    if (only == NULL || strcmp(only, "retire_stage_timers") == 0) RUN(test_retire_stage_timers);
    if (only == NULL || strcmp(only, "retire_snapshot_later_submits") == 0) RUN(test_retire_snapshot_later_submits);
    if (only == NULL || strcmp(only, "retire_snapshot_unref_in_place") == 0) RUN(test_retire_snapshot_unref_in_place);
    if (only == NULL || strcmp(only, "retire_snapshot_many_while_submitting") == 0) RUN(test_retire_snapshot_many_while_submitting);
    if (only == NULL || strcmp(only, "retire_detach_list") == 0) RUN(test_retire_detach_list);
    if (only == NULL || strcmp(only, "retire_lists_rerun") == 0) RUN(test_retire_lists_rerun);
    if (only == NULL || strcmp(only, "unref_destroy_create_overtake") == 0) RUN(test_unref_destroy_create_overtake);
    if (only == NULL || strcmp(only, "retirement_independent") == 0) RUN(test_retirement_independent);
    if (only != NULL && strcmp(only, "ctx_destroy_burst") == 0) RUN(test_ctx_destroy_burst);
    if (only != NULL && strcmp(only, "ctx_destroy_clean") == 0) RUN(test_ctx_destroy_clean);
    if (only == NULL || strcmp(only, "retirement_fail_closed") == 0) RUN(test_retirement_fail_closed);
    if (only == NULL || strcmp(only, "resource_order_model") == 0) RUN(test_resource_order_model);
#if LKL_GPU_RES_TRACE
    if (only == NULL || strcmp(only, "res_trace_dump") == 0) RUN(test_res_trace_dump);
#endif
    if (only == NULL || strcmp(only, "scanout_inflight_writer") == 0) RUN(test_scanout_waits_for_inflight_writer);
    if (only == NULL || strcmp(only, "flush_parked_writers") == 0) RUN(test_flush_waits_for_parked_writers);
    if (only == NULL || strcmp(only, "flush_fence_own_timeline") == 0) RUN(test_flush_fence_own_timeline);
    if (only == NULL || strcmp(only, "settle_targeted") == 0) RUN(test_settle_targeted);
    if (only == NULL || strcmp(only, "put_get_cross_connection") == 0) RUN(test_put_get_cross_connection);
    if (only == NULL || strcmp(only, "cursor_lane") == 0) RUN(test_cursor_lane);
    if (only == NULL || strcmp(only, "coalesce") == 0) RUN(test_coalesce);
    if (only == NULL || strcmp(only, "attach_between_storage_chunks") == 0) RUN(test_attach_between_storage_chunks);
    if (only == NULL || strcmp(only, "virgl_backing_in_flight") == 0) RUN(test_virgl_backing_in_flight);
    if (only == NULL || strcmp(only, "fence_timelines") == 0) RUN(test_fence_timelines);
#if LKL_GPU_FENCE_TRACE
    if (only == NULL || strcmp(only, "fence_latency_histogram") == 0) RUN(test_fence_latency_histogram);
#endif
    if (only == NULL || strcmp(only, "fence_stress") == 0) RUN(test_fence_completion_stress);
    if (only == NULL || strcmp(only, "async_status_deferred_order") == 0) RUN(test_async_status_deferred_order);
    if (only == NULL || strcmp(only, "retirement_close_order") == 0) RUN(test_retirement_close_order);
    if (only == NULL || strcmp(only, "async_status_failures") == 0) RUN(test_async_status_failures);
    if (only == NULL || strcmp(only, "async_status_attach_order") == 0) RUN(test_async_status_attach_order);
    if (only == NULL || strcmp(only, "async_status_unref_order") == 0) RUN(test_async_status_unref_order);
    if (only == NULL || strcmp(only, "async_fixed_reactor") == 0) RUN(test_async_fixed_reactor);
    if (only == NULL || strcmp(only, "async_status_ctx_fifo") == 0) RUN(test_async_status_ctx_fifo);
    if (only == NULL || strcmp(only, "async_status_program_fuzz") == 0) RUN(test_async_status_program_fuzz);
    if (only == NULL || strcmp(only, "inplace_orphan_hold") == 0) RUN(test_inplace_orphan_hold);
    if (only == NULL || strcmp(only, "zc_present") == 0) RUN(test_zc_present);
    if (only == NULL || strcmp(only, "zc_cache") == 0) RUN(test_zc_cache);
    if (only == NULL || strcmp(only, "virgl_hold_unbacked_transfer") == 0) RUN(test_virgl_hold_unbacked_transfer);
    if (only == NULL || strcmp(only, "guest_pool") == 0) RUN(test_guest_pool);
    if (only == NULL || strcmp(only, "guest_param_required") == 0) RUN(test_guest_param_required);
    if (only == NULL || strcmp(only, "guest_venus_blob") == 0) RUN(test_guest_venus_blob);
    if (only == NULL || strcmp(only, "guest_blob_async") == 0) RUN(test_guest_blob_async);
    if (only == NULL || strcmp(only, "guest_mem_async") == 0) RUN(test_guest_mem_async);
#if LKL_TARGET_RAM_DONATION
    if (only == NULL || strcmp(only, "guest_donation") == 0) RUN(test_guest_donation);
#endif
    if (only == NULL || strcmp(only, "guest_storage_3d") == 0) RUN(test_guest_storage_3d);
    if (only == NULL || strcmp(only, "guest_storage_held") == 0) RUN(test_guest_storage_held);
    if (only == NULL || strcmp(only, "guest_storage_lost") == 0) RUN(test_guest_storage_lost);
    if (only == NULL || strcmp(only, "guest_storage_detach_busy") == 0) RUN(test_guest_storage_detach_busy);
    if (only == NULL || strcmp(only, "guest_blob_virgl_import") == 0) RUN(test_guest_blob_virgl_import);
    if (only == NULL || strcmp(only, "guest_blob_importer_goes_on") == 0) RUN(test_guest_blob_importer_goes_on);
    if (only == NULL || strcmp(only, "guest_blob_attach_order") == 0) RUN(test_guest_blob_attach_order);
    if (only == NULL || strcmp(only, "guest_teardown_late") == 0) RUN(test_guest_teardown_late);
    if (only == NULL || strcmp(only, "venus_order_model") == 0) RUN(test_venus_order_model);
    if (only == NULL || strcmp(only, "guest_ctx_closing") == 0) RUN(test_guest_ctx_closing);
    if (only == NULL || strcmp(only, "blob_tickets_order") == 0) RUN(test_blob_tickets_order);
    if (only == NULL || strcmp(only, "blob_tickets_refused") == 0) RUN(test_blob_tickets_refused);
    if (only == NULL || strcmp(only, "blob_tickets_time") == 0) RUN(test_blob_tickets_time);
    if (only == NULL || strcmp(only, "guest_free_idle_ring") == 0) RUN(test_guest_free_idle_ring);
    if (only == NULL || strcmp(only, "guest_unref_beside_create") == 0) RUN(test_guest_unref_beside_create);
    if (only == NULL || strcmp(only, "guest_blob_proof_burst") == 0) RUN(test_guest_blob_proof_burst);
    if (only == NULL || strcmp(only, "guest_blob_proof_beside_gl") == 0) RUN(test_guest_blob_proof_beside_gl);
    if (only == NULL || strcmp(only, "guest_server_killed") == 0) RUN(test_guest_server_killed);
    if (only == NULL || strcmp(only, "guest_donor_exiting") == 0) RUN(test_guest_donor_exiting);
    if (only == NULL || strcmp(only, "virgl_backing_none") == 0) RUN(test_virgl_backing_none);
    if (only == NULL || strcmp(only, "zc_dumb") == 0) RUN(test_zc_dumb);
    if (only == NULL || strcmp(only, "virgl_boot_gate") == 0) RUN(test_virgl_boot_gate);
    if (only == NULL || strcmp(only, "virgl_runs_refused_staging_fallback") == 0) RUN(test_virgl_runs_refused_staging_fallback);
    if (only == NULL || strcmp(only, "async_status_settle_and_teardown") == 0) RUN(test_async_status_settle_and_teardown);
    if (only == NULL || strcmp(only, "virgl_scanout_large_window") == 0) RUN(test_virgl_scanout_large_window);
    if (only == NULL || strcmp(only, "wl_basic") == 0) RUN(test_wl_basic);
    if (only == NULL || strcmp(only, "wl_zc") == 0) RUN(test_wl_zc);
    if (only == NULL || strcmp(only, "wl_zc_venus_blob") == 0) RUN(test_wl_zc_venus_blob);
    if (only == NULL || strcmp(only, "frame_stall_watch") == 0) RUN(test_frame_stall_watch);
    if (only == NULL || strcmp(only, "wl_zc_release_oom") == 0) RUN(test_wl_zc_release_oom);
    if (only == NULL || strcmp(only, "wl_abs") == 0) RUN(test_wl_abs_exact);
    if (only == NULL || strcmp(only, "wl_zc_cache") == 0) RUN(test_wl_zc_cache);
    if (only == NULL || strcmp(only, "wl_split") == 0) RUN(test_wl_split);
    if (only == NULL || strcmp(only, "wl_input") == 0) RUN(test_wl_input);
    if (only == NULL || strcmp(only, "wl_close_ping") == 0) RUN(test_wl_close_ping);
    if (only == NULL || strcmp(only, "wl_vptr") == 0) RUN(test_wl_vptr);
    if (only == NULL || strcmp(only, "wl_vptr_mode") == 0) RUN(test_wl_vptr_mode);
    if (only == NULL || strcmp(only, "wl_cursor_scale") == 0) RUN(test_wl_cursor_scale);
    if (only == NULL || strcmp(only, "wl_caps") == 0) RUN(test_wl_caps);
    if (only == NULL || strcmp(only, "wl_resize") == 0) RUN(test_wl_resize);
    if (only == NULL || strcmp(only, "wl_frame_timeout") == 0) RUN(test_wl_frame_timeout);
    if (only == NULL || strcmp(only, "wl_release_before_done") == 0) RUN(test_wl_release_before_done);
    if (only == NULL || strcmp(only, "wl_loss") == 0) RUN(test_wl_loss);
    if (only == NULL || strcmp(only, "wl_hostile") == 0) RUN(test_wl_hostile);
    if (only == NULL || strcmp(only, "wl_no_wm_base") == 0) RUN(test_wl_no_wm_base);
    if (only == NULL || strcmp(only, "wl_backoff") == 0) RUN(test_wl_backoff);
#if LKL_PDISP_TESTS
    if (only == NULL || strcmp(only, "pipe") == 0 || strcmp(only, "pipe_selftest") == 0) RUN(test_pipe_selftest);
    if (only == NULL || strcmp(only, "pipe") == 0 || strcmp(only, "pipe_dumb_mirror") == 0) RUN(test_pipe_dumb_mirror);
    if (only == NULL || strcmp(only, "pipe") == 0 || strcmp(only, "pipe_cursor_in_wait") == 0) RUN(test_pipe_cursor_in_wait);
    if (only != NULL && strcmp(only, "pipe_measure") == 0) RUN(test_pipe_measure);
#endif
    /* END_OF_TESTS */
    if (g_ran == 0) {
        fprintf(stderr, "no test is called %s\n", only);
        return 2;
    }

    CHECK(fd_count() == fds0);
    CHECK(lkl_win_fini() == 0);
    lkl_host_mem_release();
    close(g_dirfd);
    CHECK(lkl_host_fini() == 0);
    CHECK(MOCK_LIVE() == 0);
    rmdir(g_dir);
    printf("{\"test\":\"core_gpu_host\",\"checks\":%d,\"failures\":%d,\"leak_checks\":%d}\n", g_checks, g_fail, g_leak_checks);
    return g_fail == 0 ? 0 : 1;
}
