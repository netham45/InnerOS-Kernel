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
#include "../ps5/ps5_risk.h"

#define GH_HIDDEN __attribute__((visibility("hidden")))
extern int lkl_printf(const char *fmt, ...) GH_HIDDEN;
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) GH_HIDDEN;

#define GH_FIRMWARE_1060   0x10600006ull
#define GH_MMIO_BASE_OFF   0x3a12538ull       /* kernel image offset of the qword holding the MMIO window's kernel VA */
#define GH_MMIO_BYTES      0x40000ull         /* every register below is inside the first 0x31000 bytes */
#define GH_VA_MIN          0xffff800000000000ull
#define GH_MTX_OFF         0x3a124a0ull       /* the spin mutex every Sony GC register accessor takes: rreg 0x9e5eb0, wreg 0x9e6d20, the banked/indirect ones (GRBM_GFX_INDEX 0x30800), ~80 sites 0x9e5659..0x9f6xxx */
#define GH_MTX_LOCK_OFF    0x4ef3b0ull        /* __mtx_lock_spin_flags(mtx, opts, file, line) as Sony's accessors call it (opts = file = line = 0) */
#define GH_MTX_UNLOCK_OFF  0x4ef760ull        /* __mtx_unlock_spin_flags(mtx, opts, file, line) */
#define GH_FN_PROLOGUE     0xe5894855u        /* push %rbp; mov %rsp,%rbp: the first four bytes of both functions in the 10.60 image */

/* Kernel statics of firmware 10.60 read by the heartbeat report (offsets from the kernel image base, from kernel_1060.bin: the gc driver's own debug dump "Dumping ACV info" at 0x3ebfd0,
 * gc_reset at 0x733120, own_gfx_ring at 0x90ce40, the GPU protection fault handler at 0x3723a0).  All of them lie inside the image, so no pointer from them is followed except the gc softc,
 * which must itself be inside the image (it is the static object at 0x37c4590). */
#define GC_IMAGE_BYTES     0x3c8c000ull       /* size of kernel_1060.bin */
#define GC_OFF_SC_SLOT     0x39dde00ull       /* qword: &gc softc */
#define GC_OFF_RESET_COUNT 0x3393140ull       /* u32: "GPU ResetCount: Since boot" */
#define GC_OFF_RESET_ACTIVE 0x38058a4ull      /* u32: 1 from "GPU reset sequence starts" to "ends" */
#define GC_OFF_IRQ_A       0x3388f38ull       /* u32 x3 at +0, +8, +16: interrupts, completions, page faults since boot, ring set A (the "Process" baselines are 4 bytes below each) */
#define GC_OFF_IRQ_B       0x3393090ull       /* the same three for ring set B */
#define GC_OFF_FAULT_TEXT  0x3324ab0ull       /* 128-byte buffer the GPU protection fault handler formats its last "# GPU Protection fault ..." / "# reason: ..., Protection fault addr(VA): ..." line into */
#define GC_FAULT_TEXT_LEN  128u
#define GC_SC_OWNER        0x41288ull         /* softc: the gc context that owns the gfx ring (qword), its pid at +0x41290 (u32); +0x41294 = ownership scheme enabled (u32) */
#define GC_SC_OWNER_PID    0x41290ull
#define GC_SC_OWNER_ON     0x41294ull
#define GC_SC_WAITERS      0x412a8ull         /* queue of contexts sleeping in own_gfx_ring (qword, head) */
#define GC_SC_USER         0x412b8ull         /* the gc context the ring is granted to now (qword); another process's context here makes SubmitDcb sleep 10 s per try */
#define GC_SC_DISOWNS      0x412c0ull         /* u32, counts releases of the ring */
#define GC_SC_SUSPEND_TRIES 0x4116cull        /* u32: failed attempts to suspend the title's GPU work ("Can't suspend pid:%d. submitDone() is not called", 0x37d0e0); at 0x579 = 1401 the GPU exception is raised */
#define GC_REPORT_QUIET_TSC (5000ull * 1596000ull)   /* a quiet GPU is reported every 5 s ... */
#define GC_REPORT_BUSY_TSC  (1000ull * 1596000ull)   /* ... a busy one every second, either at once when a counter, the ring owner or the fault text changed */
#define GC_LINE            480u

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
#define R_SQ_CMD           0x237bu     /* 0x1260 + mmSQ_CMD 0x111b (gc_10_1_0_offset.h) */
#define R_TA_STATUS        0x2548u     /* 0x1260 + mmTA_STATUS 0x12e8 */
#define R_TCP_STATUS       0x2b01u     /* + mmTCP_STATUS 0x18a1 */
#define R_TCP_UTCL0_STATUS 0x32b7u     /* + mmTCP_UTCL0_STATUS 0x2057: bit0 FAULT_DETECTED, bit1 RETRY_DETECTED, bit2 PRT_DETECTED (Sony's own dump reads it too) */
#define R_RMI_UTCL1_STATUS 0x2797u     /* + mmRMI_UTCL1_STATUS 0x1537: the same three bits */
#define R_GCVM_L2_STATUS   0x2843u     /* + mmGCVM_L2_STATUS 0x15e3: bit0 L2_BUSY, bit1 CONTEXT_DOMAIN_BUSY */
#define R_SQC_ICACHE_UTCL0 0x23d7u     /* + mmSQC_ICACHE_UTCL0_STATUS 0x1177 */
#define R_SQC_DCACHE_UTCL0 0x23d8u     /* + mmSQC_DCACHE_UTCL0_STATUS 0x1178 */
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

/* The GFX10 golden registers amdgpu programs and Sony's own table (kernel_1060.bin 0x1800860/0x1805000) leaves out or sets differently; gc_10_1_0 offsets (+0x1260).  DB_DEBUG bit 29 is
 * FORCE_MISS_IF_NOT_INFLIGHT, set by amdgpu's golden_settings_gc_10_1 (Navi10, 12, 14: `mmDB_DEBUG, 0x20000000, 0x20000000`) and golden_settings_gc_10_0_cyan_skillfish (GC 10.1.3, the chip the console's
 * fixed-function blocks are, `mmDB_DEBUG, 0xffffffff, 0x20000000`); Sony's table sets DB_DEBUG3/4 as amdgpu does but not DB_DEBUG. */
#define R_DB_DEBUG         0x260cu
#define R_DB_DEBUG2        0x260du
#define R_DB_DEBUG3        0x260eu
#define R_DB_DEBUG4        0x260fu
#define R_TA_CNTL_AUX      0x2542u
#define R_UTCL1_CTRL       0x27e8u
#define R_GE_FAST_CLKS     0x2248u
#define R_GE_PRIV_CONTROL  0x2264u
#define R_GFX_PIPE_CONTROL 0x226du
#define R_SQ_CONFIG        0x2300u
#define R_SX_DEBUG_1       0x2418u
#define R_SPI_CONFIG_CNTL_1 0x244fu
#define R_CB_HW_CONTROL_3  0x2683u
#define R_CB_HW_CONTROL_4  0x2682u
/* How Sony's kernel shares the shader array between the title's graphics pipe and HP3D (its compositor, ME0 pipe 1): the kernel's own register dump names SPI_WCL_PIPE_PERCENT_GFX, _HP3D and _CS0.._CS7 (the share of
 * wave launches each pipe may take) and the CP's per-queue priority; none of them is in the golden tables, so they are set by code and read here (gc_10_1_0: SPI_ARB_PRIORITY 0x1f60, SPI_ARB_CYCLES_0/1 0x1f61/2, SPI_WCL_PIPE_PERCENT_GFX
 * 0x1f67, _HP3D 0x1f68, _CS0.._CS7 0x1f69..0x1f70, each +0x1260). */
#define R_SPI_ARB_PRIORITY 0x31c0u
#define R_SPI_ARB_CYCLES_0 0x31c1u
#define R_SPI_ARB_CYCLES_1 0x31c2u
#define R_SPI_WCL_GFX      0x31c7u
#define R_SPI_WCL_HP3D     0x31c8u
#define R_SPI_WCL_CS0      0x31c9u
#define DB_DEBUG_FORCE_MISS_IF_NOT_INFLIGHT 0x20000000u

/* SQ_CMD (gc_10_1_0_sh_mask.h): CMD[3:0] 3 = kill, MODE[6:4] 1 = broadcast, CHECK_VMID bit 7, VM_ID[31:28] -- gfx_v10_0_ring_soft_recovery()'s value; SQ_WAVE_HW_ID2.VM_ID is bits 27:24. */
#define SQ_CMD_KILL_VMID(v) (0x3u | (1u << 4) | (1u << 7) | ((ps5_u32)(v) << 28))
#define HW_ID2_VM_ID(h)     (((h) >> 24) & 0xfu)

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
#define GH_SGPRS     16u                         /* SGPRs kept per live wave */

#define GH_TSC_PER_MS       1596000ull               /* PS5 TSC ticks per ms (1.596 GHz, KNOWN_FACTS 32) */
#define GH_SAMPLE_TSC   (250ull * GH_TSC_PER_MS)
#define GH_HANG_TSC     (1500ull * GH_TSC_PER_MS)
/* The job timeout of the soft recovery: the command processor's position has not moved for this long with the GUI busy.  amdgpu's counterpart is the drm_sched job timeout, `lockup_timeout`
 * (default 10 s for gfx, a module parameter); it is shorter here because Sony's UI shares the graphics pipeline with a job that never ends.  It is longer than GH_HANG_TSC, so the one-shot
 * capture has always been written before the first wave is killed.  One burst is amdgpu_ring_soft_recovery()'s loop: SQ_CMD kills for at most 10 ms, ended by progress. */
#define GH_RECOVER_TSC      (2000ull * GH_TSC_PER_MS)
#define GH_SOFT_BURST_TSC   (10ull * GH_TSC_PER_MS)

struct gh_wave {
    ps5_u32 se, sa, inst, w, status, trapsts, ib_sts, ib_dbg1, inst_dw0, m0, hw1, hw2;
    ps5_u32 sgpr[GH_SGPRS];                      /* s0..s15 of the wave: the user-data SGPRs (descriptor set / push-constant / buffer base pointers) the shader addresses memory through */
    ps5_u64 pc, exec;
};

struct gh_sample {
    ps5_u32 grbm, ib1_lo, ib1_hi, ib1_bufsz, ib1_off, me_hdr, rptr;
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
static ps5_u32 gh_live_vmids;                    /* bit v: a live wave of VMID v at the dump of the current hang */
static ps5_u32 gh_rec_bursts, gh_rec_kills, gh_rec_vmid, gh_soft_recoveries;
static ps5_u64 gh_rec_start;                     /* TSC of the first burst of the current hang */
static int gh_rec_noted;                         /* "skipped" written for the current hang */
static struct gh_wave gh_waves[GH_MAX_LINES];
static int gh_golden_on = 1;                     /* tests turn the golden check off for the sections that count every register access */
static int gh_golden_done;                       /* the golden check ran (it needs an idle GUI and GRBM_GFX_INDEX in broadcast) */
static int gh_dbdbg_set;                         /* we set DB_DEBUG bit 29; gh_dbdbg_old is what the register held before */
static ps5_u32 gh_dbdbg_old;

static ps5_u64 gh_now_tsc(void)
{
    ps5_u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((ps5_u64)hi << 32) | lo;
}

/* Elapsed TSC ticks, 0 when @then is not in the past.  The timestamps are taken on whichever CPU runs a sampler (the guest's timer hook, the pf_gc thread), the TSCs of two CPUs are not
 * identical and a sampler reads its clock before it owns the sampler lock, so "now" can be a fraction of a millisecond older than the stamp another sampler stored.  The unsigned
 * difference then wraps to ~2^64: collect Warframe 20261218T082336Z printed `gpuhang regs n=1 unchanged_ms=11558110321873` (0.15 ms of skew), a "hang" of a GPU that was working (TA/TCP busy,
 * waves moving over six PCs), and the same wrap defeats the 250 ms rate limit and would start the soft recovery on a healthy job. */
static ps5_u64 gh_since(ps5_u64 now, ps5_u64 then)
{
    return now > then ? now - then : 0;
}

static ps5_u32 gh_rd_mmio(ps5_u64 va)
{
    return *(const volatile ps5_u32 *)(unsigned long)va;
}

static void gh_wr_mmio(ps5_u64 va, ps5_u32 v)
{
    *(volatile ps5_u32 *)(unsigned long)va = v;
}

/* The VMID the gc driver assigned to a context: the first qword of the context (the GC_IOCTL_DUMP handler at 0x7351ec prints `[ctx]` as "vmid:%ld"). */
static ps5_u64 gh_rd_ctx_vmid(ps5_u64 ctx)
{
    return *(const volatile ps5_u64 *)(unsigned long)ctx;
}

static ps5_u64 (*gh_clock)(void) = gh_now_tsc;
static ps5_u32 (*gh_rd32)(ps5_u64 va) = gh_rd_mmio;
static void (*gh_wr32)(ps5_u64 va, ps5_u32 v) = gh_wr_mmio;
static ps5_u64 (*gh_ctx_rd)(ps5_u64 ctx) = gh_rd_ctx_vmid;

/* Sony serialises every GC register access with one spin mutex, so the GRBM_GFX_INDEX selection of a banked access (select, access, back to broadcast) is atomic against all of its other register
 * traffic.  A sampler that writes GRBM_GFX_INDEX or SQ_CMD without that mutex lets a concurrent Sony write of a broadcast register land on the one selected SE/SA/WGP.  Host tests replace the pair. */
typedef void (*gh_mtx_fn)(ps5_u64 mtx, int opts, const char *file, int line);

static void gh_sony_lock(void)
{
    ((gh_mtx_fn)(unsigned long)(gh_text + GH_MTX_LOCK_OFF))(gh_text + GH_MTX_OFF, 0, 0, 0);
}

static void gh_sony_unlock(void)
{
    ((gh_mtx_fn)(unsigned long)(gh_text + GH_MTX_UNLOCK_OFF))(gh_text + GH_MTX_OFF, 0, 0, 0);
}

static void (*gh_lock)(void) = gh_sony_lock;
static void (*gh_unlock)(void) = gh_sony_unlock;

void ps5_gpuhang_set_lock(void (*lock)(void), void (*unlock)(void))
{
    gh_lock = lock ? lock : gh_sony_lock;
    gh_unlock = unlock ? unlock : gh_sony_unlock;
}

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

void ps5_gpuhang_set_ctx_reader(ps5_u64 (*rd)(ps5_u64 ctx))
{
    gh_ctx_rd = rd ? rd : gh_rd_ctx_vmid;
}

void ps5_gpuhang_set_golden(int on)
{
    gh_golden_on = on != 0;
}

int ps5_gpuhang_install(const struct ps5_bases *b)
{
    if (ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE) != GH_FIRMWARE_1060) {
        lkl_printf("ps5: gpuhang: skipped (firmware %llx is not 10.60)\n", ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE));
        return 1;
    }
    if (gh_lock == gh_sony_lock && (*(const volatile ps5_u32 *)(unsigned long)(b->text + GH_MTX_LOCK_OFF) != GH_FN_PROLOGUE ||
                                    *(const volatile ps5_u32 *)(unsigned long)(b->text + GH_MTX_UNLOCK_OFF) != GH_FN_PROLOGUE)) {
        lkl_printf("ps5: gpuhang: skipped (the spin mutex functions are not where the 10.60 image has them)\n");
        return 1;
    }
    gh_text = b->text;
    gh_have = 0;
    gh_dumped = 0;
    gh_last_sample = 0;
    gh_rec_bursts = gh_rec_kills = gh_rec_vmid = gh_soft_recoveries = 0;
    gh_rec_noted = 0;
    gh_live_vmids = 0;
    gh_golden_done = 0;
    gh_dbdbg_set = 0;
    __atomic_store_n(&gh_installed, 1, __ATOMIC_RELEASE);
    lkl_printf("ps5: gpuhang: installed (sample 250 ms, hang 1500 ms, mmio base slot at text+%llx)\n", GH_MMIO_BASE_OFF);
    return 0;
}

static void gh_golden_restore(void);

void ps5_gpuhang_remove(void)
{
    gh_golden_restore();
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

/* Once, at the first sample with the GUI idle and GRBM_GFX_INDEX in broadcast (the registers are global; amdgpu writes its golden registers on an idle GPU with the index in broadcast, and this does
 * not write the index): log the registers the golden tables set, then set DB_DEBUG.FORCE_MISS_IF_NOT_INFLIGHT the way golden_settings_gc_10_1 does, a read-modify-write of that one bit.  Left alone when
 * Sony's init already set it.  gh_golden_restore puts the register back at remove. */
static void gh_golden(ps5_u64 base)
{
    ps5_u32 db, rb;

    if (gh_rd(base, R_GRBM_GFX_INDEX) != GFX_INDEX_BROADCAST)
        return;
    db = gh_rd(base, R_DB_DEBUG);
    lkl_printf("ps5: gpuhang golden db_debug=%x db_debug2=%x db_debug3=%x db_debug4=%x ta_cntl_aux=%x utcl1_ctrl=%x ge_fast_clks=%x\n", db, gh_rd(base, R_DB_DEBUG2), gh_rd(base, R_DB_DEBUG3),
               gh_rd(base, R_DB_DEBUG4), gh_rd(base, R_TA_CNTL_AUX), gh_rd(base, R_UTCL1_CTRL), gh_rd(base, R_GE_FAST_CLKS));
    lkl_printf("ps5: gpuhang golden ge_priv=%x gfx_pipe=%x sq_config=%x sx_debug_1=%x spi_config_cntl_1=%x cb_hw_3=%x cb_hw_4=%x\n", gh_rd(base, R_GE_PRIV_CONTROL), gh_rd(base, R_GFX_PIPE_CONTROL),
               gh_rd(base, R_SQ_CONFIG), gh_rd(base, R_SX_DEBUG_1), gh_rd(base, R_SPI_CONFIG_CNTL_1), gh_rd(base, R_CB_HW_CONTROL_3), gh_rd(base, R_CB_HW_CONTROL_4));
    lkl_printf("ps5: gpuhang golden spi_arb_prio=%x arb_cyc0=%x arb_cyc1=%x wcl_gfx=%x wcl_hp3d=%x wcl_cs=%x/%x/%x/%x/%x/%x/%x/%x\n", gh_rd(base, R_SPI_ARB_PRIORITY), gh_rd(base, R_SPI_ARB_CYCLES_0),
               gh_rd(base, R_SPI_ARB_CYCLES_1), gh_rd(base, R_SPI_WCL_GFX), gh_rd(base, R_SPI_WCL_HP3D), gh_rd(base, R_SPI_WCL_CS0), gh_rd(base, R_SPI_WCL_CS0 + 1u),
               gh_rd(base, R_SPI_WCL_CS0 + 2u), gh_rd(base, R_SPI_WCL_CS0 + 3u), gh_rd(base, R_SPI_WCL_CS0 + 4u), gh_rd(base, R_SPI_WCL_CS0 + 5u), gh_rd(base, R_SPI_WCL_CS0 + 6u),
               gh_rd(base, R_SPI_WCL_CS0 + 7u));
    gh_golden_done = 1;
    {
        ps5_u32 idx;
        int wrote = 0;

        gh_lock();                                   /* the index check and the read-modify-write are one access sequence, under the mutex Sony's accessors take */
        idx = gh_rd(base, R_GRBM_GFX_INDEX);
        db = gh_rd(base, R_DB_DEBUG);
        rb = db;
        if (idx == GFX_INDEX_BROADCAST && !(db & DB_DEBUG_FORCE_MISS_IF_NOT_INFLIGHT)) {
            gh_wr(base, R_DB_DEBUG, db | DB_DEBUG_FORCE_MISS_IF_NOT_INFLIGHT);
            rb = gh_rd(base, R_DB_DEBUG);
            wrote = 1;
        }
        gh_unlock();
        if (idx != GFX_INDEX_BROADCAST) {
            lkl_printf("ps5: gpuhang golden db_debug left alone: GRBM_GFX_INDEX=%x\n", idx);
            return;
        }
        if (!wrote) {
            lkl_printf("ps5: gpuhang golden db_debug already has FORCE_MISS_IF_NOT_INFLIGHT\n");
            return;
        }
        if (rb & DB_DEBUG_FORCE_MISS_IF_NOT_INFLIGHT) {
            gh_dbdbg_old = db;
            gh_dbdbg_set = 1;
        }
        lkl_printf("ps5: gpuhang golden db_debug set old=%x new=%x read_back=%x%s\n", db, db | DB_DEBUG_FORCE_MISS_IF_NOT_INFLIGHT, rb, gh_dbdbg_set ? "" : " (not taken)");
    }
}

static void gh_golden_restore(void)
{
    ps5_u64 base;
    unsigned spin;

    if (!__atomic_load_n(&gh_installed, __ATOMIC_ACQUIRE) || !gh_dbdbg_set)
        return;
    for (spin = 0; __atomic_exchange_n(&gh_busy, 1, __ATOMIC_ACQUIRE); spin++)   /* a sampler runs for microseconds */
        if (spin > 1000000u)
            return;
    base = gh_mmio_base();
    if (base != 0) {
        ps5_u32 rb = 0;
        int restored = 0;

        gh_lock();
        if (gh_rd(base, R_GRBM_GFX_INDEX) == GFX_INDEX_BROADCAST && (gh_rd(base, R_DB_DEBUG) & DB_DEBUG_FORCE_MISS_IF_NOT_INFLIGHT)) {
            gh_wr(base, R_DB_DEBUG, gh_dbdbg_old);
            rb = gh_rd(base, R_DB_DEBUG);
            restored = 1;
        }
        gh_unlock();
        if (restored)
            lkl_printf("ps5: gpuhang golden db_debug restored to %x read_back=%x\n", gh_dbdbg_old, rb);
    }
    gh_dbdbg_set = 0;
    __atomic_store_n(&gh_busy, 0, __ATOMIC_RELEASE);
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

/* Sony's "GPU reset sequence" flag (1 from "GPU reset sequence starts" to "ends"): amdgpu does no register access while a reset runs (amdgpu_device_skip_hw_access / no_hw_access), the GC block is
 * being reset under the reader; the samplers do the same. */
static int gh_reset_active(void)
{
    return *(const volatile ps5_u32 *)(unsigned long)(gh_text + GC_OFF_RESET_ACTIVE) != 0;
}

/* The registers of one sample; the caller holds Sony's GC register mutex. */
static void gh_sample_regs(ps5_u64 base, struct gh_sample *s)
{
    s->grbm = gh_rd(base, R_GRBM_STATUS);
    s->ib1_lo = gh_rd(base, R_CP_IB1_BASE_LO);
    s->ib1_hi = gh_rd(base, R_CP_IB1_BASE_HI);
    s->ib1_bufsz = gh_rd(base, R_CP_IB1_BUFSZ);
    s->ib1_off = gh_rd(base, R_CP_IB1_OFFSET);
    s->me_hdr = gh_rd(base, R_CP_ME_HDR_DUMP);
    s->rptr = gh_rd(base, R_CP_RB0_RPTR);
}

/* Every Sony GC register read takes the mutex (rreg 0x9e5eb0), so a sample is read between Sony's banked sequences, never inside one (GRBM_GFX_INDEX is broadcast whenever the mutex is free). */
static void gh_sample(ps5_u64 base, struct gh_sample *s)
{
    gh_lock();
    gh_sample_regs(base, s);
    gh_unlock();
}

static int gh_same(const struct gh_sample *a, const struct gh_sample *b)
{
    /* me_hdr is not compared: while a shader waits on a faulted page the CP's ME header dump keeps cycling through the draw packets (collect-pf95b: 3 h with the IB, its offset and the ring
     * pointer unchanged and me_hdr never twice the same at two samples), so counting it as "movement" re-armed the clock forever and the one-shot capture never fired in any stall. */
    return a->ib1_lo == b->ib1_lo && a->ib1_hi == b->ib1_hi && a->ib1_bufsz == b->ib1_bufsz && a->ib1_off == b->ib1_off && a->rptr == b->rptr;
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
    lkl_printf("ps5: gpuhang regs mem ta=%x tcp=%x tcp_utcl0=%x rmi_utcl1=%x gcvm_l2=%x sqc_i_utcl0=%x sqc_d_utcl0=%x\n", gh_rd(base, R_TA_STATUS), gh_rd(base, R_TCP_STATUS),
               gh_rd(base, R_TCP_UTCL0_STATUS), gh_rd(base, R_RMI_UTCL1_STATUS), gh_rd(base, R_GCVM_L2_STATUS), gh_rd(base, R_SQC_ICACHE_UTCL0), gh_rd(base, R_SQC_DCACHE_UTCL0));
}

/* One wave slot the way Sony's dbggc_wfdebug_read_sq_indirect_register does it (0x9bb060 -> the banked read at 0x9e6ec0): under the spin mutex every Sony GC register accessor takes, select the
 * instance in GRBM_GFX_INDEX, read through SQ_IND_INDEX/SQ_IND_DATA, put GRBM_GFX_INDEX back to broadcast (0xE0000000), unlock.  The index is broadcast whenever the mutex is free, so no Sony
 * access (a write of a broadcast register above all) lands on the one selected SE/SA/WGP, and the mutex's spinlock_enter keeps interrupts off on this CPU for the one slot.  @o is NULL for a
 * slot whose registers are not kept.  Returns SQ_WAVE_STATUS; *@hw2 is set for a live wave. */
static ps5_u32 gh_wave_slot(ps5_u64 base, ps5_u32 se, ps5_u32 sa, ps5_u32 inst, ps5_u32 w, struct gh_wave *o, ps5_u32 *hw2)
{
    ps5_u32 status;

    gh_lock();
    gh_wr(base, R_GRBM_GFX_INDEX, (se << 16) | (sa << 8) | inst);
    status = gh_wave_rd(base, w, W_STATUS);
    if (gh_live(status)) {
        *hw2 = gh_wave_rd(base, w, W_HW_ID2);
        if (o) {
            ps5_u32 r;

            o->pc = ((ps5_u64)gh_wave_rd(base, w, W_PC_HI) << 32) | gh_wave_rd(base, w, W_PC_LO);
            o->exec = ((ps5_u64)gh_wave_rd(base, w, W_EXEC_HI) << 32) | gh_wave_rd(base, w, W_EXEC_LO);
            o->hw1 = gh_wave_rd(base, w, W_HW_ID1);
            o->trapsts = gh_wave_rd(base, w, W_TRAPSTS);
            o->ib_sts = gh_wave_rd(base, w, W_IB_STS);
            o->ib_dbg1 = gh_wave_rd(base, w, W_IB_DBG1);
            o->inst_dw0 = gh_wave_rd(base, w, W_INST_DW0);
            o->m0 = gh_wave_rd(base, w, W_M0);
            for (r = 0; r < GH_SGPRS; r++)
                o->sgpr[r] = gh_wave_rd(base, w, 0x200u + r);   /* SQIND_WAVE_SGPRS_OFFSET: s<r> (M0 = 0x27c and EXEC = 0x27e above are s124 and s126) */
        }
    }
    gh_wr(base, R_GRBM_GFX_INDEX, GFX_INDEX_BROADCAST);
    gh_unlock();
    return status;
}

/* Walk every SE/SA/WGP/SIMD/wave one slot at a time (gh_wave_slot), keep the first GH_MAX_LINES live waves, and only then print (nothing is printed while the mutex is held). */
static void gh_dump_waves(ps5_u64 base, ps5_u32 seq)
{
    ps5_u32 se, sa, wgp, simd, w, slots = 0, nonzero = 0, live = 0, kept = 0, i, hw2 = 0, vmids = 0;

    for (se = 0; se < GH_SE; se++)
        for (sa = 0; sa < GH_SA; sa++)
            for (wgp = 0; wgp < GH_WGP; wgp++)
                for (simd = 0; simd < GH_SIMD; simd++) {
                    const ps5_u32 inst = (simd & 3u) | (wgp << 2);

                    for (w = 0; w < GH_WAVES; w++) {
                        struct gh_wave *o = kept < GH_MAX_LINES ? &gh_waves[kept] : 0;
                        const ps5_u32 status = gh_wave_slot(base, se, sa, inst, w, o, &hw2);

                        slots++;
                        if (status != 0)
                            nonzero++;
                        if (!gh_live(status))
                            continue;
                        live++;
                        vmids |= 1u << HW_ID2_VM_ID(hw2);
                        if (!o)
                            continue;
                        kept++;
                        o->se = se;
                        o->sa = sa;
                        o->inst = inst;
                        o->w = w;
                        o->status = status;
                        o->hw2 = hw2;
                    }
                }
    gh_live_vmids = vmids;
    for (i = 0; i < kept; i++) {
        const struct gh_wave *o = &gh_waves[i];

        lkl_printf("ps5: gpuhang wave se=%u sa=%u inst=%u w=%u status=%x pc=0x%llx exec=%llx hw1=%x hw2=%x trapsts=%x ib_sts=%x ib_dbg1=%x inst_dw0=%x m0=%x\n",
                   o->se, o->sa, o->inst, o->w, o->status, o->pc, o->exec, o->hw1, o->hw2, o->trapsts, o->ib_sts, o->ib_dbg1, o->inst_dw0, o->m0);
        lkl_printf("ps5: gpuhang sgpr se=%u sa=%u inst=%u w=%u s0=%x s1=%x s2=%x s3=%x s4=%x s5=%x s6=%x s7=%x\n", o->se, o->sa, o->inst, o->w,
                   o->sgpr[0], o->sgpr[1], o->sgpr[2], o->sgpr[3], o->sgpr[4], o->sgpr[5], o->sgpr[6], o->sgpr[7]);
        lkl_printf("ps5: gpuhang sgpr se=%u sa=%u inst=%u w=%u s8=%x s9=%x s10=%x s11=%x s12=%x s13=%x s14=%x s15=%x\n", o->se, o->sa, o->inst, o->w,
                   o->sgpr[8], o->sgpr[9], o->sgpr[10], o->sgpr[11], o->sgpr[12], o->sgpr[13], o->sgpr[14], o->sgpr[15]);
    }
    lkl_printf("ps5: gpuhang done n=%u slots=%u nonzero=%u live=%u printed=%u\n", seq, slots, nonzero, live, kept);
}

/* The VMID of the job on the graphics ring: the context the ring is granted to, else the one that owns it (softc +0x412b8 / +0x41288), read from the gc softc, a static object of the kernel
 * image.  0 when there is none or the context pointer or its VMID is not plausible (VMID 0 is the kernel's and is never a target; the hardware has 16). */
static ps5_u32 gh_job_vmid(void)
{
    ps5_u64 sc = *(const volatile ps5_u64 *)(unsigned long)(gh_text + GC_OFF_SC_SLOT), ctx, vmid;

    if (sc < gh_text || sc - gh_text >= GC_IMAGE_BYTES - GC_SC_DISOWNS - 4 || (sc & 7u) != 0)
        return 0;
    ctx = *(const volatile ps5_u64 *)(unsigned long)(sc + GC_SC_USER);
    if (ctx == 0)
        ctx = *(const volatile ps5_u64 *)(unsigned long)(sc + GC_SC_OWNER);
    if (ctx == 0 || ctx < gh_va_min || (ctx & 7u) != 0)
        return 0;
    vmid = gh_ctx_rd(ctx);
    return vmid >= 1 && vmid <= 15 ? (ps5_u32)vmid : 0;
}

/* A hang that had bursts ended (the CP moved or the GUI went idle): amdgpu's "ring timeout, but soft recovered" and its gpu_reset_counter increment. */
static void gh_rec_finish(ps5_u64 now)
{
    if (gh_rec_bursts != 0) {
        gh_soft_recoveries++;
        lkl_printf("ps5: gpuhang soft recovered n=%u vmid=%u bursts=%u kills=%u after_ms=%llu total=%u\n", gh_hangs, gh_rec_vmid, gh_rec_bursts, gh_rec_kills,
                   gh_since(now, gh_rec_start) / GH_TSC_PER_MS, gh_soft_recoveries);
    }
    gh_rec_bursts = 0;
    gh_rec_kills = 0;
    gh_rec_noted = 0;
    gh_live_vmids = 0;
}

/* gfx_v10_0_ring_soft_recovery() driven by amdgpu_ring_soft_recovery(): SQ_CMD kills every wave of the job's VMID (CHECK_VMID, broadcast) again and again for at most 10 ms, until the
 * command processor moves on; a draw or dispatch that has waves left launches them and the next kill takes them too.  The waves of every other VMID, Sony's compositor included, are not
 * touched.  The job's VMID must have a live wave in the dump of this hang.  A burst that does not end the hang is repeated at the next sample (amdgpu goes on to a GPU reset here; this
 * core has no reset to call).  GRBM_GFX_INDEX is put to broadcast for the write and the GUI is busy (the hang test), so the GFX block is not power gated: amdgpu's RLC safe mode is for that. */
static void gh_soft_recover(ps5_u64 base, ps5_u64 now)
{
    ps5_u32 vmid = gh_job_vmid(), cmd, kills = 0;
    ps5_u64 deadline;
    struct gh_sample s;
    int moved;

    if (vmid == 0 || !(gh_live_vmids & (1u << vmid))) {
        if (!gh_rec_noted) {
            gh_rec_noted = 1;
            lkl_printf("ps5: gpuhang recover n=%u skipped: job vmid=%u live_vmids=%x\n", gh_hangs, vmid, gh_live_vmids);
        }
        return;
    }
    if (gh_rec_bursts == 0) {
        gh_rec_vmid = vmid;
        gh_rec_start = now;
        lkl_printf("ps5: gpuhang recover n=%u vmid=%u live_vmids=%x unchanged_ms=%llu\n", gh_hangs, vmid, gh_live_vmids, gh_since(now, gh_changed) / GH_TSC_PER_MS);
    }
    cmd = SQ_CMD_KILL_VMID(vmid);
    deadline = gh_clock() + GH_SOFT_BURST_TSC;
    do {
        gh_lock();                                   /* the index put to broadcast and the SQ_CMD write are one sequence under Sony's GC register mutex */
        gh_wr(base, R_GRBM_GFX_INDEX, GFX_INDEX_BROADCAST);
        gh_wr(base, R_SQ_CMD, cmd);
        gh_unlock();
        kills++;
        gh_sample(base, &s);
        moved = !gh_same(&gh_prev, &s) || !(s.grbm & 0x80000000u);
    } while (!moved && gh_clock() < deadline);
    gh_rec_bursts++;
    gh_rec_kills += kills;
    if (moved) {
        const ps5_u64 t = gh_clock();

        gh_rec_finish(t);
        gh_prev = s;
        gh_changed = t;
        gh_dumped = 0;
    } else if ((gh_rec_bursts & 31u) == 0) {
        lkl_printf("ps5: gpuhang recover n=%u vmid=%u still stuck after bursts=%u kills=%u\n", gh_hangs, vmid, gh_rec_bursts, gh_rec_kills);
    }
}

void ps5_gpuhang_poll(void)
{
    ps5_u64 now, base;
    struct gh_sample s;

    if (!__atomic_load_n(&gh_installed, __ATOMIC_ACQUIRE))
        return;
    if (gh_reset_active())                                       /* no register access while Sony's GPU reset sequence runs */
        return;
    now = gh_clock();
    if (gh_last_sample != 0 && gh_since(now, gh_last_sample) < GH_SAMPLE_TSC)
        return;
    if (__atomic_exchange_n(&gh_busy, 1, __ATOMIC_ACQUIRE))
        return;
    gh_last_sample = now ? now : 1;
    base = gh_mmio_base();
    if (base == 0)
        goto out;
    gh_sample(base, &s);
    if (gh_golden_on && !gh_golden_done && !(s.grbm & 0x80000000u))
        gh_golden(base);
    if (!gh_have || !gh_same(&gh_prev, &s) || !(s.grbm & 0x80000000u) || !(gh_prev.grbm & 0x80000000u)) {   /* first sample, any movement, an idle GUI now or at the last sample: the clock restarts and the capture re-arms */
        gh_rec_finish(now);                                  /* the CP moved again: a hang that had bursts is a recovered one */
        gh_prev = s;
        gh_have = 1;
        gh_changed = now;
        gh_dumped = 0;
        goto out;
    }
    if (!gh_dumped) {
        if (gh_since(now, gh_changed) < GH_HANG_TSC)
            goto out;
        gh_dumped = 1;
        gh_dump_regs(base, ++gh_hangs, gh_since(now, gh_changed));
        gh_dump_waves(base, gh_hangs);
    }
    if (gh_since(now, gh_changed) >= GH_RECOVER_TSC)
        gh_soft_recover(base, now);
out:
    __atomic_store_n(&gh_busy, 0, __ATOMIC_RELEASE);
}

/* ---- the pf heartbeat thread's GPU line ---------------------------------------------------------------------------------------------------------------------------------------------
 * ps5_gpuhang_poll above runs from the guest's timer programming: a guest that is idle (every game thread asleep on a GPU fence) programs no timer, so the one-shot capture can stay silent in
 * exactly the hang it exists for (collect-pf95b: six GPU stalls, no `ps5: gpuhang regs` line).  ps5_gpuhang_report is called by the heartbeat thread, which needs neither the guest nor the lease.
 * It reads the CP/GRBM/GCVM registers through the same MMIO window and the gc driver's own bookkeeping out of kernel memory, writes one `pf core gc` line through `sink` (and a `msg=` line when
 * the fault text changes), and then lets ps5_gpuhang_poll run, so the wave dump needs no guest tick either.
 *   pf core gc k=<n> tsc=<tsc> mmio=<0|1> grbm=<GRBM_STATUS> cp_stat= me_hdr= pfp_hdr= ib1=<hi>:<lo>+<offset>/<bufsz> rb0_rptr= stalled1= gcvm=<status>@<addr hi>:<lo>
 *     rst=<GPU resets since boot>/<reset sequence active> irq=<A>/<B> cmpl=<A>/<B> pf=<page faults A>/<B> own=<owner ctx>/<owner pid>/<scheme on> use=<ctx the ring is granted to>
 *     wq=<first waiter> rel=<ring releases> susp=<suspend retries>
 * A busy GPU (grbm bit 31) whose ib1 stays put between lines is hung (me_hdr keeps cycling through draw packets in a stall, so it says nothing), moving ones are working, no bit 31 is idle; use= naming another process's context while cmpl= does not advance
 * is the ring held by someone else; pf=, rst= and msg= are the kernel's own fault bookkeeping.  A line is written when a counter, the ring owner or the fault text changed, else every
 * second while the GPU is busy and every 5 s while it is not. */
struct gc_state {
    ps5_u32 rst, rst_active, irq_a, cmpl_a, pf_a, irq_b, cmpl_b, pf_b, owner_pid, owner_on, disowns, text_hash, gcvm, susp;
    ps5_u64 owner, user, waiters;
};

static struct gc_state gc_prev;
static int gc_have;
static ps5_u64 gc_last_sample, gc_last_emit;
static ps5_u32 gc_seq;

/* A busy GPU whose interrupt and completion counters have not moved for GC_STALL_TSC is stalled: it is then sampled every 100 ms and every sample is
 * a line, so a stall that ends in a fault, a reset or a recovery shows the register state around it (the counters of a working GPU move every frame). */
#define GC_STALL_TSC        (1000ull * 1596000ull)
#define GC_STALL_SAMPLE_TSC (100ull * 1596000ull)
#define GC_REPORT_STALL_TSC (100ull * 1596000ull)
static ps5_u32 gc_prog_sum;
static ps5_u64 gc_last_progress;
static int gc_stalled;

static ps5_u32 gc_krd32(ps5_u64 off)
{
    return *(const volatile ps5_u32 *)(unsigned long)(gh_text + off);
}

static ps5_u64 gc_krd64(ps5_u64 off)
{
    return *(const volatile ps5_u64 *)(unsigned long)(gh_text + off);
}

/* The fault text (printable bytes up to the first NUL, `"` and control bytes as blanks) into @out (GC_FAULT_TEXT_LEN + 1 bytes); returns its FNV-1a hash. */
static ps5_u32 gc_fault_text(char *out)
{
    ps5_u32 h = 2166136261u;
    unsigned i;

    for (i = 0; i < GC_FAULT_TEXT_LEN; i++) {
        const ps5_u8 c = *(const volatile ps5_u8 *)(unsigned long)(gh_text + GC_OFF_FAULT_TEXT + i);

        if (c == 0)
            break;
        h = (h ^ c) * 16777619u;
        out[i] = (c >= 0x20 && c < 0x7f && c != '"') ? (char)c : ' ';
    }
    out[i] = 0;
    return h;
}

static void gc_save(const struct gc_state *s)
{
    gc_prev.rst = s->rst;
    gc_prev.rst_active = s->rst_active;
    gc_prev.irq_a = s->irq_a;
    gc_prev.cmpl_a = s->cmpl_a;
    gc_prev.pf_a = s->pf_a;
    gc_prev.irq_b = s->irq_b;
    gc_prev.cmpl_b = s->cmpl_b;
    gc_prev.pf_b = s->pf_b;
    gc_prev.owner_pid = s->owner_pid;
    gc_prev.owner_on = s->owner_on;
    gc_prev.disowns = s->disowns;
    gc_prev.susp = s->susp;
    gc_prev.text_hash = s->text_hash;
    gc_prev.gcvm = s->gcvm;
    gc_prev.owner = s->owner;
    gc_prev.user = s->user;
    gc_prev.waiters = s->waiters;
    gc_have = 1;
}

static int gc_differs(const struct gc_state *s)
{
    return !gc_have || s->rst != gc_prev.rst || s->rst_active != gc_prev.rst_active || s->irq_a != gc_prev.irq_a || s->cmpl_a != gc_prev.cmpl_a || s->pf_a != gc_prev.pf_a ||
           s->irq_b != gc_prev.irq_b || s->cmpl_b != gc_prev.cmpl_b || s->pf_b != gc_prev.pf_b || s->owner != gc_prev.owner || s->owner_pid != gc_prev.owner_pid ||
           s->user != gc_prev.user || s->waiters != gc_prev.waiters || s->text_hash != gc_prev.text_hash || s->gcvm != gc_prev.gcvm ||
           (s->susp == 0) != (gc_prev.susp == 0) || s->susp / 64u != gc_prev.susp / 64u;      /* the retry counter moves every 50 ms while a suspend is stuck: a line when it starts, ends or crosses a multiple of 64 */
}

static void gc_sink_line(void (*sink)(const char *s, int n), char *line, int n)
{
    if (n <= 0)
        return;
    if ((unsigned)n >= GC_LINE - 1)
        n = (int)GC_LINE - 2;
    line[n++] = '\n';
    sink(line, n);
}

unsigned ps5_gpuhang_report(void (*sink)(const char *s, int n))
{
    ps5_u64 now, base, sc;
    struct gc_state s;
    struct gh_sample cp;
    char text[GC_FAULT_TEXT_LEN + 1];
    char line[GC_LINE];
    ps5_u32 cp_stat = 0, pfp_hdr = 0, rptr = 0, stalled1 = 0, gcvm_lo = 0, gcvm_hi = 0;
    volatile ps5_u64 *risk;
    int busy, mmio;

    if (!sink || !__atomic_load_n(&gh_installed, __ATOMIC_ACQUIRE))
        return 0;
    now = gh_clock();
    if (gc_last_sample != 0 && gh_since(now, gc_last_sample) < (gc_stalled ? GC_STALL_SAMPLE_TSC : GH_SAMPLE_TSC))
        return 0;
    if (__atomic_exchange_n(&gh_busy, 1, __ATOMIC_ACQUIRE))
        return 0;
    gc_last_sample = now ? now : 1;

    s.rst = gc_krd32(GC_OFF_RESET_COUNT);
    s.rst_active = gc_krd32(GC_OFF_RESET_ACTIVE);
    s.irq_a = gc_krd32(GC_OFF_IRQ_A);
    s.cmpl_a = gc_krd32(GC_OFF_IRQ_A + 8);
    s.pf_a = gc_krd32(GC_OFF_IRQ_A + 16);
    s.irq_b = gc_krd32(GC_OFF_IRQ_B);
    s.cmpl_b = gc_krd32(GC_OFF_IRQ_B + 8);
    s.pf_b = gc_krd32(GC_OFF_IRQ_B + 16);
    s.text_hash = gc_fault_text(text);
    s.owner = 0;
    s.user = 0;
    s.waiters = 0;
    s.owner_pid = 0;
    s.owner_on = 0;
    s.disowns = 0;
    s.susp = 0;
    sc = gc_krd64(GC_OFF_SC_SLOT);
    if (sc >= gh_text && sc - gh_text < GC_IMAGE_BYTES - GC_SC_DISOWNS - 4 && (sc & 7u) == 0) {      /* the softc is a static object of the image: any other pointer is not followed */
        const ps5_u64 off = sc - gh_text;

        s.owner = gc_krd64(off + GC_SC_OWNER);
        s.owner_pid = gc_krd32(off + GC_SC_OWNER_PID);
        s.owner_on = gc_krd32(off + GC_SC_OWNER_ON);
        s.waiters = gc_krd64(off + GC_SC_WAITERS);
        s.user = gc_krd64(off + GC_SC_USER);
        s.disowns = gc_krd32(off + GC_SC_DISOWNS);
        s.susp = gc_krd32(off + GC_SC_SUSPEND_TRIES);
    }
    base = gh_mmio_base();
    mmio = base != 0 && !s.rst_active;                           /* no register access while Sony's GPU reset sequence runs */
    s.gcvm = 0;
    if (mmio) {
        gh_lock();                                               /* one access sequence under the mutex every Sony GC register accessor takes */
        risk = ps5_risk_begin(PS5_RISK_GPUREG);
        gh_sample_regs(base, &cp);
        cp_stat = gh_rd(base, R_CP_STAT);
        pfp_hdr = gh_rd(base, R_CP_PFP_HDR_DUMP);
        rptr = gh_rd(base, R_CP_RB0_RPTR);
        stalled1 = gh_rd(base, R_CP_STALLED_STAT1);
        s.gcvm = gh_rd(base, R_GCVM_FAULT_STAT);
        gcvm_lo = gh_rd(base, R_GCVM_FAULT_ADDR_LO);
        gcvm_hi = gh_rd(base, R_GCVM_FAULT_ADDR_HI);
        ps5_risk_end(risk);
        gh_unlock();
    } else {
        cp.grbm = 0;
        cp.ib1_lo = 0;
        cp.ib1_hi = 0;
        cp.ib1_bufsz = 0;
        cp.ib1_off = 0;
        cp.me_hdr = 0;
    }
    busy = (cp.grbm & 0x80000000u) != 0;
    if (gc_last_progress == 0 || s.irq_a + s.irq_b + s.cmpl_a + s.cmpl_b != gc_prog_sum) {
        gc_prog_sum = s.irq_a + s.irq_b + s.cmpl_a + s.cmpl_b;
        gc_last_progress = now ? now : 1;
    }
    gc_stalled = busy && gh_since(now, gc_last_progress) >= GC_STALL_TSC;
    if (gc_differs(&s) || gh_since(now, gc_last_emit) >= (gc_stalled ? GC_REPORT_STALL_TSC : busy ? GC_REPORT_BUSY_TSC : GC_REPORT_QUIET_TSC)) {
        const int msg = s.text_hash != gc_prev.text_hash && text[0] != 0;

        gc_sink_line(sink, line, host_snprintf(line, sizeof(line) - 1,
                     "pf core gc k=%u tsc=%llu mmio=%u grbm=%x cp_stat=%x me_hdr=%x pfp_hdr=%x ib1=%x:%x+%x/%x rb0_rptr=%x stalled1=%x gcvm=%x@%x:%x "
                     "rst=%u/%u irq=%u/%u cmpl=%u/%u pf=%u/%u own=%llx/%u/%u use=%llx wq=%llx rel=%u susp=%u",
                     ++gc_seq, now, (ps5_u32)mmio, cp.grbm, cp_stat, cp.me_hdr, pfp_hdr, cp.ib1_hi, cp.ib1_lo, cp.ib1_off, cp.ib1_bufsz, rptr, stalled1,
                     s.gcvm, gcvm_hi, gcvm_lo, s.rst, s.rst_active, s.irq_a, s.irq_b, s.cmpl_a, s.cmpl_b, s.pf_a, s.pf_b, s.owner, s.owner_pid, s.owner_on, s.user, s.waiters, s.disowns,
                     s.susp));
        if (msg)
            gc_sink_line(sink, line, host_snprintf(line, sizeof(line) - 1, "pf core gc k=%u msg=\"%s\"", gc_seq, text));
        gc_save(&s);
        gc_last_emit = now;
    }
    __atomic_store_n(&gh_busy, 0, __ATOMIC_RELEASE);
    ps5_gpuhang_poll();                                          /* the hang capture needs no guest tick either */
    return 1;
}
