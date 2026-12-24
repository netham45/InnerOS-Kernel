/*
 * shutdown.c - HALT's mount cleanup and closing ring events (K6).
 *
 * At HALT the core releases exactly what it mounted at BOOT (rootfs.c): the extra mounts in reverse order, then the
 * root, after a sync(2); a busy mount is lazily detached (MNT_DETACH), keeping both statuses, and what is then still
 * mounted is frozen, so its journal is empty when Linux stops.  Nothing about any
 * particular guest userspace is known here: PID 1 (systemd) unmounts the API filesystems it mounted itself.
 * Every step is one JSON line in the log ring (the controller's LOG_READ / lklctl logs); nothing is printed.
 *
 *   {"event":"core_sync","result":R}
 *   {"event":"core_mount_cleanup","target":P,"initial_result":R0,"flags":F,"result":R}
 *   {"event":"core_net_stats","created":..,"accepted":..,"closed":..,"sent_bytes":..,"received_bytes":..,
 *    "sockets_live_at_halt":..}          (only when the guest had a network card)
 *   {"event":"core_halt","result":R,"teardown":T,"linux_halted":0|1}
 */
#include "lkl_keep.h"
#include "lkl_lease.h"
#include "lkl_host.h"
#include "lkl_net.h"
#include "lkl_rootfs.h"

extern long lkl_syscall(long no, long *params);

#define NR_umount2     39
#define NR_sync        81
#define LNX_EBUSY      16
#define LNX_EINVAL     22
#define LNX_ENOENT     2
#define LNX_MNT_DETACH 2

struct jb {
    char b[320];
    lkl_u32 n;
};

static void jb_str(struct jb *j, const char *s)
{
    while (*s && j->n + 1 < sizeof(j->b))
        j->b[j->n++] = *s++;
}

static void jb_i64(struct jb *j, lkl_s64 v)
{
    char t[24];
    lkl_u32 k = 0;
    lkl_u64 u = v < 0 ? (lkl_u64)0 - (lkl_u64)v : (lkl_u64)v;

    if (v < 0)
        jb_str(j, "-");
    do { t[k++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (k && j->n + 1 < sizeof(j->b))
        j->b[j->n++] = t[--k];
}

static void jb_flush(struct jb *j)
{
    if (j->n + 1 < sizeof(j->b))
        j->b[j->n++] = '\n';
    lkl_host_log_write(j->b, (int)j->n);
    j->n = 0;
}

static void jb_field(struct jb *j, const char *key, lkl_s64 v)
{
    jb_str(j, ",\"");
    jb_str(j, key);
    jb_str(j, "\":");
    jb_i64(j, v);
}

static int bad_status(long r)
{
    return r != 0 && r != -LNX_EINVAL && r != -LNX_ENOENT;
}

static long unmount_event(struct jb *j, const char *path)
{
    long flags = 0, initial, status;
    long p[6] = { (long)path, 0, 0, 0, 0, 0 };

    initial = status = lkl_syscall(NR_umount2, p);
    if (status == -LNX_EBUSY) {
        flags = LNX_MNT_DETACH;
        p[1] = flags;
        status = lkl_syscall(NR_umount2, p);
    }
    jb_str(j, "{\"event\":\"core_mount_cleanup\",\"target\":\"");
    jb_str(j, path);
    jb_str(j, "\",\"initial_result\":");
    jb_i64(j, initial);
    jb_field(j, "flags", flags);
    jb_field(j, "result", status);
    jb_str(j, "}");
    jb_flush(j);
    return status;
}

/* Returns the first failing status (0 if every unmount succeeded or the mount was already gone). */
int lkl_core_shutdown_cleanup(const struct lkl_rootfs_cfg *cfg)
{
    struct jb j;
    long p[6] = { 0, 0, 0, 0, 0, 0 };
    long r;
    int first = 0;
    lkl_u32 i;

    j.n = 0;
    r = lkl_syscall(NR_sync, p);
    jb_str(&j, "{\"event\":\"core_sync\",\"result\":");
    jb_i64(&j, r);
    jb_str(&j, "}");
    jb_flush(&j);
    if (bad_status(r))
        first = (int)r;
    for (i = cfg->nmounts; i-- > 0;) {
        r = unmount_event(&j, cfg->mounts[i].path);
        if (bad_status(r) && !first)
            first = (int)r;
    }
    r = unmount_event(&j, "/");         /* the root the core made: our own chroot, hence normally the lazy path */
    if (bad_status(r) && !first)
        first = (int)r;
    /* Processes that still run keep a lazily detached filesystem mounted, and go on writing until Linux is stopped. */
    if (lkl_ld32(&lkl_keep.proc_up)) {
        r = lkl_core_storage_freeze_bound();
        if (r && !first)
            first = (int)r;
    }
    return first;
}

/* HALT's Linux part (sync/unmount/halt) did not finish within its bound: the watchdog declared the core DEAD. */
void lkl_core_emit_halt_timeout_event(lkl_u32 timeout_ms)
{
    struct jb j;

    j.n = 0;
    jb_str(&j, "{\"event\":\"core_halt_timeout\"");
    jb_field(&j, "timeout_ms", (lkl_s64)timeout_ms);
    jb_str(&j, "}");
    jb_flush(&j);
}

/* The lease watchdog tripped: one hold lasted longer than the BOOT knob.  Names the holder at the trip (the DEAD that follows zeroes the live state): host thread, how many
 * ms it had held, the lease-acquire site (blob-relative: pc minus lkl_cpu_get), the hold kind, the Linux task that was current, and the host op in flight, if any. */
void lkl_core_emit_lease_trip_event(lkl_u32 threshold_ms, const struct lkl_lease_brief *lease)
{
    struct jb j;

    j.n = 0;
    jb_str(&j, "{\"event\":\"core_lease_trip\"");
    jb_field(&j, "threshold_ms", (lkl_s64)threshold_ms);
    jb_field(&j, "owner", (lkl_s64)lease->owner);
    jb_field(&j, "count", (lkl_s64)lease->count);
    jb_field(&j, "handoffs", (lkl_s64)lease->handoffs);
    jb_field(&j, "held_ms", (lkl_s64)lease->held_ms);
    jb_field(&j, "pc", (lkl_s64)lease->pc);
    jb_field(&j, "hold_hint", (lkl_s64)lease->hold_hint);
    jb_field(&j, "hostop_ph", (lkl_s64)lease->hostop_ph);
    jb_field(&j, "hostop_ip", (lkl_s64)lease->hostop_ip);
    jb_field(&j, "pid", lease->pid);
    jb_field(&j, "held_cpu_ms", (lkl_s64)lease->held_cpu_ms);          /* the rule's own measure: the holder's sampled ON-CPU time of this hold */
    jb_field(&j, "run_state", lease->run_state);                      /* the holder's host td_state at the trip: 4 on a CPU, 3 runnable, 1 asleep, -1 unknown */
    jb_field(&j, "reason", (lkl_s64)lease->reason);                   /* 1 = on-CPU time over the threshold, 2 = the wall bound */
    jb_field(&j, "wall_bound_ms", (lkl_s64)lease->wall_bound_ms);
    jb_str(&j, ",\"comm\":\"");
    for (int i = 0; i < 16 && lease->comm[i]; i++) {
        char c = lease->comm[i] >= 32 && lease->comm[i] < 127 && lease->comm[i] != '"' && lease->comm[i] != '\\' ? lease->comm[i] : '?';
        char s[2] = { c, 0 };

        jb_str(&j, s);
    }
    jb_str(&j, "\"}");
    jb_flush(&j);
}

/* HALT with live processes: Linux was stopped (result 0) or could not be (-EBUSY: a thread stayed inside Linux) before the endpoints were unwound. */
void lkl_core_emit_quiesce_event(int result, lkl_u32 waited_ms, int why, const struct lkl_lease_brief *lease)
{
    struct jb j;

    j.n = 0;
    jb_str(&j, "{\"event\":\"core_quiesce\"");
    jb_field(&j, "result", result);
    jb_field(&j, "waited_ms", (lkl_s64)waited_ms);
    if (result != 0) {
        jb_field(&j, "why", why);                       /* last quiesce result: -16 a thread owns the lease */
        if (lease) {
            jb_field(&j, "owner", (lkl_s64)lease->owner);
            jb_field(&j, "count", (lkl_s64)lease->count);
            jb_field(&j, "handoffs", (lkl_s64)lease->handoffs);
            jb_field(&j, "held_ms", (lkl_s64)lease->held_ms);
            jb_field(&j, "pc", (lkl_s64)lease->pc);
            jb_field(&j, "hold_hint", (lkl_s64)lease->hold_hint);
            jb_field(&j, "hostop_ph", (lkl_s64)lease->hostop_ph);
            jb_field(&j, "hostop_ip", (lkl_s64)lease->hostop_ip);
            jb_field(&j, "pid", lease->pid);
            jb_str(&j, ",\"comm\":\"");
            for (int i = 0; i < 16 && lease->comm[i]; i++) {
                char c = lease->comm[i] >= 32 && lease->comm[i] < 127 && lease->comm[i] != '"' && lease->comm[i] != '\\' ? lease->comm[i] : '?';
                char s[2] = { c, 0 };

                jb_str(&j, s);
            }
            jb_str(&j, "\"");
        }
    }
    jb_str(&j, "}");
    jb_flush(&j);
}

void lkl_core_emit_halt_events(int halt_result, int teardown_result, int linux_halted, const struct lkl_net_stats *ns)
{
    struct jb j;

    j.n = 0;
    if (ns) {
        jb_str(&j, "{\"event\":\"core_net_stats\"");
        jb_field(&j, "created", (lkl_s64)ns->created);
        jb_field(&j, "accepted", (lkl_s64)ns->accepted);
        jb_field(&j, "closed", (lkl_s64)ns->closed);
        jb_field(&j, "sent_bytes", (lkl_s64)ns->sent_bytes);
        jb_field(&j, "received_bytes", (lkl_s64)ns->received_bytes);
        jb_field(&j, "sockets_live_at_halt", (lkl_s64)ns->sockets_live);
        jb_str(&j, "}");
        jb_flush(&j);
    }
    jb_str(&j, "{\"event\":\"core_halt\"");
    jb_field(&j, "result", halt_result);
    jb_field(&j, "teardown", teardown_result);
    jb_field(&j, "linux_halted", linux_halted != 0);     /* 0: processes were alive, Linux was drained, not halted */
    jb_str(&j, "}");
    jb_flush(&j);
}
