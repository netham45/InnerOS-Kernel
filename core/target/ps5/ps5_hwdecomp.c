/*
 * ps5_hwdecomp.c - see ps5_hwdecomp.h.  Position independent, no libc.  The kernel facts below are raw offsets of kernel_1060.bin, version locked like ps5_ampr_diag.c (docs/PS5_HWDECOMP.md has the
 * disassembly they were read from):
 *   0x6a5d20  a53io_decompress_kblocks(dst, 0, declen, src, 0, table, 0, 0, u32 *id)     the caller (0x39c0c4) passes dst = the decompressed-block cache, src = the compressed buffer
 *   0x6a5b10  a53io_decompress_block(dst, dst_cap, src, src_len, ring 0, u32 *id)          the caller (0xb8ca31) is devpfs
 *   0x6a90c0  a53io_wait_completion(id, u16 *status, u32 *result, int timeout_ms)          0 = wait for ever, -1 = poll, else milliseconds (cv timedwait on the request); frees the request on success
 * Each returns a positive errno.  A wait that times out leaves the request, and the buffers it names, with the A53.
 */
#include "ps5_hwdecomp.h"
#include <stddef.h>
#include "../ps5_hwdecomp/ps5_hwdecomp_lib.h"
#include "../ps5_hwdecomp/ps5_hwdecomp_samples.h"
#include "ps5_fw.h"
#include "lkl_keep.h"
#include "lkl_host.h"

extern int lkl_printf(const char *fmt, ...) LKL_HIDDEN;
extern unsigned long lkl_core_user_option(const char *key, unsigned long dflt) LKL_HIDDEN;
__attribute__((weak)) unsigned long lkl_core_user_option(const char *key, unsigned long dflt) { (void)key; return dflt; }   /* boot.c overrides it; host tests use this default */

#define HW_OFF_KBLOCKS 0x6a5d20u
#define HW_OFF_BLOCK   0x6a5b10u
#define HW_OFF_WAIT    0x6a90c0u
#define HW_M_WAITOK_ZERO 0x102                  /* malloc(9) M_WAITOK | M_ZERO (identical on every FreeBSD this kernel descends from) */
#define HW_NSAMPLES (sizeof(hd_samples) / sizeof(hd_samples[0]))

typedef int (*hw_kblocks_fn)(void *dst, ps5_u64 zero1, ps5_u64 declen, const void *src, ps5_u64 zero2, const hd_u64 *table, ps5_u64 zero3, ps5_u64 zero4, ps5_u32 *id);
typedef int (*hw_block_fn)(void *dst, ps5_u64 dst_cap, const void *src, ps5_u64 src_len, int ring, ps5_u32 *id);
typedef int (*hw_wait_fn)(ps5_u32 id, ps5_u16 *status, ps5_u32 *result, int timeout_ms);

static struct {
    ps5_u64 text;               /* 0 when the offsets do not belong to this kernel */
    const char *skip;           /* why, for the result line */
    ps5_u32 started;
    ps5_u32 stop_word;          /* only ever waited on: the delay's sleep */
    void *region;               /* the wired buffers (freed again unless a timeout left them to the A53) */
} hw;

static struct hd_result res;
static hd_u32 lat[HD_LOOP_ITERS];

/* The first bytes of each function in kernel_1060.bin, checked at bind: the offsets are read as code only on the kernel they were taken from. */
static const struct { ps5_u32 off; ps5_u8 bytes[17]; } hw_proto[] = {
    { HW_OFF_KBLOCKS, { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x38 } },
    { HW_OFF_BLOCK,   { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x48 } },
    { HW_OFF_WAIT,    { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x20, 0x4c, 0x8d } },
};

void ps5_hwdecomp_bind(const struct ps5_bases *bases)
{
    unsigned i, k;

    hw.text = 0;
    hw.skip = "not-10.60";
    if (!bases || (bases->text >> 48) != 0xffff)
        return;
    if (ps5_fw(PS5_FW_PS5_FUNC_TDFIND) != 0xb8a5a0 || ps5_fw(PS5_FW_PS5_OFF_PROC_P570) != 0x570 ||
        ps5_fw(PS5_FW_PS5_OFF_PROC_LOCK_WORD) != 0x148 || ps5_fw(PS5_FW_KABI_OFFSET_PROC_P_PID) != 0xbc ||
        ps5_fw(PS5_FW_KABI_OFFSET_THREAD_TD_PROC) != 8)
        return;
    for (i = 0; i < sizeof(hw_proto) / sizeof(hw_proto[0]); i++) {
        const volatile ps5_u8 *p = (const volatile ps5_u8 *)(ps5_u64)(bases->text + hw_proto[i].off);

        for (k = 0; k < sizeof(hw_proto[i].bytes); k++)
            if (p[k] != hw_proto[i].bytes[k]) {
                hw.skip = "prologue";
                return;
            }
    }
    hw.text = bases->text;
    hw.skip = 0;
}

/* ---- the hd_ops ---- */
static int op_submit_k(void *ctx, void *dst, hd_u32 declen, const void *src, const hd_u64 *table, hd_u32 *id)
{
    ps5_u32 rid = 0;
    int rc;

    (void)ctx;
    rc = ((hw_kblocks_fn)(ps5_u64)(hw.text + HW_OFF_KBLOCKS))(dst, 0, declen, src, 0, table, 0, 0, &rid);
    *id = rid;
    return rc;
}

static int op_submit_b(void *ctx, void *dst, hd_u32 dst_cap, const void *src, hd_u32 src_len, hd_u32 *id)
{
    ps5_u32 rid = 0;
    int rc;

    (void)ctx;
    rc = ((hw_block_fn)(ps5_u64)(hw.text + HW_OFF_BLOCK))(dst, dst_cap, src, src_len, 0, &rid);
    *id = rid;
    return rc;
}

static int op_wait(void *ctx, hd_u32 id, hd_u16 *status, hd_u32 *result, int timeout_ms)
{
    ps5_u16 st = 0;
    ps5_u32 rs = 0;
    int rc;

    (void)ctx;
    rc = ((hw_wait_fn)(ps5_u64)(hw.text + HW_OFF_WAIT))(id, &st, &rs, timeout_ms);
    *status = st;
    *result = rs;
    return rc;
}

static hd_u64 op_now_ns(void *ctx)
{
    struct { long long sec, nsec; } ts = { 0, 0 };

    (void)ctx;
    lki->nanouptime(&ts);
    return (hd_u64)ts.sec * 1000000000ull + (hd_u64)ts.nsec;
}

static void *op_alloc(void *ctx, hd_u64 bytes)
{
    (void)ctx;
    hw.region = lki->malloc((lki_ulong)bytes, lki->m_lkl, HW_M_WAITOK_ZERO);
    return hw.region;
}

/* ---- the one result line ---- */
static char out_char(unsigned o)
{
    static const char c[] = "+dswxtg.";

    return o < 8 ? c[o] : '?';
}

static void report(void)
{
    static const char *const state[] = { "ok", "no-framing", "timeout", "no-memory", "bad-sample", "budget", "loop-fail" };
    char att[HD_MAX_ATTEMPTS * 5 + 1], smp[HD_MAX_SAMPLES + 1];
    unsigned i, n = 0;

    for (i = 0; i < res.nattempts && i < HD_MAX_ATTEMPTS; i++) {
        att[n++] = res.att[i].api == HD_API_K ? 'K' : 'B';
        att[n++] = res.att[i].src == HD_SRC_BODY ? 'b' : res.att[i].src == HD_SRC_CHUNK ? 'c' : 'f';
        att[n++] = (char)('0' + res.att[i].var);
        att[n++] = out_char(res.att[i].outcome);
        att[n++] = ' ';
    }
    if (n)
        n--;
    att[n] = 0;
    for (i = 0; i < res.nsamples && i < HD_MAX_SAMPLES; i++)
        smp[i] = out_char(res.sample_out[i]);
    smp[i] = 0;
    lkl_printf("ps5: hwdecomp result=%s att=%s win=%s%c var1=%c smp=%s match=%u/%u iters=%u q4_iters=%u lat_us=%u/%u/%u/%u mibps=%u q4_mibps=%u fail=%c@%u leaked=%u\n",
               res.state < 7 ? state[res.state] : "?", n ? att : "-",
               res.have_winner ? (res.win_api == HD_API_K ? "K" : "B") : "-",
               res.have_winner ? (res.win_src == HD_SRC_BODY ? 'b' : res.win_src == HD_SRC_CHUNK ? 'c' : 'f') : '-',
               res.win_var1 == 0xff ? '-' : (char)('0' + res.win_var1), smp, res.matched, res.nsamples, res.iters, res.q_iters,
               res.min_us, res.p50_us, res.p99_us, res.max_us, res.mibps, res.mibps_q,
               res.state == HD_ST_LOOP_FAIL || res.state == HD_ST_TIMEOUT ? out_char(res.fail_out) : '-', res.fail_iter, res.leaked);
}

static void experiment(void)
{
    static const struct hd_ops ops = { 0, op_submit_k, op_submit_b, op_wait, op_now_ns, op_alloc };

    if (!hw.text) {
        lkl_printf("ps5: hwdecomp result=skipped:%s\n", hw.skip ? hw.skip : "unbound");
        return;
    }
    lkl_printf("ps5: hwdecomp start: %u real Kraken blocks, waits bounded to %u ms, stops at the first timeout (risk: the A53 ring is shared with the SSD; ps5_hwdecomp.h)\n",
               (unsigned)HW_NSAMPLES, (unsigned)HD_WAIT_MS);
    hd_experiment(&ops, hd_samples, (unsigned)HW_NSAMPLES, lat, &res);
    report();
    if (hw.region && !res.leaked)
        lki->free(hw.region, lki->m_lkl);
    hw.region = 0;
}

static void hw_main(void *arg)
{
    ps5_u32 waited;

    (void)arg;
    lkl_core_host_ops.thread_detach();
    for (waited = 0; waited < HWDECOMP_DELAY_MS; waited += 500) {
        (void)lkl_host_wait_ms(&hw.stop_word, 0, 500);
        if (lkl_ld32(&lkl_keep.state) != LKL_STATE_RUNNING)
            return;                             /* the guest stopped before the delay ran out: say nothing */
    }
    experiment();
}

void ps5_hwdecomp_boot(void)
{
    if (!lkl_core_user_option("ps5_hwdecomp", 0))
        return;
    if (__atomic_exchange_n(&hw.started, 1, __ATOMIC_SEQ_CST))
        return;                                 /* once per core load */
    if (!lkl_ld32(&lkl_keep.host_up) || lkl_core_host_ops.thread_create == NULL) {
        lkl_printf("ps5: hwdecomp result=skipped:no-host\n");
        return;
    }
    if (!lkl_core_host_ops.thread_create(hw_main, NULL))
        lkl_printf("ps5: hwdecomp result=skipped:thread\n");
}
