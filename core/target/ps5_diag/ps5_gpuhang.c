/*
 * ps5_gpuhang.c - see ps5_gpuhang.h.  10.60 GPU hang capture.  Position independent, no libc.
 *
 * Wave enumeration is amdgpu's/umr's for gfx10: gfx_v10_0_select_se_sh() writes GRBM_GFX_INDEX = SE<<16 | SA<<8 | INSTANCE; the SIMD is part of the INSTANCE (umr scan_waves.c
 * MANY_TO_INSTANCE(wgp, simd) = (simd & 3) | (wgp << 2); amdgpu gfx_v10_0_read_wave_data: "in gfx10 the SIMD_ID is specified as part of the INSTANCE field", SQ_IND_INDEX.SIMD_ID stays 0);
 * wave_read_ind() writes SQ_IND_INDEX = wave | (reg << 16) and reads SQ_IND_DATA; Navi1x has 20 wave slots per SIMD (umr scan_waves.c wave_limit); a slot is live when SQ_WAVE_STATUS.VALID
 * (bit 16) is set, or HALT (bit 13) is set and STATUS != 0xbebebeef (umr_scan_wave_slot).
 */
#include "ps5_gpuhang.h"
#include "../ps5/ps5_fw.h"

#define GH_HIDDEN __attribute__((visibility("hidden")))
extern int lkl_printf(const char *fmt, ...) GH_HIDDEN;

#define GH_FIRMWARE_1060   0x10600006ull
#define GH_MMIO_BASE_OFF   0x3a12538ull       /* kernel image offset of the qword holding the MMIO window's kernel VA */
#define GH_MMIO_BYTES      0x40000ull         /* every register below is inside the first 0x31000 bytes */
#define GH_VA_MIN          0xffff800000000000ull

/* Absolute dword offsets. */
#define R_GRBM_STATUS2     0x2002u
#define R_GRBM_STATUS      0x2004u
#define R_GRBM_STATUS_SE0  0x2005u
#define R_GRBM_STATUS_SE1  0x2006u
#define R_GRBM_STATUS3     0x2007u
#define R_GRBM_STATUS_SE2  0x200eu
#define R_GRBM_STATUS_SE3  0x200fu
#define R_CP_CPF_STATUS    0x2087u
#define R_CP_CPF_BUSY      0x2088u
#define R_CP_CPF_STALLED1  0x2089u
#define R_CP_STALLED_STAT3 0x219cu
#define R_CP_STALLED_STAT1 0x219du
#define R_CP_STALLED_STAT2 0x219eu
#define R_CP_BUSY_STAT     0x219fu
#define R_CP_STAT          0x21a0u
#define R_CP_ME_HDR_DUMP   0x21a1u
#define R_CP_PFP_HDR_DUMP  0x21a2u
#define R_CP_RB0_RPTR      0x21c0u
#define R_SQ_IND_INDEX     0x2378u
#define R_SQ_IND_DATA      0x2379u
#define R_SPI_DEBUG_BUSY   0x2450u
#define R_GCVM_FAULT_CNTL  0x2848u
#define R_GCVM_FAULT_STAT  0x284cu
#define R_GCVM_FAULT_ADDR_LO 0x284du
#define R_GCVM_FAULT_ADDR_HI 0x284eu
#define R_COMPUTE_PGM_LO   0x2e0cu
#define R_COMPUTE_PGM_HI   0x2e0du
#define R_CP_IB1_OFFSET    0xc092u
#define R_CP_IB2_OFFSET    0xc093u
#define R_CP_IB1_BASE_LO   0xc0ccu
#define R_CP_IB1_BASE_HI   0xc0cdu
#define R_CP_IB1_BUFSZ     0xc0ceu
#define R_CP_IB2_BASE_LO   0xc0cfu
#define R_CP_IB2_BASE_HI   0xc0d0u
#define R_CP_IB2_BUFSZ     0xc0d1u
#define R_GRBM_GFX_INDEX   0xc200u

#define GFX_INDEX_BROADCAST 0xe0000000u

/* SQ wave register indices (gfx10). */
#define W_STATUS    0x102u
#define W_TRAPSTS   0x103u
#define W_IB_STS    0x107u
#define W_PC_LO     0x108u
#define W_PC_HI     0x109u
#define W_INST_DW0  0x10au
#define W_IB_DBG1   0x10du
#define W_HW_ID1    0x117u
#define W_HW_ID2    0x118u
#define W_M0        0x27cu
#define W_EXEC_LO   0x27eu
#define W_EXEC_HI   0x27fu

#define WS_HALT     0x00002000u
#define WS_VALID    0x00010000u
#define WS_EMPTY    0xbebebeefu

#define GH_SE       2u
#define GH_SA       2u
#define GH_WGP      5u
#define GH_SIMD     4u
#define GH_WAVES    20u
#define GH_MAX_LINES 48u

#define GH_TSC_PER_MS       1596000ull               /* PS5 TSC ticks per ms (1.596 GHz, KNOWN_FACTS 32) */
#define GH_SAMPLE_TSC   (250ull * GH_TSC_PER_MS)
#define GH_HANG_TSC     (1500ull * GH_TSC_PER_MS)

struct gh_wave {
    ps5_u32 se, sa, inst, w, status, trapsts, ib_sts, ib_dbg1, inst_dw0, m0, hw1, hw2;
    ps5_u64 pc, exec;
};

struct gh_sample {
    ps5_u32 grbm, ib1_lo, ib1_hi, ib1_bufsz, ib1_off, me_hdr;
};

static ps5_u64 gh_text;
static int gh_installed;
static ps5_u64 gh_va_min = GH_VA_MIN;
static ps5_u64 gh_last_sample;                   /* TSC of the last sample (0 = none yet) */
static int gh_busy;                              /* one sampler at a time */
static int gh_have;                              /* gh_prev is valid */
static struct gh_sample gh_prev;
static ps5_u64 gh_changed;                       /* TSC when gh_prev last changed (or the GUI was last idle) */
static int gh_dumped;                            /* dumped for the current gh_prev; cleared when the values change */
static ps5_u32 gh_hangs;
static struct gh_wave gh_waves[GH_MAX_LINES];

static ps5_u64 gh_now_tsc(void)
{
    ps5_u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((ps5_u64)hi << 32) | lo;
}

static ps5_u32 gh_rd_mmio(ps5_u64 va)
{
    return *(const volatile ps5_u32 *)(unsigned long)va;
}

static void gh_wr_mmio(ps5_u64 va, ps5_u32 v)
{
    *(volatile ps5_u32 *)(unsigned long)va = v;
}

static ps5_u64 (*gh_clock)(void) = gh_now_tsc;
static ps5_u32 (*gh_rd32)(ps5_u64 va) = gh_rd_mmio;
static void (*gh_wr32)(ps5_u64 va, ps5_u32 v) = gh_wr_mmio;

void ps5_gpuhang_set_clock(ps5_u64 (*clock)(void))
{
    gh_clock = clock ? clock : gh_now_tsc;
}

void ps5_gpuhang_set_mmio(ps5_u32 (*rd)(ps5_u64 va), void (*wr)(ps5_u64 va, ps5_u32 v))
{
    gh_rd32 = rd ? rd : gh_rd_mmio;
    gh_wr32 = wr ? wr : gh_wr_mmio;
}

void ps5_gpuhang_set_va_min(ps5_u64 va_min)
{
    gh_va_min = va_min;
}

int ps5_gpuhang_install(const struct ps5_bases *b)
{
    if (ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE) != GH_FIRMWARE_1060) {
        lkl_printf("ps5: gpuhang: skipped (firmware %llx is not 10.60)\n", ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE));
        return 1;
    }
    gh_text = b->text;
    gh_have = 0;
    gh_dumped = 0;
    gh_last_sample = 0;
    __atomic_store_n(&gh_installed, 1, __ATOMIC_RELEASE);
    lkl_printf("ps5: gpuhang: installed (sample 250 ms, hang 1500 ms, mmio base slot at text+%llx)\n", GH_MMIO_BASE_OFF);
    return 0;
}

void ps5_gpuhang_remove(void)
{
    __atomic_store_n(&gh_installed, 0, __ATOMIC_RELEASE);
}

/* The MMIO window's kernel VA, or 0 when the slot is empty or not a plausible kernel pointer (nothing is read then). */
static ps5_u64 gh_mmio_base(void)
{
    ps5_u64 base = *(const volatile ps5_u64 *)(unsigned long)(gh_text + GH_MMIO_BASE_OFF);

    if (base == 0 || base < gh_va_min || (base & 3u) != 0 || base + GH_MMIO_BYTES < base)
        return 0;
    return base;
}

static ps5_u32 gh_rd(ps5_u64 base, ps5_u32 reg)
{
    return gh_rd32(base + 4ull * reg);
}

static void gh_wr(ps5_u64 base, ps5_u32 reg, ps5_u32 v)
{
    gh_wr32(base + 4ull * reg, v);
}

static ps5_u32 gh_wave_rd(ps5_u64 base, ps5_u32 wave, ps5_u32 reg)
{
    gh_wr(base, R_SQ_IND_INDEX, wave | (reg << 16));
    return gh_rd(base, R_SQ_IND_DATA);
}

static int gh_live(ps5_u32 status)
{
    return (status & WS_VALID) || ((status & WS_HALT) && status != WS_EMPTY);
}

static void gh_sample(ps5_u64 base, struct gh_sample *s)
{
    s->grbm = gh_rd(base, R_GRBM_STATUS);
    s->ib1_lo = gh_rd(base, R_CP_IB1_BASE_LO);
    s->ib1_hi = gh_rd(base, R_CP_IB1_BASE_HI);
    s->ib1_bufsz = gh_rd(base, R_CP_IB1_BUFSZ);
    s->ib1_off = gh_rd(base, R_CP_IB1_OFFSET);
    s->me_hdr = gh_rd(base, R_CP_ME_HDR_DUMP);
}

static int gh_same(const struct gh_sample *a, const struct gh_sample *b)
{
    return a->ib1_lo == b->ib1_lo && a->ib1_hi == b->ib1_hi && a->ib1_bufsz == b->ib1_bufsz && a->ib1_off == b->ib1_off && a->me_hdr == b->me_hdr;
}

static void gh_dump_regs(ps5_u64 base, ps5_u32 seq, ps5_u64 stuck_tsc)
{
    lkl_printf("ps5: gpuhang regs n=%u unchanged_ms=%llu grbm=%x grbm2=%x grbm3=%x se0=%x se1=%x se2=%x se3=%x spi_busy=%x\n", seq, stuck_tsc / GH_TSC_PER_MS,
               gh_rd(base, R_GRBM_STATUS), gh_rd(base, R_GRBM_STATUS2), gh_rd(base, R_GRBM_STATUS3), gh_rd(base, R_GRBM_STATUS_SE0), gh_rd(base, R_GRBM_STATUS_SE1),
               gh_rd(base, R_GRBM_STATUS_SE2), gh_rd(base, R_GRBM_STATUS_SE3), gh_rd(base, R_SPI_DEBUG_BUSY));
    lkl_printf("ps5: gpuhang regs cp_stat=%x cp_busy=%x stalled1=%x stalled2=%x stalled3=%x me_hdr=%x pfp_hdr=%x rb0_rptr=%x\n",
               gh_rd(base, R_CP_STAT), gh_rd(base, R_CP_BUSY_STAT), gh_rd(base, R_CP_STALLED_STAT1), gh_rd(base, R_CP_STALLED_STAT2), gh_rd(base, R_CP_STALLED_STAT3),
               gh_rd(base, R_CP_ME_HDR_DUMP), gh_rd(base, R_CP_PFP_HDR_DUMP), gh_rd(base, R_CP_RB0_RPTR));
    lkl_printf("ps5: gpuhang regs cpf_status=%x cpf_busy=%x cpf_stalled1=%x pgm=%x:%x\n", gh_rd(base, R_CP_CPF_STATUS), gh_rd(base, R_CP_CPF_BUSY), gh_rd(base, R_CP_CPF_STALLED1),
               gh_rd(base, R_COMPUTE_PGM_HI), gh_rd(base, R_COMPUTE_PGM_LO));
    lkl_printf("ps5: gpuhang regs ib1=%x:%x bufsz=%x off=%x ib2=%x:%x bufsz=%x off=%x\n", gh_rd(base, R_CP_IB1_BASE_HI), gh_rd(base, R_CP_IB1_BASE_LO), gh_rd(base, R_CP_IB1_BUFSZ),
               gh_rd(base, R_CP_IB1_OFFSET), gh_rd(base, R_CP_IB2_BASE_HI), gh_rd(base, R_CP_IB2_BASE_LO), gh_rd(base, R_CP_IB2_BUFSZ), gh_rd(base, R_CP_IB2_OFFSET));
    lkl_printf("ps5: gpuhang regs gcvm_fault_status=%x addr=%x:%x cntl=%x\n", gh_rd(base, R_GCVM_FAULT_STAT), gh_rd(base, R_GCVM_FAULT_ADDR_HI), gh_rd(base, R_GCVM_FAULT_ADDR_LO),
               gh_rd(base, R_GCVM_FAULT_CNTL));
}

static ps5_u64 gh_irq_save(void)
{
#ifdef PS5_HOST_TEST
    return 0;
#else
    ps5_u64 f;

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(f) : : "memory");
    return f;
#endif
}

static void gh_irq_restore(ps5_u64 f)
{
#ifdef PS5_HOST_TEST
    (void)f;
#else
    __asm__ volatile("pushq %0; popfq" : : "r"(f) : "memory", "cc");
#endif
}

/* Walk every SE/SA/WGP/SIMD/wave with interrupts off (GRBM_GFX_INDEX and SQ_IND_INDEX are global; nothing else on this CPU may touch them meanwhile), keep the first GH_MAX_LINES live waves,
 * restore GRBM_GFX_INDEX to broadcast, and only then print. */
static void gh_dump_waves(ps5_u64 base, ps5_u32 seq)
{
    ps5_u32 se, sa, wgp, simd, w, slots = 0, nonzero = 0, live = 0, kept = 0, i;
    const ps5_u64 flags = gh_irq_save();

    for (se = 0; se < GH_SE; se++)
        for (sa = 0; sa < GH_SA; sa++)
            for (wgp = 0; wgp < GH_WGP; wgp++)
                for (simd = 0; simd < GH_SIMD; simd++) {
                    const ps5_u32 inst = (simd & 3u) | (wgp << 2);

                    gh_wr(base, R_GRBM_GFX_INDEX, (se << 16) | (sa << 8) | inst);
                    for (w = 0; w < GH_WAVES; w++) {
                        const ps5_u32 status = gh_wave_rd(base, w, W_STATUS);
                        struct gh_wave *o;

                        slots++;
                        if (status != 0)
                            nonzero++;
                        if (!gh_live(status))
                            continue;
                        live++;
                        if (kept >= GH_MAX_LINES)
                            continue;
                        o = &gh_waves[kept++];
                        o->se = se;
                        o->sa = sa;
                        o->inst = inst;
                        o->w = w;
                        o->status = status;
                        o->pc = ((ps5_u64)gh_wave_rd(base, w, W_PC_HI) << 32) | gh_wave_rd(base, w, W_PC_LO);
                        o->exec = ((ps5_u64)gh_wave_rd(base, w, W_EXEC_HI) << 32) | gh_wave_rd(base, w, W_EXEC_LO);
                        o->hw1 = gh_wave_rd(base, w, W_HW_ID1);
                        o->hw2 = gh_wave_rd(base, w, W_HW_ID2);
                        o->trapsts = gh_wave_rd(base, w, W_TRAPSTS);
                        o->ib_sts = gh_wave_rd(base, w, W_IB_STS);
                        o->ib_dbg1 = gh_wave_rd(base, w, W_IB_DBG1);
                        o->inst_dw0 = gh_wave_rd(base, w, W_INST_DW0);
                        o->m0 = gh_wave_rd(base, w, W_M0);
                    }
                }
    gh_wr(base, R_GRBM_GFX_INDEX, GFX_INDEX_BROADCAST);
    gh_irq_restore(flags);
    for (i = 0; i < kept; i++) {
        const struct gh_wave *o = &gh_waves[i];

        lkl_printf("ps5: gpuhang wave se=%u sa=%u inst=%u w=%u status=%x pc=0x%llx exec=%llx hw1=%x hw2=%x trapsts=%x ib_sts=%x ib_dbg1=%x inst_dw0=%x m0=%x\n",
                   o->se, o->sa, o->inst, o->w, o->status, o->pc, o->exec, o->hw1, o->hw2, o->trapsts, o->ib_sts, o->ib_dbg1, o->inst_dw0, o->m0);
    }
    lkl_printf("ps5: gpuhang done n=%u slots=%u nonzero=%u live=%u printed=%u\n", seq, slots, nonzero, live, kept);
}

void ps5_gpuhang_poll(void)
{
    ps5_u64 now, base;
    struct gh_sample s;

    if (!__atomic_load_n(&gh_installed, __ATOMIC_ACQUIRE))
        return;
    now = gh_clock();
    if (gh_last_sample != 0 && now - gh_last_sample < GH_SAMPLE_TSC)
        return;
    if (__atomic_exchange_n(&gh_busy, 1, __ATOMIC_ACQUIRE))
        return;
    gh_last_sample = now ? now : 1;
    base = gh_mmio_base();
    if (base == 0)
        goto out;
    gh_sample(base, &s);
    if (!gh_have || !gh_same(&gh_prev, &s) || !(s.grbm & 0x80000000u) || !(gh_prev.grbm & 0x80000000u)) {   /* first sample, any movement, an idle GUI now or at the last sample: the clock restarts and the capture re-arms */
        gh_prev = s;
        gh_have = 1;
        gh_changed = now;
        gh_dumped = 0;
        goto out;
    }
    if (gh_dumped || now - gh_changed < GH_HANG_TSC)
        goto out;
    gh_dumped = 1;
    gh_dump_regs(base, ++gh_hangs, now - gh_changed);
    gh_dump_waves(base, gh_hangs);
out:
    __atomic_store_n(&gh_busy, 0, __ATOMIC_RELEASE);
}
