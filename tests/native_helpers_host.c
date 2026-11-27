/* Host-only test doubles for the kernel ctl syscall; all formatting, collector,
 * log-cursor, profiler and presenter code under test is the real implementation. */
#include "lkl_acct.h"
#include "lkl_kobs.h"
#include "lkl_profile.h"
#define LKL_PROFILE_STDIO_IMPLEMENTATION
#include "lkl_profile_stdio.h"
#include "display_presenter.h"
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int oversized_log, fail_log, perf_on = 1, grow_snapshot;
static unsigned perf_reads;

long syscall(long number, ...)
{
    assert(number == 987);
    va_list ap;
    va_start(ap, number);
    unsigned op = va_arg(ap, unsigned);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (op == LKL_CTL_LOG_READ) {
        struct lkl_ctl_log_read_args *a = arg;
        if (a->cursor == UINT64_MAX) {
            /* The ring head is 19.  Starting a fresh observer there must
             * neither replay pre-existing records nor count them as lost. */
            a->cursor = 19;
            a->out_len = a->out_lost_bytes = 0;
            return 0;
        }
        if (fail_log) { errno = EINTR; return -1; }
        assert(a->cursor == 0 || a->cursor == 19);
        memcpy(a->buf, "a\nb\n", 4);
        a->out_len = oversized_log ? a->buf_len + 1 : 4;
        a->out_lost_bytes = 7;
        a->cursor = 19;
        return 0;
    }
    assert(op == LKL_CTL_SNAPSHOT);
    struct lkl_ctl_snapshot_args *a = arg;
    if (grow_snapshot && a->buf_len < 70000) {
        a->out_len = 70000;
        return 0;
    }
    memset(a->buf, 0, a->buf_len);
    switch (a->kind) {
    case LKL_SNAP_BUILD: {
        struct lkl_snap_build *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = LKL_SNAP_BUILD_VERSION;
        s->build_id[0] = 0x1234;
        break;
    }
    case LKL_SNAP_CORE: {
        struct lkl_snap_core *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = 1;
        s->vec_syscalls = 101; s->proc_live = 1;
        s->boot_flags = LKL_BOOT_F_TRACE | LKL_BOOT_F_FASTCALL;
        s->fast_enabled = 1;
        s->sched_stale_new = 9; s->sched_stale_new_pid = 4242;
        s->host_nkthread = 7; s->host_nparked = 2;
        s->host_nwaiters = 3; s->host_entries_open = 4;
        break;
    }
    case LKL_SNAP_TASKS: {
        struct lkl_snap_tasks *s = a->buf;
        s->size = sizeof(*s) + sizeof(*s->entries); s->version = 2; s->entry_size = sizeof(*s->entries);
        s->count = s->total = 1;
        s->entries[0].linux_pid = 31; s->entries[0].linux_tid = 32;
        s->entries[0].bsd_pid = 41; s->entries[0].bsd_tid = 42;
        s->entries[0].utime_ns = 1234567; s->entries[0].stime_ns = 7654321;
        memcpy(s->entries[0].comm, "a\"b\\c\n", 7);
        a->out_len = sizeof(*s) + sizeof(*s->entries);
        break;
    }
    case LKL_SNAP_CPU_ACCT: {
        struct lkl_snap_cpu_acct *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = LKL_SNAP_CPU_ACCT_VERSION;
        s->gets = 503; s->waits = 17; s->held_tsc[2] = 701;
        break;
    }
    case LKL_SNAP_IRQ_TIMER: {
        struct lkl_snap_irq_timer *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = LKL_SNAP_IRQ_TIMER_VERSION;
        s->sirq_count[1] = 31; s->irq_tsc[63] = 41; s->timer_set = 71;
        break;
    }
    case LKL_SNAP_EXT_USER: {
        struct lkl_snap_ext_user *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = LKL_SNAP_EXT_USER_VERSION;
        s->valid = LKL_SNAP_EXT_USER_V_FAULT;
        s->fault_calls = 607; s->fault_class_cycles[3] = 809; s->inval_count[2][3] = 907;
        break;
    }
    case LKL_SNAP_CENSUS: {
        struct lkl_snap_census *s = a->buf;
        s->size = a->out_len = sizeof(*s) + sizeof(*s->entries);
        s->version = LKL_SNAP_CENSUS_VERSION; s->entry_size = sizeof(*s->entries);
        s->count = 1; s->scanned = 3; s->sleep_base = 4096; s->valid = LKL_SNAP_CENSUS_V_BLOCKED | LKL_SNAP_CENSUS_V_LOCKINFO;
        s->entries[0].pid = 31; s->entries[0].syscall_number = 202;
        s->entries[0].sleep_pc[0] = -17; s->entries[0].sleep_pc[11] = -29;
        s->entries[0].blocked_since_ms = 123456; s->entries[0].lock_owner_pid = 777; s->entries[0].lock_owner_state = 2; s->entries[0].lock_waiters = 5; s->entries[0].mm_id = 99;
        memcpy(s->entries[0].comm, "census", 7);
        break;
    }
    case LKL_SNAP_PERF: {
        struct lkl_snap_perf *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = LKL_SNAP_PERF_VERSION;
        s->flags = perf_on ? LKL_PERF_F_ON : 0;
        s->entries[0] = ++perf_reads;
        for (unsigned i = 0; i < LKL_PERF_PHASES; i++) s->phase_sum[i] = perf_reads * (i + 1) * 17;
        break;
    }
    case LKL_SNAP_LEASE: {
        struct lkl_snap_lease *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = LKL_SNAP_LEASE_VERSION;
        s->holds_total = 211;
        s->irq_flags = 1;
        s->host_irq_pending = 17;
        s->count = 2; s->handoffs = 3; s->sleepers = 5;
        break;
    }
    case LKL_SNAP_NET: {
        struct lkl_snap_net *s = a->buf;
        s->size = a->out_len = sizeof(*s); s->version = LKL_SNAP_NET_VERSION;
        s->sent_bytes = 313;
        break;
    }
    default: errno = ENOSYS; return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    struct lkl_acct_buffer buffer = {0};
    struct lkl_ctl_snapshot_args a;
    grow_snapshot = 1;
    assert(lkl_acct_read(987, LKL_SNAP_CORE, &buffer, &a) == 0);
    assert(buffer.capacity == 70000);
    assert(lkl_acct_snapshot_json(stdout, &a) == 0);
    grow_snapshot = 0;
    assert(lkl_acct_read(987, LKL_SNAP_TASKS, &buffer, &a) == 0);
    assert(lkl_acct_snapshot_json(stdout, &a) == 0);
    ((struct lkl_snap_tasks *)a.buf)->count = 2;
    assert(lkl_acct_snapshot_json(stdout, &a) != 0);
    const unsigned kinds[] = {LKL_SNAP_CPU_ACCT, LKL_SNAP_IRQ_TIMER, LKL_SNAP_EXT_USER, LKL_SNAP_CENSUS};
    for (unsigned n = 0; n < sizeof(kinds) / sizeof(kinds[0]); n++) {
        assert(lkl_acct_read(987, kinds[n], &buffer, &a) == 0);
        assert(lkl_acct_snapshot_json(stdout, &a) == 0);
    }
    ((struct lkl_snap_census *)a.buf)->entry_size = 1;
    assert(lkl_acct_snapshot_json(stdout, &a) != 0);
    assert(lkl_acct_snapshot_json(stdout, NULL) != 0);
    assert(lkl_acct_read(987, LKL_SNAP_LEASE, &buffer, &a) == 0);
    assert(lkl_acct_snapshot_json(stdout, &a) == 0);
    lkl_acct_release(&buffer);

    char bytes[512]; uint32_t count, lost;
    struct lkl_kobs observer = { .ctl_number = 987 };
    assert(lkl_kobs_read(&observer, bytes, sizeof(bytes), &count, &lost) == 0);
    assert(count == 4 && lost == 7 && observer.cursor == 19);
    assert(observer.lost_bytes == 7 && observer.read_bytes == 4);
    fail_log = 1;
    assert(lkl_kobs_read(&observer, bytes, sizeof(bytes), &count, &lost) == EINTR);
    assert(observer.cursor == 19 && observer.lost_bytes == 7);
    fail_log = 0; oversized_log = 1;
    assert(lkl_kobs_read(&observer, bytes, sizeof(bytes), &count, &lost) == EPROTO);
    assert(observer.cursor == 19 && observer.lost_bytes == 7);
    oversized_log = 0;
    struct lkl_kobs tail = { .ctl_number = 987, .cursor = UINT64_MAX };
    assert(lkl_kobs_read(&tail, bytes, sizeof(bytes), &count, &lost) == 0);
    assert(count == 0 && lost == 0 && tail.cursor == 19);
    assert(tail.lost_bytes == 0 && tail.read_bytes == 0);
    assert(lkl_kobs_read(&tail, bytes, sizeof(bytes), &count, &lost) == 0);
    assert(count == 4 && lost == 7 && tail.cursor == 19);

    assert(setenv("LKL_PROFILE_LEDGER", "1", 1) == 0);
    FILE *profile = tmpfile(); assert(profile != NULL);
    perf_on = 0;
    assert(lkl_profile_start(987, profile) == ENOTSUP);
    perf_on = 1;
    assert(lkl_profile_start(987, profile) == 0);
    struct lkl_profile_scope scope = lkl_profile_push(LKL_P_CONTROL, 0);
    usleep(1000);
    lkl_profile_pop(&scope);
    assert(lkl_profile_stop() == 0);
    rewind(profile);
    while (fgets(bytes, sizeof(bytes), profile) != NULL) fputs(bytes, stdout);
    fclose(profile);

    const uint32_t pixels[2] = {0xff0000, 0x00ff00};
    const int16_t pcm[3] = {-32768, 0, 32767};
    assert(display_write_png(argv[1], pixels, 2, 1, 8) == 0);
    assert(display_write_wav(argv[2], pcm, 3, 48000, 1) == 0);
    puts("{\"test\":\"native_helpers_host\",\"ok\":true}");
    return 0;
}
