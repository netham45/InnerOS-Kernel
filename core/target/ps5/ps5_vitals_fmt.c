/* The `pf core vit` line formatter (pure: no core headers, so tests/ps5_vitals_host.c compiles it alone).  See ps5_vitals.h. */
#include "ps5_vitals.h"
#include "lkl_keep.h"

extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) LKL_HIDDEN;

#define LU(x) ((unsigned long long)(x))

/* One line, fixed field order (pfhb.py and pfview parse it by name):
 *   pf core vit k=<seq> tsc=<tsc> dt=<us since the previous line>
 *     blk=r<ops>/<KiB>,w<ops>/<KiB>,f<flushes>,e<errors>,x<last errno>,t<io workers>
 *     net=tx<packets>,l<live sockets>
 *     vec=s<syscalls>,f<page faults>,x<exceptions>,se<sleep eintr>,sk<sleep kills>,tk<tail kills>,de<dead exits>
 *     mm=a<attached>,rw<map rw>,ro<map ro>,u<unmap calls>,p<protect calls>,e<errors>,sh<shortage>
 *     pt=f<last free>,m<min free>,r<refused>
 *     gpu=q<requests>,e<resp errors>,c<ctx created>,d<ctx destroyed>,l<ctx live>,io<io errors>,fs<fences submitted>,fd<done>,fp<pending>,b<blobs>,sf<scanout frames>
 *     win=s<slots live>,m<MiB live>,i<imported>,r<released>,f<refused>,k<unmap stuck>,o<objects live>        zero-copy window imports (core/bridge/window.c)
 *     ram=x<live exports>,m<MiB exported>,w<windows>,p<window page-table pages>,mp<exports mapped>,un<exports forgotten>    guest RAM in the compositor's page tables (ps5_ram.c)
 *     shm=l<live>,m<maps>,u<unmaps>,r<refused>                                                              kernel_map mappings of guest memory (ps5_ad_shmmap.c)
 *     snd=tx<buffers>,e<io errors>
 * Cumulative since the core loaded; the reader subtracts.  About 420 bytes of labels plus the digits: 800 with ten-digit counters, under the 1100-byte carry of
 * the frontend's gasp reader and the 1200-byte datagram. */
int ps5_vitals_format(char *buf, unsigned long len, const struct ps5_vitals *v, unsigned long long seq, unsigned long long tsc, unsigned long long dt_us)
{
    int n;

    if (!buf || !v || len < 64)
        return 0;
    n = host_snprintf(buf, len,
        "\npf core vit k=%llu tsc=%llu dt=%llu"
        " blk=r%llu/%llu,w%llu/%llu,f%llu,e%llu,x%u,t%u"
        " net=tx%llu,l%u"
        " vec=s%llu,f%llu,x%llu,se%llu,sk%llu,tk%llu,de%llu"
        " mm=a%llu,rw%llu,ro%llu,u%llu,p%llu,e%llu,sh%llu"
        " pt=f%u,m%u,r%u"
        " gpu=q%llu,e%llu,c%llu,d%llu,l%u,io%llu,fs%llu,fd%llu,fp%u,b%llu,sf%u"
        " win=s%u,m%llu,i%llu,r%llu,f%llu,k%llu,o%u"
        " ram=x%u,m%llu,w%u,p%u,mp%llu,un%llu"
        " shm=l%u,m%u,u%u,r%u"
        " snd=tx%llu,e%llu\n",
        LU(seq), LU(tsc), LU(dt_us),
        LU(v->blk_rd_ops), LU(v->blk_rd_kib), LU(v->blk_wr_ops), LU(v->blk_wr_kib), LU(v->blk_flush), LU(v->blk_err), v->blk_errno, v->blk_workers,
        LU(v->net_tx_pkts), v->net_live,
        LU(v->sys), LU(v->flt), LU(v->exc), LU(v->sleep_eintr), LU(v->sleep_kills), LU(v->tail_kills), LU(v->dead_exits),
        LU(v->mm_attached), LU(v->mm_map_rw), LU(v->mm_map_ro), LU(v->mm_unmap), LU(v->mm_prot), LU(v->mm_err), LU(v->mm_shortage),
        v->pt_free, v->pt_min, v->pt_refused,
        LU(v->gpu_req), LU(v->gpu_err), LU(v->gpu_ctx), LU(v->gpu_ctx_destroyed), v->gpu_ctx_live, LU(v->gpu_io), LU(v->gpu_fences_sub), LU(v->gpu_fences_done),
        v->gpu_fences_pending, LU(v->gpu_blobs), v->gpu_sc_frames,
        v->win_slots, LU(v->win_mib), LU(v->win_imported), LU(v->win_released), LU(v->win_refused), LU(v->win_stuck), v->win_objs,
        v->ram_live, LU(v->ram_mib), v->ram_windows, v->ram_pt_pages, LU(v->ram_maps), LU(v->ram_forgets),
        v->shm_live, v->shm_maps, v->shm_unmaps, v->shm_refused,
        LU(v->snd_tx), LU(v->snd_io_err));
    if (n <= 0 || (unsigned long)n >= len)
        return 0;
    return n;
}

void ps5_gauge_from_vitals(struct ps5_gauge *g, const struct ps5_vitals *v)
{
    g->pt_free = v->pt_free;
    g->pt_min = v->pt_min;
    g->pt_refused = v->pt_refused;
    g->mm_shortage = (unsigned)v->mm_shortage;
    g->gpu_ctx_live = v->gpu_ctx_live;
    g->gpu_fences_pending = v->gpu_fences_pending;
    g->net_live = v->net_live;
    g->blk_workers = v->blk_workers;
}

void ps5_gauge_pack(const struct ps5_gauge *g, unsigned set, unsigned phase, unsigned long long w, unsigned long long *a, unsigned long long *b, unsigned long long *c)
{
    *a = (set & 0xffu) | ((unsigned long long)(phase & 1u) << 8) | ((w & 0xffffffffull) << 32);
    if (set == 0) {
        *b = (unsigned long long)g->pt_free | ((unsigned long long)g->pt_min << 32);
        *c = (unsigned long long)g->pt_refused | ((unsigned long long)g->mm_shortage << 32);
    } else {
        *b = (unsigned long long)g->gpu_ctx_live | ((unsigned long long)g->gpu_fences_pending << 32);
        *c = (unsigned long long)g->net_live | ((unsigned long long)g->blk_workers << 32);
    }
}

int ps5_gauge_format(char *buf, unsigned long len, const struct ps5_gauge *g)
{
    int n;

    if (!buf || !g || len < 16)
        return 0;
    n = host_snprintf(buf, len, " gg=%u/%u/%u/%u/%u/%u/%u/%u", g->pt_free, g->pt_min, g->pt_refused, g->mm_shortage, g->gpu_ctx_live, g->gpu_fences_pending,
                      g->net_live, g->blk_workers);
    if (n <= 0 || (unsigned long)n >= len)
        return 0;
    return n;
}
