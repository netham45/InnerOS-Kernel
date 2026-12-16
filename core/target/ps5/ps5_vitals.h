#ifndef PS5_VITALS_H
#define PS5_VITALS_H

/* Core vital signs for the console-death "last gasp" stream (docs/PS5_FIRST_CORE_RUN.md "Last-gasp stream").
 *
 * A console that dies without a panic message leaves only what already reached the PC.  The `pf core hb` heartbeat covered 3.6 % of the time (the
 * 145 ms around each 4 s pf window); pf104's death came 2.6 s after a window closed, so no heartbeat existed for it.  The vitals line is the
 * between-windows counterpart: one line of CUMULATIVE counters of everything the core can do to the host (block I/O, host sockets, Linux
 * syscalls and faults, the user-page projector, the page-table pool, the GPU and sound devices), the same sources as the boot ledger
 * (ps5_ledger.c).  The host computes deltas, so a stalled disk, a fault storm, a mapper that stopped, a PT pool that is running dry or a GPU
 * request stream that stopped show up as a rate that went to zero (or away) in the last lines before the stream ends.
 *
 * Every number is a relaxed load of a counter another path already maintains: no lock, no kernel memory read, nothing on a fault, lease, fork or mm
 * path.  The caller is a core kthread (the pf heartbeat thread) and writes the result into the PF log ring. */

struct ps5_vitals {
    unsigned long long blk_rd_ops, blk_rd_kib, blk_wr_ops, blk_wr_kib, blk_flush, blk_err;
    unsigned blk_errno, blk_workers;
    unsigned long long net_tx_pkts;
    unsigned net_live;
    unsigned long long sys, flt, exc, sleep_eintr, sleep_kills, tail_kills, dead_exits;
    unsigned long long mm_attached, mm_map_rw, mm_map_ro, mm_unmap, mm_prot, mm_err, mm_shortage;
    unsigned pt_free, pt_min, pt_refused;
    unsigned long long gpu_req, gpu_err, gpu_ctx, gpu_ctx_destroyed, gpu_io, gpu_fences_sub, gpu_fences_done, gpu_blobs;
    unsigned gpu_ctx_live, gpu_fences_pending, gpu_sc_frames;
    unsigned long long win_imported, win_released, win_refused, win_stuck, win_mib;     /* zero-copy window imports (core/bridge/window.c) */
    unsigned win_slots, win_objs;
    unsigned shm_live, shm_maps, shm_unmaps, shm_refused;                               /* FreeBSD kernel_map mappings of guest memory (ps5_ad_shmmap.c) */
    unsigned long long ram_mib, ram_maps, ram_forgets;                                  /* guest RAM exported into the compositor's page tables (RAMMAP, ps5_ram.c): live MiB, cumulative maps / forgets */
    unsigned ram_live, ram_windows, ram_pt_pages;
    unsigned long long snd_tx, snd_io_err;
};

/* Fill @v from the core's counters.  Zeros for a device that does not exist. */
void ps5_vitals_snapshot(struct ps5_vitals *v);

/* Format one `pf core vit` line (leading LF, trailing LF) of at most @len bytes into @buf; returns its length or 0 when it does not fit.  @seq is
 * the line's sequence number, @tsc the TSC at the sample, @dt_us the microseconds since the previous vitals line (0: first). */
int ps5_vitals_format(char *buf, unsigned long len, const struct ps5_vitals *v, unsigned long long seq, unsigned long long tsc, unsigned long long dt_us);

/* Eight small state gauges for the pf window gauge record (INFRA_GAUGE) and the `gg=` tail of `pf core hb`: how much the core had left, and what the
 * devices were holding, at the sampled instant.  Values are 32-bit (cumulative ones keep their low 32 bits). */
struct ps5_gauge {
    unsigned pt_free, pt_min, pt_refused, mm_shortage, gpu_ctx_live, gpu_fences_pending, net_live, blk_workers;
};
#define PS5_GAUGE_SETS 2
#define PS5_GAUGE_OPEN 0
#define PS5_GAUGE_CLOSE 1

void ps5_gauge_from_vitals(struct ps5_gauge *g, const struct ps5_vitals *v);

/* Encode gauge set @set (0 ..PS5_GAUGE_SETS-1) of @g for window @w and @phase (PS5_GAUGE_OPEN/CLOSE) into the a/b/c words of an INFRA_GAUGE record
 * (layout in core/include/lkl_pf_kinds_infra.h; ps5/pf/pf_analyze.py decode_gauge reads it back). */
void ps5_gauge_pack(const struct ps5_gauge *g, unsigned set, unsigned phase, unsigned long long w, unsigned long long *a, unsigned long long *b, unsigned long long *c);

/* Format ` gg=<pt_free>/<pt_min>/<pt_refused>/<mm_shortage>/<gpu_ctx_live>/<gpu_fences_pending>/<net_live>/<blk_workers>` into @buf (no LF); returns its
 * length or 0 when it does not fit. */
int ps5_gauge_format(char *buf, unsigned long len, const struct ps5_gauge *g);

#endif
