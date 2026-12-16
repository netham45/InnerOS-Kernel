/* Host test of the `pf core vit` formatter (core/target/ps5/ps5_vitals_fmt.c): every field lands in its place, realistic 64-bit counters still fit the
 * frontend's 1100-byte gasp carry, a short buffer yields 0 and never overruns.  Build with tests/ps5_vitals_host.py. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps5_vitals_fmt.c"

int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ps5_vitals host failed: %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

int main(void)
{
    struct ps5_vitals v;
    char out[1400];
    int n;

    memset(&v, 0, sizeof(v));
    v.blk_rd_ops = 1; v.blk_rd_kib = 2; v.blk_wr_ops = 3; v.blk_wr_kib = 4; v.blk_flush = 5; v.blk_err = 6; v.blk_errno = 8; v.blk_workers = 9;
    v.net_tx_pkts = 10; v.net_live = 13;
    v.sys = 14; v.flt = 15; v.exc = 16; v.sleep_eintr = 20; v.sleep_kills = 21; v.tail_kills = 22; v.dead_exits = 23;
    v.mm_attached = 24; v.mm_map_rw = 25; v.mm_map_ro = 26; v.mm_unmap = 27; v.mm_prot = 28; v.mm_err = 29; v.mm_shortage = 30;
    v.pt_free = 31; v.pt_min = 32; v.pt_refused = 33;
    v.gpu_req = 34; v.gpu_err = 35; v.gpu_ctx = 36; v.gpu_ctx_destroyed = 37; v.gpu_ctx_live = 38; v.gpu_io = 39; v.gpu_fences_sub = 40; v.gpu_fences_done = 41;
    v.gpu_fences_pending = 42; v.gpu_blobs = 43; v.gpu_sc_frames = 45;
    v.win_slots = 48; v.win_mib = 49; v.win_imported = 50; v.win_released = 51; v.win_refused = 52; v.win_stuck = 53; v.win_objs = 54;
    v.shm_live = 55; v.shm_maps = 56; v.shm_unmaps = 57; v.shm_refused = 58;
    v.ram_live = 59; v.ram_mib = 60; v.ram_windows = 61; v.ram_pt_pages = 62; v.ram_maps = 63; v.ram_forgets = 64;
    v.snd_tx = 46; v.snd_io_err = 47;

    n = ps5_vitals_format(out, sizeof(out), &v, 7, 1000, 50000);
    CHECK(n > 0 && (unsigned long)n == strlen(out));
    CHECK(out[0] == '\n' && out[n - 1] == '\n');
    CHECK(strncmp(out, "\npf core vit k=7 tsc=1000 dt=50000 ", 35) == 0);
    CHECK(strstr(out, " blk=r1/2,w3/4,f5,e6,x8,t9 "));
    CHECK(strstr(out, " net=tx10,l13 "));
    CHECK(strstr(out, " vec=s14,f15,x16,se20,sk21,tk22,de23 "));
    CHECK(strstr(out, " mm=a24,rw25,ro26,u27,p28,e29,sh30 "));
    CHECK(strstr(out, " pt=f31,m32,r33 "));
    CHECK(strstr(out, " gpu=q34,e35,c36,d37,l38,io39,fs40,fd41,fp42,b43,sf45 "));
    CHECK(strstr(out, " win=s48,m49,i50,r51,f52,k53,o54 "));
    CHECK(strstr(out, " shm=l55,m56,u57,r58 "));
    CHECK(strstr(out, " ram=x59,m60,w61,p62,mp63,un64 "));
    CHECK(strstr(out, " snd=tx46,e47\n"));
    printf("SAMPLE %s", out + 1);           /* tests/ps5_vitals_host.py feeds this exact line to ps5/pf/pfhb.py's parser */

    /* counters of a console that has run for days: twelve digits for every 64-bit counter, ten for the 32-bit ones; the line must fit the gasp carry */
    {
        unsigned long long big = 999999999999ull;

        v.blk_rd_ops = v.blk_rd_kib = v.blk_wr_ops = v.blk_wr_kib = v.blk_flush = v.blk_err = big;
        v.net_tx_pkts = v.sys = v.flt = v.exc = v.sleep_eintr = v.sleep_kills = v.tail_kills = v.dead_exits = big;
        v.mm_attached = v.mm_map_rw = v.mm_map_ro = v.mm_unmap = v.mm_prot = v.mm_err = v.mm_shortage = big;
        v.gpu_req = v.gpu_err = v.gpu_ctx = v.gpu_ctx_destroyed = v.gpu_io = v.gpu_fences_sub = v.gpu_fences_done = v.gpu_blobs = big;
        v.win_mib = v.win_imported = v.win_released = v.win_refused = v.win_stuck = big;
        v.win_slots = v.win_objs = v.shm_live = v.shm_maps = v.shm_unmaps = v.shm_refused = 4294967295u;
        v.ram_mib = v.ram_maps = v.ram_forgets = big;
        v.ram_live = v.ram_windows = v.ram_pt_pages = 4294967295u;
        v.snd_tx = v.snd_io_err = big;
        v.blk_errno = v.blk_workers = v.net_live = v.pt_free = v.pt_min = v.pt_refused = 4294967295u;
        v.gpu_ctx_live = v.gpu_fences_pending = v.gpu_sc_frames = 4294967295u;
        n = ps5_vitals_format(out, sizeof(out), &v, big, big * 1000, big);
        CHECK(n > 0 && n < 1100);          /* the gasp carry is 1136 bytes */
    }

    /* a buffer that is too small yields 0 and writes at most len bytes */
    memset(out, 'x', sizeof(out));
    CHECK(ps5_vitals_format(out, 100, &v, 1, 1, 1) == 0);
    CHECK(out[100] == 'x');
    CHECK(ps5_vitals_format(out, 10, &v, 1, 1, 1) == 0);
    CHECK(ps5_vitals_format(NULL, 600, &v, 1, 1, 1) == 0);
    CHECK(ps5_vitals_format(out, 600, NULL, 1, 1, 1) == 0);

    /* INFRA_GAUGE: ps5_gauge_pack / ps5_gauge_format.  The Python side (tests/ps5_vitals_host.py) decodes the GAUGE and HBTAIL lines. */
    {
        struct ps5_vitals gv;
        struct ps5_gauge g;
        char tail[120];

        memset(&gv, 0, sizeof(gv));
        gv.pt_free = 101; gv.pt_min = 102; gv.pt_refused = 103; gv.mm_shortage = 0x100000004ull;   /* low 32 bits only */
        gv.gpu_ctx_live = 105; gv.gpu_fences_pending = 106; gv.net_live = 4294967295u; gv.blk_workers = 108;
        ps5_gauge_from_vitals(&g, &gv);
        CHECK(g.mm_shortage == 4 && g.net_live == 4294967295u);
        for (unsigned phase = 0; phase < 2; ++phase)
            for (unsigned set = 0; set < PS5_GAUGE_SETS; ++set) {
                unsigned long long a, b, c;

                ps5_gauge_pack(&g, set, phase, 0x123456789ull, &a, &b, &c);
                CHECK((a & 0xff) == set && ((a >> 8) & 1) == phase && (a >> 32) == 0x23456789ull);
                printf("GAUGE %llu %llu %llu\n", a, b, c);
            }
        n = ps5_gauge_format(tail, sizeof(tail), &g);
        CHECK(n > 0 && (unsigned long)n == strlen(tail) && tail[0] == ' ');
        printf("HBTAIL%s\n", tail);
        CHECK(ps5_gauge_format(tail, 20, &g) == 0);          /* too small: 0, no overrun */
        CHECK(ps5_gauge_format(NULL, 120, &g) == 0);
        memset(&gv, 0xff, sizeof(gv));
        ps5_gauge_from_vitals(&g, &gv);
        n = ps5_gauge_format(tail, sizeof(tail), &g);
        CHECK(n > 0 && n < 100);                               /* eight 10-digit values: the hb line keeps room for the lock words */
    }
    printf("ps5_vitals host: OK\n");
    return 0;
}
