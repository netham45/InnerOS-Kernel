/* Core vital-sign snapshot for the pf heartbeat thread and the panic record (ps5_panicdump.c); see ps5_vitals.h.  Relaxed loads of existing counters only (the same accessors as the boot
 * ledger, ps5_ledger.c, and the periodic stats line, ps5_lease_stats.c). */
#include "lkl_keep.h"
#include "lkl_host.h"
#include "lkl_target.h"

#include "lkl_dev.h"
#include "lkl_net.h"
#include "lkl_vec.h"
#include "lkl_mm.h"
#include "lkl_bridge_abi.h"
#include "ps5_ptpool.h"
#include "window.h"
#include "ps5_ad_shmmap.h"
#include "ps5_ram.h"
#include "ps5_vitals.h"

/* absent in the staged bring-up image (the same weak references as ps5_lease_stats.c) */
extern void lkl_win_stats_get(struct lkl_win_stats *out) __attribute__((weak));
extern void ps5_ad_shmmap_stats(struct ps5_shmmap_stats *out) __attribute__((weak));
extern void ps5_ram_export_ops(ps5_u64 *maps, ps5_u64 *forgets) __attribute__((weak));

void ps5_vitals_snapshot(struct ps5_vitals *v)
{
    struct lkl_dev_stats ds;
    struct lkl_net_stats ns;
    struct lkl_vec_stats vs;
    struct lkl_mm_stats ms;
    struct ps5_ptpool_stats ps;
    struct lkl_gpu_stats gs;
    struct lkl_snd_stats ss;
    struct lkl_win_stats ws;
    struct ps5_shmmap_stats sm;

    lkl_dev_stats(&ds);
    lkl_net_stats(&ns);
    lkl_vec_stats_get(&vs);
    lkl_mm_stats(&ms);
    ps5_ptpool_stats_get(&ps);
    lkl_dev_gpu_stats(&gs);
    lkl_dev_snd_stats(&ss);                 /* zeros without a sound device */
    lkl_zero(&ws, sizeof(ws));
    lkl_zero(&sm, sizeof(sm));
    if (lkl_win_stats_get != 0)
        lkl_win_stats_get(&ws);
    if (ps5_ad_shmmap_stats != 0)
        ps5_ad_shmmap_stats(&sm);
    {
        ps5_u64 xb = 0, xm = 0, xf = 0;

        v->ram_live = v->ram_windows = v->ram_pt_pages = 0;
        ps5_ram_export_totals(&xb, &v->ram_live);
        ps5_ram_window_totals(&v->ram_windows, &v->ram_pt_pages);
        if (ps5_ram_export_ops != 0)
            ps5_ram_export_ops(&xm, &xf);
        v->ram_mib = xb >> 20;
        v->ram_maps = xm;
        v->ram_forgets = xf;
    }

    v->blk_rd_ops = ds.blk_read_ops;
    v->blk_rd_kib = ds.blk_read_bytes >> 10;
    v->blk_wr_ops = ds.blk_write_ops;
    v->blk_wr_kib = ds.blk_write_bytes >> 10;
    v->blk_flush = ds.blk_flush_ops;
    v->blk_err = ds.blk_errors;
    v->blk_errno = ds.blk_last_errno;
    v->blk_workers = ds.nworkers;
    v->net_tx_pkts = ds.net_tx_packets;
    v->net_live = ns.sockets_live;
    v->sys = vs.syscalls;
    v->flt = vs.page_faults;
    v->exc = vs.exceptions;
    v->sleep_eintr = vs.sleep_eintr;
    v->sleep_kills = vs.sleep_kills;
    v->tail_kills = vs.tail_kills;
    v->dead_exits = vs.dead_exits;
    v->mm_attached = ms.attached;
    v->mm_map_rw = ms.map_rw;
    v->mm_map_ro = ms.map_ro;
    v->mm_unmap = ms.unmap_calls;
    v->mm_prot = ms.protect_calls;
    v->mm_err = ms.errors;
    v->mm_shortage = ms.map_shortage;
    v->pt_free = ps.last_free;
    v->pt_min = ps.min_free;
    v->pt_refused = 0;                      /* the wire slot of the removed pool guard's refusal count: decoders read the gauge by position */
    v->gpu_req = gs.requests;
    v->gpu_err = gs.resp_err;
    v->gpu_ctx = gs.ctx_created;
    v->gpu_ctx_destroyed = gs.ctx_destroyed;
    v->gpu_ctx_live = gs.ctx_live;
    v->gpu_io = gs.io_errors;
    v->gpu_fences_sub = gs.fences_submitted;
    v->gpu_fences_done = gs.fences_completed;
    v->gpu_fences_pending = gs.fences_pending;
    v->gpu_blobs = gs.blobs_created;
    v->gpu_sc_frames = gs.sc_frames;
    v->win_imported = ws.imported;
    v->win_released = ws.released;
    v->win_refused = ws.refused;
    v->win_stuck = ws.unmap_stuck;
    v->win_mib = ws.bytes_live >> 20;
    v->win_slots = ws.slots_live;
    v->win_objs = ws.objs_live;
    v->shm_live = sm.live;
    v->shm_maps = sm.maps;
    v->shm_unmaps = sm.unmaps;
    v->shm_refused = sm.refused;
    v->snd_tx = ss.tx_buffers;
    v->snd_io_err = ss.io_errors;
}
