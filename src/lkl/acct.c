#include "lkl_acct.h"
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <unistd.h>

/* The task flag is defined with the typed snapshot schema. Older frozen
 * bundles still build this controller, without pretending to decode it. */
#ifdef LKL_SNAP_TASK_F_THREAD
static void json_comm(FILE *out, const char *text, size_t length)
{
    fputc('"', out);
    for (size_t n = 0; n < length && text[n]; n++) {
        unsigned char c = (unsigned char)text[n];
        if (c == '"' || c == '\\') fprintf(out, "\\%c", c);
        else if (c < 32 || c >= 127) fprintf(out, "\\u%04x", c);
        else fputc(c, out);
    }
    fputc('"', out);
}

#define SNAP_FIELD(s, field) fprintf(out, ",\"" #field "\":%llu", (unsigned long long)(s)->field)
int lkl_acct_snapshot_json(FILE *out, const struct lkl_ctl_snapshot_args *a)
{
    if (a == NULL || a->buf == NULL || a->out_len > a->buf_len) goto malformed;
#ifdef LKL_SNAP_CPU_ACCT_VERSION
    if (a->kind == LKL_SNAP_CPU_ACCT) {
        const struct lkl_snap_cpu_acct *s = a->buf;
        unsigned i;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) || s->size > a->out_len || s->version != LKL_SNAP_CPU_ACCT_VERSION) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"cpu\",\"version\":%u", s->version);
        SNAP_FIELD(s, state); SNAP_FIELD(s, gets); SNAP_FIELD(s, waits); SNAP_FIELD(s, wait_tsc); SNAP_FIELD(s, max_waiters);
        fputs(",\"holds\":[", out);
        for (i = 0; i < LKL_SNAP_ACCT_HOLD_KINDS; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->holds[i]);
        fputs("],\"held_tsc\":[", out);
        for (i = 0; i < LKL_SNAP_ACCT_HOLD_KINDS; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->held_tsc[i]);
        fputs("],\"waiters_hist\":[", out);
        for (i = 0; i < LKL_SNAP_ACCT_WAIT_BUCKETS; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->waiters_hist[i]);
        fputc(']', out);
        SNAP_FIELD(s, exec_replace_count); SNAP_FIELD(s, exec_replace_tsc); SNAP_FIELD(s, exec_image_count); SNAP_FIELD(s, exec_image_tsc);
        SNAP_FIELD(s, exit_count); SNAP_FIELD(s, exit_tsc); SNAP_FIELD(s, mm_teardown_count); SNAP_FIELD(s, mm_teardown_tsc);
        fputs("}\n", out);
        return 0;
    }
#endif
#ifdef LKL_SNAP_IRQ_TIMER_VERSION
    if (a->kind == LKL_SNAP_IRQ_TIMER) {
        const struct lkl_snap_irq_timer *s = a->buf;
        unsigned i;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) ||
            s->size > a->out_len || s->version != LKL_SNAP_IRQ_TIMER_VERSION) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"irq-timer\",\"version\":%u", s->version);
        SNAP_FIELD(s, state);
#define IRQ_ARRAY(field, count) do { \
            fputs(",\"" #field "\":[", out); \
            for (i = 0; i < (count); i++) \
                fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->field[i]); \
            fputc(']', out); \
        } while (0)
        IRQ_ARRAY(sirq_count, LKL_SNAP_SIRQS);
        IRQ_ARRAY(sirq_tsc, LKL_SNAP_SIRQS);
        IRQ_ARRAY(sirq_max, LKL_SNAP_SIRQS);
        IRQ_ARRAY(irq_count, LKL_SNAP_IRQS);
        IRQ_ARRAY(irq_tsc, LKL_SNAP_IRQS);
        IRQ_ARRAY(irq_max, LKL_SNAP_IRQS);
#undef IRQ_ARRAY
        SNAP_FIELD(s, irq_exit_count); SNAP_FIELD(s, irq_exit_tsc); SNAP_FIELD(s, irq_exit_max);
        SNAP_FIELD(s, defer_count); SNAP_FIELD(s, defer_tsc); SNAP_FIELD(s, defer_max);
        SNAP_FIELD(s, timer_set); SNAP_FIELD(s, timer_callout); SNAP_FIELD(s, timer_run);
        fputs("}\n", out);
        return 0;
    }
#endif

#ifdef LKL_SNAP_EXT_USER_VERSION
    if (a->kind == LKL_SNAP_EXT_USER) {
        const struct lkl_snap_ext_user *s = a->buf;
        unsigned i, j;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) || s->size > a->out_len || s->version != LKL_SNAP_EXT_USER_VERSION) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"ext-user\",\"version\":%u", s->version);
        SNAP_FIELD(s, state); SNAP_FIELD(s, valid); SNAP_FIELD(s, uaccess_bytes); SNAP_FIELD(s, uaccess_pages); SNAP_FIELD(s, raw_pointer_rejections);
        SNAP_FIELD(s, native_ready_hits); SNAP_FIELD(s, native_ready_misses);
        SNAP_FIELD(s, fault_calls); SNAP_FIELD(s, fault_wait_cycles); SNAP_FIELD(s, fault_lease_cycles); SNAP_FIELD(s, fault_mm_fault_cycles);
        SNAP_FIELD(s, fault_major_calls); SNAP_FIELD(s, fault_major_cycles); SNAP_FIELD(s, fault_file_calls); SNAP_FIELD(s, fault_write_calls);
        SNAP_FIELD(s, fault_retries); SNAP_FIELD(s, fault_project_calls); SNAP_FIELD(s, fault_project_cycles); SNAP_FIELD(s, fault_max_lease_cycles);
#ifdef LKL_SNAP_EXT_USER_V_FAULTSPLIT
        SNAP_FIELD(s, fault_queue_cycles); SNAP_FIELD(s, fault_bind_cycles); SNAP_FIELD(s, fault_release_cycles);
        SNAP_FIELD(s, fault_contended_calls); SNAP_FIELD(s, fault_handoff_calls); SNAP_FIELD(s, fault_handoff_cycles); SNAP_FIELD(s, fault_tail_cycles); SNAP_FIELD(s, fault_total_cycles);
        SNAP_FIELD(s, fault_native_calls); SNAP_FIELD(s, fault_native_pre_cycles); SNAP_FIELD(s, fault_native_ext_cycles); SNAP_FIELD(s, fault_native_post_cycles);
        fputs(",\"fault_queue_hist\":[", out);
        for (i = 0; i < 24; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->fault_queue_hist[i]);
        fputc(']', out);
#endif
        fputs(",\"fault_class_calls\":[", out);
        for (i = 0; i < 8; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->fault_class_calls[i]);
        fputs("],\"fault_class_blocks\":[", out);
        for (i = 0; i < 8; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->fault_class_blocks[i]);
        fputs("],\"fault_class_cycles\":[", out);
        for (i = 0; i < 8; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->fault_class_cycles[i]);
        fputs("],\"inval_count\":[", out);
        for (i = 0; i < 9; i++) {
            fputs(i ? ",[" : "[", out);
            for (j = 0; j < 8; j++) fprintf(out, "%s%llu", j ? "," : "", (unsigned long long)s->inval_count[i][j]);
            fputc(']', out);
        }
        fputc(']', out);
        SNAP_FIELD(s, mm_notifiers_live); SNAP_FIELD(s, mm_init_failures); SNAP_FIELD(s, dead_unwinds); SNAP_FIELD(s, dead_unwind_blocked); SNAP_FIELD(s, lockless_maps); SNAP_FIELD(s, lockless_switch_violations);
#ifdef LKL_SNAP_EXT_USER_V_FAULTLOG      /* older frozen bundles have no fault-log counters */
        SNAP_FIELD(s, ldt_entries); SNAP_FIELD(s, ldt_tls_capacity); SNAP_FIELD(s, ldt_tls_exhausted); SNAP_FIELD(s, ldt_tls_exhausted_tgid); SNAP_FIELD(s, ldt_tls_exhausted_live); SNAP_FIELD(s, ldt_sync_errors);
        SNAP_FIELD(s, fault_log_recorded); SNAP_FIELD(s, fault_log_drops); SNAP_FIELD(s, fault_log_suppressed);
#endif
#ifdef LKL_SNAP_EXT_USER_V_WINEPATCH    /* older frozen bundles have no stock-Wine patch counters */
        SNAP_FIELD(s, wine_patch_enabled); SNAP_FIELD(s, wine_patch_fs); SNAP_FIELD(s, wine_patch_cs); SNAP_FIELD(s, wine_patch_declined); SNAP_FIELD(s, wine_patch_failed); SNAP_FIELD(s, wine_tls_reserved);
#endif
#ifdef LKL_SNAP_EXT_USER_V_ENTRYDIAG    /* older frozen bundles have no entry-diag counters */
        fputs(",\"entry_diag_count\":[", out);
        for (i = 0; i < 4; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->entry_diag_count[i]);
        fputs("],\"entry_diag_last_syscall\":[", out);
        for (i = 0; i < 4; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->entry_diag_last_syscall[i]);
        fputs("],\"entry_diag_last_result\":[", out);
        for (i = 0; i < 4; i++) fprintf(out, "%s%lld", i ? "," : "", (long long)s->entry_diag_last_result[i]);
        fputc(']', out);
        SNAP_FIELD(s, entry_diag_drops); SNAP_FIELD(s, entry_diag_suppressed);
#endif
        fputs("}\n", out);
        return 0;
    }
#endif
#ifdef LKL_SNAP_CENSUS_VERSION
    if (a->kind == LKL_SNAP_CENSUS) {
        const struct lkl_snap_census *s = a->buf;
        size_t base = offsetof(struct lkl_snap_census, entries);
        if (a->out_len < base || s->size < base || s->size > a->out_len || s->version != LKL_SNAP_CENSUS_VERSION ||
            s->entry_size < sizeof(struct lkl_snap_census_task) || s->entry_size % _Alignof(struct lkl_snap_census_task) ||
            s->count > (a->out_len - base) / s->entry_size) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"census\",\"version\":%u,\"count\":%u", s->version, s->count);
        SNAP_FIELD(s, state); SNAP_FIELD(s, scanned); SNAP_FIELD(s, overflow); SNAP_FIELD(s, sleep_base); SNAP_FIELD(s, valid);
        fputs(",\"entries\":[", out);
        for (lkl_u32 n = 0; n < s->count; n++) {
            const struct lkl_snap_census_task *t = (const void *)((const char *)s->entries + n * s->entry_size);
            fprintf(out, "%s{\"pid\":%d,\"tgid\":%d,\"ppid\":%d,\"syscall\":%d", n ? "," : "", t->pid, t->tgid, t->ppid, t->syscall_number);
            SNAP_FIELD(t, state); SNAP_FIELD(t, exit_state); SNAP_FIELD(t, handle_state); SNAP_FIELD(t, flags);
            SNAP_FIELD(t, notify_count); SNAP_FIELD(t, notify_missing); SNAP_FIELD(t, pending_signals); SNAP_FIELD(t, shared_signals);
            SNAP_FIELD(t, blocked_since_ms); SNAP_FIELD(t, lock_owner_pid); SNAP_FIELD(t, lock_owner_state); SNAP_FIELD(t, lock_waiters); SNAP_FIELD(t, mm_id);
            fputs(",\"sleep_pc\":[", out);
            for (unsigned i = 0; i < sizeof(t->sleep_pc) / sizeof(t->sleep_pc[0]); i++) fprintf(out, "%s%lld", i ? "," : "", (long long)t->sleep_pc[i]);
            fputs("],\"comm\":", out);
            json_comm(out, t->comm, sizeof(t->comm));
            fputc('}', out);
        }
        fputs("]}\n", out);
        return 0;
    }
#endif
#ifdef LKL_SNAP_BUILD_VERSION
    if (a->kind == LKL_SNAP_BUILD) {
        const struct lkl_snap_build *s = a->buf;
        const unsigned char *identity = (const void *)s->build_id;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) ||
            s->size > a->out_len || s->version != LKL_SNAP_BUILD_VERSION) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"build\",\"version\":%u,\"build_id\":\"", s->version);
        for (size_t i = 0; i < sizeof(s->build_id); i++) fprintf(out, "%02x", (unsigned)identity[i]);
        fputc('"', out);
        SNAP_FIELD(s, state); SNAP_FIELD(s, flags); SNAP_FIELD(s, blob_flags);
        SNAP_FIELD(s, core_abi_version); SNAP_FIELD(s, kimports_version); SNAP_FIELD(s, kabi_version);
        fputs("}\n", out);
        return 0;
    }
#endif
#ifdef LKL_SNAP_PERF_VERSION
    if (a->kind == LKL_SNAP_PERF) {
        static const char *const phase[LKL_PERF_PHASES] = { "pre", "ext", "lease_wait", "linux", "post" };
        const struct lkl_snap_perf *s = a->buf;
        unsigned i, j;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) || s->size > a->out_len || s->version != LKL_SNAP_PERF_VERSION) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"perf\",\"version\":%u", s->version);
        SNAP_FIELD(s, state); SNAP_FIELD(s, flags);
        fprintf(out, ",\"entries\":{\"syscall\":%llu,\"fault\":%llu,\"other\":%llu}", (unsigned long long)s->entries[0],
            (unsigned long long)s->entries[1], (unsigned long long)s->entries[2]);
        for (i = 0; i < LKL_PERF_PHASES; i++) {
            fprintf(out, ",\"%s\":{\"sum_tsc\":%llu,\"max_tsc\":%llu,\"hist\":[", phase[i], (unsigned long long)s->phase_sum[i],
                (unsigned long long)s->phase_max[i]);
            for (j = 0; j < LKL_PERF_HIST; j++) fprintf(out, "%s%llu", j ? "," : "", (unsigned long long)s->phase_hist[i][j]);
            fputs("]}", out);
        }
        fputs("}\n", out);
        return 0;
    }
#endif
#ifdef LKL_SNAP_LEASE_VERSION
    if (a->kind == LKL_SNAP_LEASE) {
        const struct lkl_snap_lease *s = a->buf;
        unsigned i;
#ifdef LKL_SNAP_LEASE_MAX_CPUS
        size_t v2_size = offsetof(struct lkl_snap_lease, ncpus);
#ifdef LKL_SNAP_LEASE_BORROWED_SCHED
        size_t v3_cpu_size = offsetof(struct lkl_snap_lease, borrowed_schedule_refusals);
#else
        size_t v3_cpu_size = sizeof(*s);
#endif
#ifdef LKL_SNAPF_LEASE_EXT_CPUS
        const struct lkl_snap_lease_with_bind *full = (const void *)s;
        const unsigned max_cpus = a->out_len >= offsetof(struct lkl_snap_lease_with_bind, refusal_sites) &&
            s->size >= offsetof(struct lkl_snap_lease_with_bind, refusal_sites) ?
            LKL_SNAP_LEASE_MAX_CPUS : LKL_SNAP_LEASE_BASE_CPUS;
#else
        const unsigned max_cpus = LKL_SNAP_LEASE_MAX_CPUS;
#endif

        if (a->out_len < v2_size || s->size < v2_size || s->size > a->out_len ||
            (s->version != 2 && (s->version != LKL_SNAP_LEASE_VERSION ||
             s->size < v3_cpu_size || s->ncpus > max_cpus))) goto malformed;
#else
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) || s->size > a->out_len || s->version != LKL_SNAP_LEASE_VERSION) goto malformed;
#endif
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"lease\",\"version\":%u", s->version);
        SNAP_FIELD(s, state); SNAP_FIELD(s, flags); SNAP_FIELD(s, threshold_ms);
        SNAP_FIELD(s, samples); SNAP_FIELD(s, trips); SNAP_FIELD(s, max_live_held_ms);
        SNAP_FIELD(s, holds_total); SNAP_FIELD(s, held_tsc_total);
        SNAP_FIELD(s, max_tsc); SNAP_FIELD(s, max_kind); SNAP_FIELD(s, max_key); SNAP_FIELD(s, max_switches);
        SNAP_FIELD(s, owner); SNAP_FIELD(s, held_ms); SNAP_FIELD(s, hold_hint); SNAP_FIELD(s, pc); SNAP_FIELD(s, caller_pc);
        SNAP_FIELD(s, switches); SNAP_FIELD(s, hostop_ph); SNAP_FIELD(s, hostop_ip); SNAP_FIELD(s, hostop_ms);
#ifdef LKL_SNAP_LEASE_WAITERS
        SNAP_FIELD(s, count); SNAP_FIELD(s, handoffs); SNAP_FIELD(s, sleepers);
#endif
#ifdef LKL_SNAP_LEASE_IRQ
        fprintf(out, ",\"irqs_pending\":%u,\"irq_pump_armed\":%u,\"softirq_pending\":%u", (unsigned)(s->irq_flags & 1u), (unsigned)((s->irq_flags >> 1) & 1u), (unsigned)((s->irq_flags >> 8) & 0xffffu));
        SNAP_FIELD(s, host_irq_pending);
#endif
#ifdef LKL_SNAP_LEASE_CPU
        SNAP_FIELD(s, held_cpu_ms); SNAP_FIELD(s, holder_run_state); SNAP_FIELD(s, wall_bound_ms);
#endif
        fprintf(out, ",\"cur_pid\":%d,\"cur_state\":%u,\"cur_comm\":", (int)s->cur_pid, s->cur_state);
        json_comm(out, s->cur_comm, sizeof(s->cur_comm));
        fputs(",\"kind_holds\":[", out);
        for (i = 0; i < LKL_LEASE_KINDS; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->kind_holds[i]);
        fputs("],\"kind_tsc\":[", out);
        for (i = 0; i < LKL_LEASE_KINDS; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->kind_tsc[i]);
        fputs("],\"hist_count\":[", out);
        for (i = 0; i < LKL_LEASE_HIST; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->hist_count[i]);
        fputs("],\"hist_tsc\":[", out);
        for (i = 0; i < LKL_LEASE_HIST; i++) fprintf(out, "%s%llu", i ? "," : "", (unsigned long long)s->hist_tsc[i]);
        fputc(']', out);
#ifdef LKL_SNAP_LEASE_MAX_CPUS
        if (s->version == LKL_SNAP_LEASE_VERSION) {
            SNAP_FIELD(s, ncpus);
#ifdef LKL_SNAP_LEASE_BORROWED_SCHED
            if (s->size >= offsetof(struct lkl_snap_lease, borrowed_schedule_refusals) + sizeof(s->borrowed_schedule_refusals))
                SNAP_FIELD(s, borrowed_schedule_refusals);
#endif
#ifdef LKL_SNAP_LEASE_BIND_ACCT
            if (s->size >= offsetof(struct lkl_snap_lease_with_bind, bind.native_time_flushes)) {
                const struct lkl_snap_lease_bind_acct *bind =
                    &((const struct lkl_snap_lease_with_bind *)s)->bind;

                fputs(",\"bind_acct\":{", out);
                fprintf(out, "\"binds\":%llu", (unsigned long long)bind->binds);
                SNAP_FIELD(bind, first); SNAP_FIELD(bind, sleep); SNAP_FIELD(bind, exit);
                SNAP_FIELD(bind, kernel_work); SNAP_FIELD(bind, other);
                if (s->size >= offsetof(struct lkl_snap_lease_with_bind, bind) + sizeof(*bind))
                    SNAP_FIELD(bind, native_time_flushes);
                fputc('}', out);
            }
#endif
            fputs(",\"cpus\":[", out);
            for (i = 0; i < s->ncpus; i++) {
                const struct lkl_snap_lease_cpu *c =
#ifdef LKL_SNAPF_LEASE_EXT_CPUS
                    i >= LKL_SNAP_LEASE_BASE_CPUS ? &full->cpus_ext[i - LKL_SNAP_LEASE_BASE_CPUS] :
#endif
                    &s->cpus[i];

                fprintf(out, "%s{\"cpu\":%u", i ? "," : "", i);
                SNAP_FIELD(c, owner); SNAP_FIELD(c, count); SNAP_FIELD(c, sleepers); SNAP_FIELD(c, handoffs);
                SNAP_FIELD(c, held_ms); SNAP_FIELD(c, held_cpu_ms); SNAP_FIELD(c, holder_run_state);
                SNAP_FIELD(c, hold_hint); SNAP_FIELD(c, pc); SNAP_FIELD(c, caller_pc); SNAP_FIELD(c, switches);
                SNAP_FIELD(c, hostop_ph); SNAP_FIELD(c, hostop_ip); SNAP_FIELD(c, hostop_ms);
                SNAP_FIELD(c, hostop_a); SNAP_FIELD(c, hostop_b); SNAP_FIELD(c, irq_flags); SNAP_FIELD(c, cur_key);
                fprintf(out, ",\"cur_pid\":%d,\"cur_state\":%u,\"cur_comm\":", (int)c->cur_pid, c->cur_state);
                json_comm(out, c->cur_comm, sizeof(c->cur_comm));
#ifdef LKL_SNAP_LEASE_CPU_ACCT
                if (s->size >= sizeof(*s)) {
                    const struct lkl_snap_lease_cpu_acct *acct =
#ifdef LKL_SNAPF_LEASE_EXT_CPUS
                        i >= LKL_SNAP_LEASE_BASE_CPUS ? &full->cpu_acct_ext[i - LKL_SNAP_LEASE_BASE_CPUS] :
#endif
                        &s->cpu_acct[i];

                    SNAP_FIELD(acct, gets); SNAP_FIELD(acct, holds); SNAP_FIELD(acct, held_tsc);
                    SNAP_FIELD(acct, waits); SNAP_FIELD(acct, wait_tsc);
                    SNAP_FIELD(acct, rq_switch_count); SNAP_FIELD(acct, rq_switch_tsc); SNAP_FIELD(acct, rq_switch_max_tsc);
                }
#endif
#ifdef LKL_SNAP_LEASE_REFUSAL_DIAG
                if (s->size >= sizeof(*full)) {
                    unsigned recent;

                    fputs(",\"refusal_sites\":[", out);
                    for (recent = 0; recent < LKL_SNAP_LEASE_REFUSAL_SITES; recent++) {
                        const struct lkl_snap_lease_refusal_site *r = &full->refusal_sites[i][recent];

                        fprintf(out, "%s{\"site\":%llu,\"count\":%llu,\"pid\":%d,\"state\":%llu}",
                                recent ? "," : "", (unsigned long long)r->site,
                                (unsigned long long)r->count, (int)r->pid,
                                (unsigned long long)r->state);
                    }
                    fputc(']', out);
                }
#endif
                fputc('}', out);
            }
            fputc(']', out);
        }
#endif
        fputs("}\n", out);
        return 0;
    }
#endif
#ifdef LKL_SNAP_USBIP_VERSION
    if (a->kind == LKL_SNAP_USBIP) {
        const struct lkl_snap_usbip *s = a->buf;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) || s->size > a->out_len || s->version != LKL_SNAP_USBIP_VERSION) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"usbip\",\"version\":%u", s->version);
        SNAP_FIELD(s, state); SNAP_FIELD(s, connected);
        SNAP_FIELD(s, lists); SNAP_FIELD(s, refused); SNAP_FIELD(s, list_failed);
        SNAP_FIELD(s, imports); SNAP_FIELD(s, import_failed);
        SNAP_FIELD(s, attaches); SNAP_FIELD(s, detaches); SNAP_FIELD(s, gone); SNAP_FIELD(s, closed);
        SNAP_FIELD(s, live); SNAP_FIELD(s, last_error);
        fputs("}\n", out);
        return 0;
    }
#endif
#ifdef LKL_SNAP_NET_VERSION
    if (a->kind == LKL_SNAP_NET) {
        const struct lkl_snap_net *s = a->buf;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) || s->size > a->out_len || s->version != 1) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"net\",\"version\":%u", s->version);
        SNAP_FIELD(s, state); SNAP_FIELD(s, flags);
        SNAP_FIELD(s, created); SNAP_FIELD(s, accepted); SNAP_FIELD(s, closed);
        SNAP_FIELD(s, sent_bytes); SNAP_FIELD(s, received_bytes);
        SNAP_FIELD(s, calls); SNAP_FIELD(s, errors); SNAP_FIELD(s, readiness_wakeups);
        SNAP_FIELD(s, sockets_live); SNAP_FIELD(s, upcalls_armed);
        fputs("}\n", out);
        return 0;
    }
#endif
    if (a->kind == LKL_SNAP_CORE) {
        const struct lkl_snap_core *s = a->buf;
        if (a->out_len < sizeof(*s) || s->size < sizeof(*s) ||
            s->size > a->out_len || s->version != 1) goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"core\",\"version\":%u", s->version);
        SNAP_FIELD(s, state); SNAP_FIELD(s, flags);
#ifdef LKL_SNAP_CORE_TEST_START_ERROR
        if (s->flags)
            fprintf(out, ",\"test_endpoint_stage\":%u,\"test_endpoint_errno\":%u",
                s->flags >> 16, s->flags & 0xffffu);
#endif
        SNAP_FIELD(s, vec_syscalls); SNAP_FIELD(s, vec_syscall_read0);
        SNAP_FIELD(s, vec_page_faults); SNAP_FIELD(s, vec_exceptions);
        SNAP_FIELD(s, vec_kicks); SNAP_FIELD(s, vec_kicks_deferred); SNAP_FIELD(s, vec_forwarded);
        SNAP_FIELD(s, vec_lifecycle); SNAP_FIELD(s, vec_ext_errors); SNAP_FIELD(s, vec_no_task);
        SNAP_FIELD(s, vec_dead_exits); SNAP_FIELD(s, vec_base_rejects);
        SNAP_FIELD(s, vec_sleep_eintr); SNAP_FIELD(s, vec_sleep_kills); SNAP_FIELD(s, vec_tail_kills);
        SNAP_FIELD(s, proc_fork1_calls); SNAP_FIELD(s, proc_fork1_wrong_parent);
        SNAP_FIELD(s, proc_endpoints_created); SNAP_FIELD(s, proc_endpoints_started);
        SNAP_FIELD(s, proc_endpoints_failed); SNAP_FIELD(s, proc_exits); SNAP_FIELD(s, proc_reaped);
        SNAP_FIELD(s, proc_spawn_ok); SNAP_FIELD(s, proc_spawn_exec_failed); SNAP_FIELD(s, proc_spawn_failed);
        SNAP_FIELD(s, proc_threads_created); SNAP_FIELD(s, proc_thread_exits); SNAP_FIELD(s, proc_thread_failed);
        SNAP_FIELD(s, proc_forks); SNAP_FIELD(s, proc_vforks); SNAP_FIELD(s, proc_fork_failed);
        SNAP_FIELD(s, proc_fork1_retries); SNAP_FIELD(s, proc_fork1_retry_failed);
        SNAP_FIELD(s, proc_vmspace_retries); SNAP_FIELD(s, proc_vmspace_retry_failed);
        SNAP_FIELD(s, proc_execs); SNAP_FIELD(s, proc_exec_failed); SNAP_FIELD(s, proc_pid1_exits);
        SNAP_FIELD(s, proc_exits_before_linux); SNAP_FIELD(s, proc_abandoned_endpoints);
        SNAP_FIELD(s, proc_sig_kills_queued); SNAP_FIELD(s, proc_wait_eintr);
        SNAP_FIELD(s, proc_handles_released); SNAP_FIELD(s, proc_live);
#ifdef LKL_SPAWN_F_CONSOLE
        SNAP_FIELD(s, proc_orphans_adopted); SNAP_FIELD(s, proc_orphans_exited);
        SNAP_FIELD(s, proc_orphans_failed); SNAP_FIELD(s, proc_orphans_gone);
        SNAP_FIELD(s, proc_thread_detaches); SNAP_FIELD(s, linux_orphan_tasks);
        SNAP_FIELD(s, linux_user_tasks); SNAP_FIELD(s, proc_core_owned_tasks);
#endif
        SNAP_FIELD(s, mm_vmproj_live); SNAP_FIELD(s, mm_attached);
        SNAP_FIELD(s, mm_attaches); SNAP_FIELD(s, mm_releases);
        SNAP_FIELD(s, mm_map_ro); SNAP_FIELD(s, mm_map_rw); SNAP_FIELD(s, mm_unmap_calls);
        SNAP_FIELD(s, mm_unmap_pages); SNAP_FIELD(s, mm_protect_calls);
        SNAP_FIELD(s, mm_stale_ops); SNAP_FIELD(s, mm_errors);
#ifdef LKL_SNAP_CORE_MM_SHORTAGE
        SNAP_FIELD(s, mm_map_shortage); SNAP_FIELD(s, mm_backoff_naps);
#endif
#ifdef LKL_SNAP_CORE_CLOCK_ORIGIN
        SNAP_FIELD(s, guest_clock_origin_ns);
#endif
#ifdef LKL_SNAP_CORE_IRQ_LEASE
        SNAP_FIELD(s, irq_lease_violations); SNAP_FIELD(s, irq_lease_concurrent); SNAP_FIELD(s, irq_lease_free); SNAP_FIELD(s, irq_lease_caller);
        SNAP_FIELD(s, ram_alloc_ns); SNAP_FIELD(s, ram_alloc_max_ns); SNAP_FIELD(s, ram_alloc_calls); SNAP_FIELD(s, ram_alloc_slow);
#ifdef LKL_SNAP_CORE_FAST
        SNAP_FIELD(s, fast_hits); SNAP_FIELD(s, fast_refused); SNAP_FIELD(s, fast_refused_fault); SNAP_FIELD(s, fast_refused_policy);
        SNAP_FIELD(s, fast_per_call[0]); SNAP_FIELD(s, fast_per_call[1]); SNAP_FIELD(s, fast_per_call[2]); SNAP_FIELD(s, fast_per_call[3]); SNAP_FIELD(s, fast_per_call[4]);
#ifdef LKL_SNAP_CORE_BOOTFLAGS
        SNAP_FIELD(s, boot_flags); SNAP_FIELD(s, fast_enabled);
#endif
#endif
#endif
#ifdef LKL_SNAP_CORE_SCHED_STALE
        SNAP_FIELD(s, sched_stale_new); SNAP_FIELD(s, sched_stale_new_pid);
#endif
#ifdef LKL_SNAP_CORE_HOSTSTATS
        SNAP_FIELD(s, host_nkthread); SNAP_FIELD(s, host_nparked);
        SNAP_FIELD(s, host_nwaiters); SNAP_FIELD(s, host_entries_open);
#endif
#ifdef LKL_SNAP_CORE_FASTIDENT
        SNAP_FIELD(s, fast_ident_enabled);
        SNAP_FIELD(s, fast_ident_per_call[0]); SNAP_FIELD(s, fast_ident_per_call[1]); SNAP_FIELD(s, fast_ident_per_call[2]); SNAP_FIELD(s, fast_ident_per_call[3]);
        SNAP_FIELD(s, fast_ident_per_call[4]); SNAP_FIELD(s, fast_ident_per_call[5]); SNAP_FIELD(s, fast_ident_per_call[6]);
        SNAP_FIELD(s, fast_ident_refused); SNAP_FIELD(s, fast_ident_policy); SNAP_FIELD(s, fast_ident_busy);
        SNAP_FIELD(s, fast_ident_stale); SNAP_FIELD(s, fast_ident_acct);
#endif
#ifdef LKL_SNAP_CORE_SEGABI
        SNAP_FIELD(s, vec_sel_rejects); SNAP_FIELD(s, vec_compat_syscalls);
        SNAP_FIELD(s, vec_segemu_done); SNAP_FIELD(s, vec_segemu_declined); SNAP_FIELD(s, vec_int80_served); SNAP_FIELD(s, vec_int80_enosys);
#endif
#ifdef LKL_SNAP_CORE_REDIRECT_TIMING
        SNAP_FIELD(s, vec_segemu_redirect_count); SNAP_FIELD(s, vec_segemu_redirect_cycles);
#endif
#ifdef LKL_SNAP_CORE_ONE_CPU
        SNAP_FIELD(s, host_one_cpu_plus1);
#endif
        fputs("}\n", out);
        return 0;
    }
    if (a->kind != LKL_SNAP_TASKS) goto malformed;
    {
        const struct lkl_snap_tasks *s = a->buf;
        size_t base = offsetof(struct lkl_snap_tasks, entries);
        if (a->out_len < base || s->size < base || s->size > a->out_len ||
            (s->version != 1 && s->version != 2) || s->entry_size < (s->version == 1 ? 152 : sizeof(struct lkl_snap_task)) ||
            s->entry_size % _Alignof(struct lkl_snap_task) ||
            s->count > (a->out_len - base) / s->entry_size || s->count > s->total)
            goto malformed;
        fprintf(out, "{\"operation\":\"snapshot\",\"kind\":\"tasks\",\"version\":%u,\"count\":%u,\"total\":%u,\"entries\":[",
            s->version, s->count, s->total);
        for (lkl_u32 n = 0; n < s->count; n++) {
            const struct lkl_snap_task *t = (const void *)((const char *)s->entries + n * s->entry_size);
#ifdef LKL_SNAP_TASK_LINUX_TID
            fprintf(out, "%s{\"linux_pid\":%d,\"linux_tid\":%d,\"linux_tgid\":%d,\"linux_ppid\":%d,\"bsd_pid\":%d",
                n ? "," : "", t->linux_pid, t->linux_tid, t->linux_tgid, t->linux_ppid, t->bsd_pid);
#else
            fprintf(out, "%s{\"linux_pid\":%d,\"linux_tgid\":%d,\"linux_ppid\":%d,\"bsd_pid\":%d",
                n ? "," : "", t->linux_pid, t->linux_tgid, t->linux_ppid, t->bsd_pid);
#endif
            SNAP_FIELD(t, bsd_tid); SNAP_FIELD(t, flags);
            SNAP_FIELD(t, uid); SNAP_FIELD(t, euid); SNAP_FIELD(t, gid); SNAP_FIELD(t, egid);
            SNAP_FIELD(t, mm_id); SNAP_FIELD(t, vmspace_id);
            SNAP_FIELD(t, placeholder_start); SNAP_FIELD(t, placeholder_end);
            SNAP_FIELD(t, initial_resident_pages); SNAP_FIELD(t, resident_pages);
            SNAP_FIELD(t, exec_generation); SNAP_FIELD(t, files_id); SNAP_FIELD(t, fs_id); SNAP_FIELD(t, root_sb_id);
#ifdef LKL_SNAP_TASK_CPUTIME
            if (s->version >= 2) { SNAP_FIELD(t, utime_ns); SNAP_FIELD(t, stime_ns); }
#endif
            if (t->reserved2 != 0)
                fprintf(out, ",\"ia32_host_cpu_mask\":%u,\"ia32_host_cpu_changes\":%u",
                    t->reserved2 & 255u, t->reserved2 >> 8);
            fputs(",\"comm\":", out);
            json_comm(out, t->comm, sizeof(t->comm));
            fputc('}', out);
        }
        fputs("]}\n", out);
        return 0;
    }
malformed:
    fprintf(stderr, "unsupported or malformed typed snapshot\n");
    return 1;
}
#undef SNAP_FIELD
#endif

int
lkl_acct_read(int ctl_number, unsigned kind, struct lkl_acct_buffer *buffer,
    struct lkl_ctl_snapshot_args *out)
{
    if (buffer == NULL || out == NULL)
        return EINVAL;
    if (buffer->capacity == 0) {
        buffer->data = malloc(65536);
        if (buffer->data == NULL)
            return ENOMEM;
        buffer->capacity = 65536;
    }
    for (;;) {
        struct lkl_ctl_snapshot_args a = { .size = sizeof(a), .kind = kind,
            .buf = buffer->data, .buf_len = buffer->capacity };
        if (syscall(ctl_number, LKL_CTL_SNAPSHOT, &a) == -1)
            return errno;
        if (a.out_len <= a.buf_len) {
            *out = a;
            return 0;
        }
        if (a.out_len > 64U * 1024U * 1024U)
            return EOVERFLOW;
        void *next = realloc(buffer->data, a.out_len);
        if (next == NULL)
            return ENOMEM;
        buffer->data = next;
        buffer->capacity = a.out_len;
    }
}

void
lkl_acct_release(struct lkl_acct_buffer *buffer)
{
    free(buffer->data);
    buffer->data = NULL;
    buffer->capacity = 0;
}

int
lkl_acct_dump(int ctl_number, FILE *out, struct lkl_acct_buffer *buffer)
{
    static const unsigned kinds[] = {
        LKL_SNAP_CPU_ACCT, LKL_SNAP_EXT_USER, LKL_SNAP_CENSUS,
        LKL_SNAP_BUILD, LKL_SNAP_CORE, LKL_SNAP_TASKS,
        LKL_SNAP_LEASE, LKL_SNAP_PERF, LKL_SNAP_NET
    };
    for (size_t n = 0; n < sizeof(kinds) / sizeof(kinds[0]); n++) {
        struct lkl_ctl_snapshot_args a;
        int error = lkl_acct_read(ctl_number, kinds[n], buffer, &a);
        if (error != 0)
            return error;
        if (lkl_acct_snapshot_json(out, &a) != 0)
            return EPROTO;
    }
    return fflush(out) == 0 ? 0 : EIO;
}

