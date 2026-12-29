/* Host test of core/target/ps5_diag/ps5_panicdump.c (+ the hook sites of ps5_panicdiag.c): FCRAM, kernel text/data, ICC, the mount list and the rescue thread are all faked.  The C file is included whole
 * so the tests can reach its statics.  Sections: 1 stage-1 content, 2 torn write at every byte, 3 wrong softc, 4 budget overflow, 5 recursion, 6 mode switch + hook sites, 7 GRACEFUL (stage-2
 * ordering, unmount order, status words), 8 GRACEFUL fallbacks, 9 the real pad machine code executed on the host (Linux x86-64: GS base, absolute stock targets mapped at their kernel offsets). */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "ps5_fw_golden.h"
#define PD_PAD_WANT_CODE 1
#include "../core/target/ps5_diag/ps5_panicdump.c"

#define IMAGE_BYTES 0x3c70000u
static uint8_t image[IMAGE_BYTES] __attribute__((aligned(4096)));
static uint8_t arena[2u << 20] __attribute__((aligned(4096)));
static uint8_t fcbuf[0x1000 + PDF_REGION_LEN + 0x1000] __attribute__((aligned(4096)));   /* canary pages around the 4 MiB region */
#define FCRAM (fcbuf + 0x1000)
static uint8_t refimg[PDF_REGION_LEN];
static uint8_t ring_small[0x40080];
static uint8_t ring_big[5u << 20];
static ps5_u32 ring_len, ring_ptr_big;
static char logbuf[1 << 16];
static unsigned syncs;

#undef assert
#define assert(x) do { if (!(x)) { fprintf(stderr, "%s:%d: assertion failed: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(logbuf);
    int r;

    va_start(ap, fmt);
    r = vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);
    va_end(ap);
    return r;
}

int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}

static void sync_stub(ps5_u64 text) { assert(text == (ps5_u64)(uintptr_t)image); ++syncs; }

/* ---- fake kernel objects (in `arena`) ----------------------------------------------------------------------------------------------------------------------------- */
struct fake_td { uint64_t pad, proc; uint32_t tid, pid; char name[0x20]; uint64_t kstack; uint32_t kpages; };
#define A_TD      0x1000u
#define A_STACK   0x10000u
#define A_MNT     0x20000u          /* 0x400 per mount */
#define A_BFS     0x30000u          /* 0x200 per bfs */
#define A_PFROWS  0x40000u
#define A_PFPATH  0x60000u
#define A_VIT     0x70000u
#define A_HDR     0x71000u
#define PF_NROWS  100u
#define PF_PSIZE  276u

static uint32_t fake_cpu = 3;
static ps5_u64 fake_tsc;
static int jb_armed;
static jmp_buf jb;

/* event log shared by both threads */
static pthread_mutex_t evmu = PTHREAD_MUTEX_INITIALIZER;
static char evbuf[16384];
static void ev(const char *fmt, ...)
{
    va_list ap;
    size_t n;

    pthread_mutex_lock(&evmu);
    n = strlen(evbuf);
    va_start(ap, fmt);
    vsnprintf(evbuf + n, sizeof(evbuf) - n, fmt, ap);
    va_end(ap);
    strcat(evbuf, ";");
    pthread_mutex_unlock(&evmu);
}
static int evpos(const char *tok)
{
    char t[64];
    const char *p;
    snprintf(t, sizeof(t), ";%s;", tok);
    char *copy = malloc(strlen(evbuf) + 3);
    copy[0] = ';';
    strcpy(copy + 1, evbuf);
    p = strstr(copy, t);
    int r = p ? (int)(p - copy) : -1;
    free(copy);
    return r;
}
static int evcount(const char *tok)
{
    char t[64];
    char *copy = malloc(strlen(evbuf) + 3);
    const char *p;
    int n = 0;

    snprintf(t, sizeof(t), ";%s;", tok);
    copy[0] = ';';
    strcpy(copy + 1, evbuf);
    for (p = copy; (p = strstr(p, t)); p += 1)
        n++;
    free(copy);
    return n;
}

/* torn-write budget: bytes that still reach FCRAM (-1 = unlimited) */
static int64_t tear = -1;
static uint64_t written_total;
static uint64_t commit_at[4];                          /* bytes written when the state word became COMPLETE, one per commit */
static unsigned ncommit;
static uint8_t icc_msg[PD_ICC_MSG_BYTES];
static int icc_sends, icc_crash_calls;
static int fast_time;
static int model_reset, console_reset;                 /* model_reset: the first ICC send ends the console (the sending thread never returns, the main thread is longjmp'd out) */
static pthread_t main_pt;
static uint64_t icc_td;
static ps5_u32 hang_step = 99;                         /* fake call that blocks until released */
static pthread_mutex_t hangmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hangcv = PTHREAD_COND_INITIALIZER;
static int hang_released;
static ps5_u64 slow_hostio_cycles, slow_bufshut_cycles;
static int unmount_rc;
static uint32_t bfs_ec_after;                          /* value the fake BFS unmount leaves in [bfs+0xec] of the user mount */
static int fail_thread_start;
static int stop_guest_rc, hostio_rc;
static int pf_enabled = 1, vit_enabled = 1;
static ps5_u64 stored_slot_at_stop;
static int rec_in_thread_info;                         /* test 5: take the recursion entry from inside stage 1 */
static struct pd_frame *rec_frame;

static ps5_u64 t_rdtsc(void) { return __atomic_add_fetch(&fake_tsc, 100, __ATOMIC_RELAXED); }
static void t_sfence(void) { ev("sfence"); }
static void t_pause(void)
{
    if (console_reset && pthread_equal(pthread_self(), main_pt) && jb_armed)
        longjmp(jb, 1);
    __atomic_add_fetch(&fake_tsc, 1596000ull, __ATOMIC_RELAXED);              /* 1 ms of virtual time per pause: real time follows it 1:1 unless the test is about timeouts */
    usleep(fast_time ? 100 : 1000);
    sched_yield();
}
static void t_idle(void) { assert(jb_armed); longjmp(jb, 1); }
static int t_kptr_ok(ps5_u64 a, ps5_u32 len)
{
    const struct { uintptr_t lo; size_t n; } r[] = { { (uintptr_t)image, sizeof(image) }, { (uintptr_t)arena, sizeof(arena) }, { (uintptr_t)fcbuf, sizeof(fcbuf) },
                                                     { (uintptr_t)pd_stack, sizeof(pd_stack) }, { (uintptr_t)pd_rstack, sizeof(pd_rstack) } };
    unsigned i;

    for (i = 0; i < sizeof(r) / sizeof(r[0]); i++)
        if (a >= r[i].lo && a + len <= r[i].lo + r[i].n)
            return 1;
    return 0;
}
static ps5_u64 t_cr(unsigned n) { return 0xc0de0000u + n; }
static void t_irq(int on) { ev(on ? "sti" : "cli"); }
static ps5_u64 t_curthread(void) { return (ps5_u64)(uintptr_t)(arena + A_TD); }
static ps5_u32 t_cpuid(void) { return fake_cpu; }

static int in_region(ps5_u64 a, ps5_u64 n)
{
    return a >= (ps5_u64)(uintptr_t)FCRAM && a + n <= (ps5_u64)(uintptr_t)FCRAM + PDF_REGION_LEN;
}
static void t_uc_copy(ps5_u64 dst, const void *src, ps5_u32 n, ps5_u32 wide)
{
    ps5_u32 c = n;

    (void)wide;
    assert(in_region(dst, n));                         /* never outside [0x1fa00000, 0x1fe00000) */
    if (tear >= 0 && (int64_t)c > tear)
        c = (ps5_u32)tear;
    memcpy((void *)(uintptr_t)dst, src, c);
    if (tear >= 0)
        tear -= c;
    written_total += n;
}
static void t_uc_store32(ps5_u64 dst, ps5_u32 v)
{
    const uint64_t off = dst - (ps5_u64)(uintptr_t)FCRAM;
    uint32_t old;

    assert(in_region(dst, 4) && (dst & 3) == 0);
    if (tear >= 0 && tear < 4) {
        tear = 0;
        written_total += 4;
        return;
    }
    if (tear >= 0)
        tear -= 4;
    memcpy(&old, (void *)(uintptr_t)dst, 4);
    if (off == PDF_OFF_S2 || off == PDF_OFF_S2 + 4 || off == PDF_OFF_S2 + 8) {
        unsigned b;
        const char k = off == PDF_OFF_S2 ? 'S' : (off == PDF_OFF_S2 + 4 ? 'D' : 'F');

        for (b = 0; b < 8; b++)
            if ((v & ~old) & (1u << b))
                ev("S2%c%u", k, b);
    }
    memcpy((void *)(uintptr_t)dst, &v, 4);
    written_total += 4;
    if (off == PDF_OFF_STATE && v == PDF_STATE_COMPLETE && ncommit < 4)
        commit_at[ncommit++] = written_total;
}
static void t_thread_info(ps5_u64 td, struct pd_tinfo *o)
{
    const struct fake_td *t = (const struct fake_td *)(uintptr_t)td;

    if (rec_in_thread_info)
        ps5_panicdump_entry_rec(rec_frame);
    memset(o, 0, sizeof(*o));
    o->tid = t->tid;
    o->pid = t->pid;
    memcpy(o->name, t->name, sizeof(o->name));
    o->kstack = t->kstack;
    o->kpages = t->kpages;
    o->valid = 1;
}
static void t_icc_crash(ps5_u64 td) { ev("icc_crash"); icc_td = td; icc_crash_calls++; }
static int t_icc_send(void *msg)
{
    ev("icc_send");
    memcpy(icc_msg, msg, sizeof(icc_msg));
    icc_sends++;
    if (model_reset) {
        console_reset = 1;
        if (pthread_equal(pthread_self(), main_pt) && jb_armed)
            longjmp(jb, 1);
        pthread_mutex_lock(&hangmu);                                       /* the sender is gone: the console resets inside the call */
        while (!hang_released)
            pthread_cond_wait(&hangcv, &hangmu);
        pthread_mutex_unlock(&hangmu);
    }
    return 0;
}
static void t_icc_prefix(void) { ev("icc_prefix"); }
static void hang_if(ps5_u32 step)
{
    if (hang_step != step)
        return;
    pthread_mutex_lock(&hangmu);
    while (!hang_released)
        pthread_cond_wait(&hangcv, &hangmu);
    pthread_mutex_unlock(&hangmu);
}
static int t_stop_guest(void) { ev("stop_guest"); return stop_guest_rc; }
static int t_stop_hostio(void) { ev("stop_hostio"); __atomic_add_fetch(&fake_tsc, slow_hostio_cycles, __ATOMIC_RELAXED); return hostio_rc; }
static void t_bufshutdown(void)
{
    ev("bufshutdown");
    image[PDA_BUFSHUT_DONE] = 1;
    __atomic_add_fetch(&fake_tsc, slow_bufshut_cycles, __ATOMIC_RELAXED);
    hang_if(PDF_S2_BUFSHUT);
}
static void t_mtx_lock(ps5_u64 m) { (void)m; ev("mtx_lock"); }
static void t_mtx_unlock(ps5_u64 m) { (void)m; ev("mtx_unlock"); }

static uint64_t *mnt_head_first(void) { return (uint64_t *)(image + PDA_MOUNTLIST); }
static uint64_t *mnt_head_last(void) { return (uint64_t *)(image + PDA_MOUNTLIST + 8); }
static uint8_t *mnt(unsigned i) { return arena + A_MNT + 0x400u * i; }
static uint8_t *bfs_of(unsigned i) { return arena + A_BFS + 0x200u * i; }
static void mounts_reset(void)
{
    static const char *types[] = { "ufs", "devfs", "bfs", "bfs", "nullfs", "nullfs", "tmpfs" };
    unsigned i;
    uint64_t prev_next_slot = (uint64_t)(uintptr_t)mnt_head_first();

    memset(arena + A_MNT, 0, 0x400u * 8);
    memset(arena + A_BFS, 0, 0x200u * 8);
    *mnt_head_first() = 0;
    for (i = 0; i < 7; i++) {
        uint8_t *m = mnt(i);
        uint64_t me = (uint64_t)(uintptr_t)m;

        strcpy((char *)m + PDM_FSTYPE, types[i]);
        *(uint32_t *)(m + PDM_REF) = 1;
        if (!strcmp(types[i], "bfs")) {
            *(uint64_t *)(m + PDM_DATA) = (uint64_t)(uintptr_t)bfs_of(i);
            *(uint32_t *)(bfs_of(i) + PDB_E8) = 0;
        }
        *(uint64_t *)(uintptr_t)prev_next_slot = me;                         /* previous element's tqe_next (or head first) */
        *(uint64_t *)(m + PDM_PREV) = prev_next_slot;                        /* tqe_prev = &prev->tqe_next */
        *(uint64_t *)(m + PDM_NEXT) = 0;
        prev_next_slot = me + PDM_NEXT;
    }
    *mnt_head_last() = prev_next_slot;
}
static int t_dounmount(ps5_u64 mp, ps5_u64 td)
{
    uint8_t *m = (uint8_t *)(uintptr_t)mp;
    uint64_t next = *(uint64_t *)(m + PDM_NEXT), prevslot = *(uint64_t *)(m + PDM_PREV);
    unsigned idx = (unsigned)((m - (arena + A_MNT)) / 0x400);

    ev("dounmount%u", idx);
    assert(td == t_curthread() || td != 0);
    assert(*(uint32_t *)(m + PDM_REF) == 2);                                 /* the caller took its reference */
    hang_if(PDF_S2_UNMOUNT);
    *(uint64_t *)(uintptr_t)prevslot = next;                                  /* unlink */
    if (next)
        *(uint64_t *)(uintptr_t)(next + PDM_PREV) = prevslot;
    else
        *mnt_head_last() = prevslot;
    *(uint32_t *)(m + PDM_REF) -= 1;
    if (idx == 3 && bfs_ec_after)
        *(uint32_t *)(bfs_of(3) + PDB_EC) = bfs_ec_after;
    if (!strcmp((char *)m + PDM_FSTYPE, "bfs"))
        *(uint32_t *)(bfs_of(idx) + PDB_E8) = 1;
    return unmount_rc;
}
static void t_nvme_final(void) { ev("nvme"); *(uint64_t *)(image + PDA_NVME_GLOBAL) = 0; }

static const void *t_core_hdr(void) { return arena + A_HDR; }
static const void *t_log_ring(ps5_u32 *len)
{
    *len = ring_len;
    return ring_ptr_big ? (const void *)ring_big : (const void *)ring_small;
}
static ps5_u32 t_vitals(void *buf, ps5_u32 cap)
{
    if (!vit_enabled || cap < 300)
        return 0;
    memcpy(buf, arena + A_VIT, 300);
    return 300;
}
static int t_pf_view(struct ps5_pd_pfview *v)
{
    if (!pf_enabled)
        return -1;
    v->w = 77;
    v->rows = arena + A_PFROWS;
    v->nrows = PF_NROWS;
    v->row_size = 48;
    v->total_rows = PF_NROWS;
    v->paths = arena + A_PFPATH;
    v->npaths = 4;
    v->path_size = PF_PSIZE;
    return 0;
}

static pthread_t rescue_pt;
static int rescue_running;
struct tstart { void (*fn)(void *); void *arg; };
static struct tstart tstart;
static void *tramp(void *p) { (void)p; tstart.fn(tstart.arg); return 0; }
static int t_thread_start(void (*fn)(void *), void *arg)
{
    if (fail_thread_start)
        return -1;
    tstart.fn = fn;
    tstart.arg = arg;
    assert(pthread_create(&rescue_pt, 0, tramp, 0) == 0);
    rescue_running = 1;
    return 0;
}
static void t_thread_stop(volatile ps5_u32 *word)
{
    memcpy(&stored_slot_at_stop, image + PD_PAD_SLOT, 8);               /* disarm must have zeroed the slot before it stops the thread */
    *word = 1;
    pthread_mutex_lock(&hangmu);
    hang_released = 1;
    pthread_cond_broadcast(&hangcv);
    pthread_mutex_unlock(&hangmu);
    if (rescue_running)
        pthread_join(rescue_pt, 0);
    rescue_running = 0;
}
static int t_sleep_ms(volatile ps5_u32 *word, ps5_u32 ms) { (void)ms; usleep(200); return *word == 0; }

static ps5_u64 t_wall(void) { return 1798528245; }

static void install_env(void)
{
    memset(&pd_e, 0, sizeof(pd_e));
    pd_e.rdtsc = t_rdtsc; pd_e.wall = t_wall; pd_e.sfence = t_sfence; pd_e.uc_copy = t_uc_copy; pd_e.uc_store32 = t_uc_store32; pd_e.cr = t_cr; pd_e.irq = t_irq; pd_e.pause = t_pause;
    pd_e.idle = t_idle; pd_e.kptr_ok = t_kptr_ok; pd_e.curthread = t_curthread; pd_e.cpuid = t_cpuid; pd_e.thread_info = t_thread_info;
    pd_e.icc_crash = t_icc_crash; pd_e.icc_send = t_icc_send; pd_e.icc_prefix = t_icc_prefix; pd_e.bufshutdown = t_bufshutdown; pd_e.dounmount = t_dounmount;
    pd_e.mtx_lock = t_mtx_lock; pd_e.mtx_unlock = t_mtx_unlock; pd_e.nvme_final = t_nvme_final; pd_e.stop_guest = t_stop_guest; pd_e.stop_hostio = t_stop_hostio;
    pd_e.core_hdr = t_core_hdr; pd_e.log_ring = t_log_ring; pd_e.vitals = t_vitals; pd_e.pf_view = t_pf_view;
    pd_e.thread_start = t_thread_start; pd_e.thread_stop = t_thread_stop; pd_e.sleep_ms = t_sleep_ms;
}

/* The installer's env: the real one is compiled out in HOST_TEST, the test installs its own before arm.  arm() looks at pd_e.rdtsc only. */

struct stock { uint32_t off; unsigned len; const char *hex; };
static const struct stock stocks[] = {
    { 0x80333f, 7, "e86ce4ffff0f0b" }, { 0xaff5e0, 11, "554889e5beff0000005de9" }, { 0x802be0, 13, "554889e541574156535089f3e8" }, { 0x42ce46, 5, "e855838600" },
    { 0x802ffe, 5, "e85dfa2300" }, { 0x8030c2, 5, "e85957adff" }, { 0x8030cc, 5, "e8bf56adff" },
};

static void put_hex(uint32_t off, const char *hex)
{
    for (; hex[0] && hex[1]; hex += 2, off++) {
        unsigned v;
        sscanf(hex, "%2x", &v);
        image[off] = (uint8_t)v;
    }
}

static void fill_pattern(uint8_t *p, size_t n, unsigned seed)
{
    size_t i;

    for (i = 0; i < n; i++)
        p[i] = (uint8_t)((i * 131u + seed * 17u + (i >> 8)) & 0xff);
}

static void build_stack(void)
{
    uint8_t *lo = arena + A_STACK;
    uint64_t rbp = (uint64_t)(uintptr_t)lo + 0x3000;
    unsigned i;

    memset(lo, 0, 0x4000);
    for (i = 0; i < 10; i++) {
        uint64_t next = i == 9 ? 0 : rbp + 0x40;

        memcpy((void *)(uintptr_t)rbp, &next, 8);
        uint64_t ret = (uint64_t)(uintptr_t)image + 0x1000u + 0x10u * i;
        memcpy((void *)(uintptr_t)(rbp + 8), &ret, 8);
        rbp += 0x40;
    }
    for (i = 0x3600; i < 0x4000; i++)                                           /* distinct bytes above the frames so the raw stack copy is checkable */
        lo[i] = (uint8_t)(i * 3);
}

static void fresh(void)
{
    struct fake_td *td = (struct fake_td *)(arena + A_TD);
    unsigned i;

    memset(image, 0x90, sizeof(image));
    memset(image + 0x24030, 0xcc, 0x480);
    for (i = 0; i < sizeof(stocks) / sizeof(stocks[0]); i++)
        put_hex(stocks[i].off, stocks[i].hex);
    memset(image + 0x38b4000, 0, 0x4000);
    memset(image + 0x1ac2000, 0, 0x1000);
    memset(image + 0x3556000, 0, 0x1000);
    memset(image + 0x3366000, 0, 0x1000);
    memset(image + 0x3c63000, 0, 0x1000);
    memset(arena, 0, sizeof(arena));
    memset(fcbuf, 0xa5, sizeof(fcbuf));
    memset(evbuf, 0, sizeof(evbuf));
    logbuf[0] = 0;
    syncs = 0;
    tear = -1;
    written_total = 0;
    ncommit = 0;
    icc_sends = icc_crash_calls = 0;
    hang_step = 99;
    hang_released = 0;
    model_reset = console_reset = fast_time = 0;
    slow_hostio_cycles = slow_bufshut_cycles = 0;
    unmount_rc = 0;
    bfs_ec_after = 0;
    fail_thread_start = 0;
    stop_guest_rc = hostio_rc = 0;
    pf_enabled = vit_enabled = 1;
    rec_in_thread_info = 0;
    ring_ptr_big = 0;
    ring_len = 0x40080;
    fake_cpu = 3;
    fake_tsc = 1000000;
    /* softc chain: [text+0x3c63420] = softc, [softc+0x30] = BAR KVA (so that bar + 0x1fa00000 = FCRAM) */
    {
        uint64_t *softc = (uint64_t *)(arena + 0x1c00);

        softc[6] = (uint64_t)(uintptr_t)FCRAM - PDF_REGION_OFF;
        *(uint64_t *)(image + PDA_FCRAM_SOFTC) = (uint64_t)(uintptr_t)softc;
    }
    /* Sony data: panic text, saved regs, record, LBR, panicstr */
    strcpy((char *)image + PDA_PANICBUF, "Fatal trap 12: page fault\nwhile in kernel mode");
    *(uint64_t *)(image + PDA_PANICSTR) = (uint64_t)(uintptr_t)(image + PDA_PANICBUF);
    fill_pattern(image + PDA_SAVED, PDF_SONY_SAVED_LEN, 1);
    fill_pattern(image + PDA_REC, PDF_SONY_REC_LEN, 2);
    *(uint64_t *)(image + PDA_REC_RIP) = (uint64_t)(uintptr_t)image + 0x4f0a10;
    build_stack();
    *(uint64_t *)(image + PDA_REC_RBP) = (uint64_t)(uintptr_t)arena + A_STACK + 0x3000 + 0x40 * 3;         /* the trap record's rbp: a second chain start */
    *(uint64_t *)(image + PDA_LBR_FROM) = 0x1111;
    *(uint64_t *)(image + PDA_LBR_TO) = 0x2222;
    *(uint64_t *)(image + PDA_OWNER) = (uint64_t)(uintptr_t)arena + A_TD;
    *(uint64_t *)(image + PDA_NVME_GLOBAL) = 0xffff800012345678ull;
    strcpy((char *)td->name, "lkl-probe");
    td->tid = 100123;
    td->pid = 77;
    td->proc = (uint64_t)(uintptr_t)arena + 0x1800;
    td->kstack = (uint64_t)(uintptr_t)arena + A_STACK;
    td->kpages = 4;
    {   /* a valid core log ring (struct lkl_log_ring): head 3, entries {seq, len, text} */
        static const char *lines[3] = { "RINGHEAD core boot line one\n", "lkl: guest says hello\n", "ps5: last line before the panic\n" };
        unsigned k;

        memset(ring_small, 0, sizeof(ring_small));
        *(uint64_t *)ring_small = 3;
        for (k = 0; k < 3; k++) {
            uint8_t *e = ring_small + 0x80 + 128u * k;

            *(uint64_t *)e = k + 1;
            *(uint16_t *)(e + 8) = (uint16_t)strlen(lines[k]);
            memcpy(e + 10, lines[k], strlen(lines[k]));
        }
    }
    fill_pattern(arena + A_PFROWS, 48u * PF_NROWS, 6);
    fill_pattern(arena + A_PFPATH, PF_PSIZE * 4, 7);
    fill_pattern(arena + A_VIT, 300, 8);
    fill_pattern(arena + A_HDR, 0x130, 9);
    memcpy(arena + A_HDR, "LKLCORE", 8);
    mounts_reset();
    memset(&pd_c, 0, sizeof(pd_c));
    memset(&pd_desc, 0, sizeof(pd_desc));
    memset(&W, 0, sizeof(W));
    install_env();
    pd_text = (ps5_u64)(uintptr_t)image;
    pd_c.mode = PDF_MODE_IMMEDIATE;
    pd_c.deadline_ms = 4000;
    pd_c.step = 0xff;
}

static struct pd_frame mkframe(unsigned kind)
{
    struct pd_frame f;

    memset(&f, 0, sizeof(f));
    f.rbx = 0xb0b0b0b0b0b0b0b0ull; f.r12 = 0x1212121212121212ull; f.r13 = 0x1313131313131313ull; f.rdi = (uint64_t)(uintptr_t)image + PDA_PANICBUF; f.rsi = 0;
    f.rbp = (uint64_t)(uintptr_t)arena + A_STACK + 0x3000;
    f.rsp_old = (uint64_t)(uintptr_t)arena + A_STACK + 0x2f00;
    f.rip = (uint64_t)(uintptr_t)image + 0x7fd951;
    f.rflags = 0x246;
    f.kind = kind;
    return f;
}

#define RUN(stmt) do { if (setjmp(jb) == 0) { jb_armed = 1; stmt; fprintf(stderr, "%s:%d: did not park\n", __FILE__, __LINE__); abort(); } jb_armed = 0; } while (0)

/* ---- dump readers ------------------------------------------------------------------------------------------------------------------------------------------------------------ */
static const uint8_t *sec(unsigned type, uint32_t *len, uint32_t *flags)
{
    const uint8_t *b = FCRAM;
    unsigned i, n = pdf_ld32(b, PDF_OFF_NSEC);

    for (i = 0; i < n; i++)
        if (pdf_ld32(b, PDF_OFF_SECTAB + 16 * i) == type) {
            if (len) *len = pdf_ld32(b, PDF_OFF_SECTAB + 16 * i + 12);
            if (flags) *flags = pdf_ld32(b, PDF_OFF_SECTAB + 16 * i + 4);
            return b + pdf_ld32(b, PDF_OFF_SECTAB + 16 * i + 8);
        }
    return 0;
}
static int check(void)
{
    const int r = pdf_check(FCRAM, PDF_REGION_LEN);

    if (r != PDF_CHECK_OK && getenv("PD_DEBUG"))
        fprintf(stderr, "check()=%d state=%08x total=%u nsec=%u\n", r, pdf_ld32(FCRAM, PDF_OFF_STATE), pdf_ld32(FCRAM, PDF_OFF_TOTAL_LEN), pdf_ld32(FCRAM, PDF_OFF_NSEC));
    return r;
}
static uint32_t s2_u32(unsigned off) { return pdf_ld32(FCRAM, PDF_OFF_S2 + off); }

/* ================================================================================================================================================================================ */
static void test_stage1_content(void)
{
    struct pd_frame f = mkframe(1);
    uint32_t len, flags;
    const uint8_t *s;
    unsigned i;
    FILE *out;

    fresh();
    pd_c.mode = PDF_MODE_IMMEDIATE;
    RUN(ps5_panicdump_entry(&f));
    assert(check() == PDF_CHECK_OK);
    assert(pdf_ld64(FCRAM, PDF_OFF_MAGIC) == PDF_MAGIC && pdf_ld32(FCRAM, PDF_OFF_VERSION) == 1 && pdf_ld32(FCRAM, PDF_OFF_SEQ) == 1);
    assert(pdf_ld64(FCRAM, PDF_OFF_TEXT_BASE) == (uint64_t)(uintptr_t)image && pdf_ld32(FCRAM, PDF_OFF_FW) == 0x10600006u);
    assert(pdf_ld32(FCRAM, PDF_OFF_MODE) == PDF_MODE_IMMEDIATE && pdf_ld32(FCRAM, PDF_OFF_ENTRY) == PDF_ENTRY_VPANIC && pdf_ld32(FCRAM, PDF_OFF_CPU) == 3);
    assert(!(pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_RUNNING) && (pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_RESET) && !(pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_NOTRAP));
    assert(pdf_ld32(FCRAM, PDF_OFF_NSEC) == 12);
    /* regs */
    s = sec(PDF_S_REGS, &len, &flags);
    assert(s && len == sizeof(struct pdf_regs) && pdf_ld64(s, 7 * 8) == f.rsp_old && pdf_ld64(s, 16 * 8) == f.rip && pdf_ld64(s, 1 * 8) == f.rbx && pdf_ld64(s, 17 * 8) == 0x246);
    assert(pdf_ld64(s, 20 * 8) == 0xc0de0000u && pdf_ld64(s, 21 * 8) == 0xc0de0002u && pdf_ld64(s, 22 * 8) == 0xc0de0003u && pdf_ld64(s, 23 * 8) == 0xc0de0004u);
    /* panic text: control byte -> blank, NUL terminated */
    s = sec(PDF_S_PANICTEXT, &len, &flags);
    assert(s && len == sizeof(struct pdf_panictext) && pdf_ld64(s, 0) == *(uint64_t *)(image + PDA_PANICSTR) && pdf_ld64(s, 8) == (uint64_t)(uintptr_t)arena + A_TD);
    assert(!strcmp((const char *)s + 16, "Fatal trap 12: page fault while in kernel mode"));
    /* Sony records */
    s = sec(PDF_S_SONYREC, &len, &flags);
    assert(s && len == sizeof(struct pdf_sonyrec) && !memcmp(s, image + PDA_SAVED, PDF_SONY_SAVED_LEN) && !memcmp(s + PDF_SONY_SAVED_LEN, image + PDA_REC, PDF_SONY_REC_LEN));
    assert(pdf_ld64(s, PDF_SONY_SAVED_LEN + PDF_SONY_REC_LEN) == 0x1111 && pdf_ld64(s, PDF_SONY_SAVED_LEN + PDF_SONY_REC_LEN + 8) == 0x2222);
    /* thread */
    s = sec(PDF_S_THREAD, &len, &flags);
    assert(s && len == sizeof(struct pdf_thread) && pdf_ld32(s, 8) == 3 && pdf_ld32(s, 12) == 100123 && pdf_ld32(s, 16) == 77 && !strcmp((const char *)s + 24, "lkl-probe"));
    /* backtraces: the entry chain has 10 frames then ends (rbp 0), the record chain starts 3 frames up */
    s = sec(PDF_S_BACKTRACE, &len, &flags);
    assert(s && len == 2 * sizeof(struct pdf_bt) + (10 + 7) * 8);
    assert(pdf_ld32(s, 8) == 0 && pdf_ld32(s, 12) == 10 && pdf_ld32(s, 16) == 1);     /* stop 1: rbp became 0 */
    for (i = 0; i < 10; i++)
        assert(pdf_ld64(s, sizeof(struct pdf_bt) + 8 * i) == (uint64_t)(uintptr_t)image + 0x1000u + 0x10u * i);
    {
        const uint8_t *s2 = s + sizeof(struct pdf_bt) + 80;

        assert(pdf_ld32(s2, 8) == 1 && pdf_ld32(s2, 12) == 7 && pdf_ld64(s2, sizeof(struct pdf_bt)) == (uint64_t)(uintptr_t)image + 0x1000u + 0x10u * 3);
    }
    /* stack: from rsp_old to the end of the 16 KiB kernel stack, clipped to 16 KiB */
    s = sec(PDF_S_STACK, &len, &flags);
    assert(s && pdf_ld64(s, 0) == f.rsp_old && pdf_ld32(s, 24) == 0x4000u - 0x2f00u && len == 32 + 0x4000u - 0x2f00u);
    assert(!memcmp(s + 32, (void *)(uintptr_t)f.rsp_old, 0x4000u - 0x2f00u));
    /* core */
    s = sec(PDF_S_COREHDR, &len, &flags);
    assert(s && len == 0x130 && !memcmp(s, arena + A_HDR, 0x130));
    s = sec(PDF_S_VITALS, &len, &flags);
    assert(s && len == 300 && !memcmp(s, arena + A_VIT, 300));
    s = sec(PDF_S_LOGRING, &len, &flags);
    assert(s && len == ring_len && !memcmp(s, ring_small, ring_len) && strstr((const char *)s + 0x80 + 10, "RINGHEAD"));
    s = sec(PDF_S_PFROWS, &len, &flags);
    assert(s && len == 24 + 48 * PF_NROWS && pdf_ld64(s, 0) == 77 && pdf_ld32(s, 8) == PF_NROWS && !memcmp(s + 24, arena + A_PFROWS, 48u * PF_NROWS));
    s = sec(PDF_S_PFPATHS, &len, &flags);
    assert(s && len == 24 + PF_PSIZE * 4 && !memcmp(s + 24, arena + A_PFPATH, PF_PSIZE * 4));
    s = sec(PDF_S_NOTES, &len, &flags);
    assert(s && len == sizeof(struct pdf_notes) && pdf_ld32(s, 0) == PDF_MODE_IMMEDIATE);
    /* sections are in priority order; the stage-2 block is zero for IMMEDIATE (no rescue thread) except the ICC step which the reset marks */
    assert(pdf_ld32(FCRAM, PDF_OFF_SECTAB) == PDF_S_REGS && pdf_ld32(FCRAM, PDF_OFF_SECTAB + 16 * 11) == PDF_S_NOTES);
    /* reset: ICC crash flag, then the Reboot bytes, commit before both */
    assert(icc_sends == 3 && icc_crash_calls == 3 && icc_td == t_curthread());       /* three tries, the console did not reset in the fake */
    assert(evpos("icc_crash") > evpos("sfence"));
    assert(icc_msg[1] == 4 && icc_msg[2] == 1 && icc_msg[3] == 0 && icc_msg[8] == 0x20 && icc_msg[0xc] == 0 && icc_msg[0xd] == 1 && icc_msg[0xe] == 2 && icc_msg[0xf] == 0 && icc_msg[0x10] == 0);
    for (i = 0x11; i < sizeof(icc_msg); i++)
        assert(icc_msg[i] == 0);
    assert((s2_u32(0) & (1u << PDF_S2_ICC)) && !(s2_u32(0) & 0x1f));
    assert(s2_u32(0x18) == 0);
    /* canaries around the 4 MiB window are untouched */
    for (i = 0; i < 0x1000; i++)
        assert(fcbuf[i] == 0xa5 && fcbuf[0x1000 + PDF_REGION_LEN + i] == 0xa5);
    /* the same dump again: seq increments, the old one is replaced */
    icc_sends = icc_crash_calls = 0;
    RUN(ps5_panicdump_entry(&f));
    assert(check() == PDF_CHECK_OK && pdf_ld32(FCRAM, PDF_OFF_SEQ) == 2);
    /* the Sony-tail bytes variant and the prefix flag */
    pd_c.reset_flags = PD_RF_PANIC_TAIL_BYTES | PD_RF_SONY_PREFIX;
    pd_c.send_token = 0;
    icc_sends = 0;
    RUN(ps5_panicdump_entry(&f));
    assert(icc_msg[0xd] == 1 && icc_msg[0xe] == 1 && icc_msg[0x11] == 0x10 && evpos("icc_prefix") >= 0);
    pd_c.reset_flags = 0;
    /* a copy for the python decoder test */
    out = getenv("PS5_PD_DUMP_OUT") ? fopen(getenv("PS5_PD_DUMP_OUT"), "wb") : 0;
    if (out) {
        fwrite(FCRAM, 1, pdf_ld32(FCRAM, PDF_OFF_TOTAL_LEN), out);
        fclose(out);
    }
}

/* torn write at every byte ---------------------------------------------------------------------------------------------------------------------------------------------- */
static void test_torn(void)
{
    const uint64_t header = PDF_OFF_STATE + PDF_HDR_BYTES - PDF_OFF_SECTAB + 4;       /* what a commit writes, the state word last */
    struct pd_frame f = mkframe(1);
    uint64_t total, at[3];
    uint32_t reflen;
    int64_t k;
    uint8_t oldimg[PDF_REGION_LEN];
    uint32_t oldlen;
    unsigned pass;

    fresh();
    ring_len = 1024;                                                  /* keep the sweep short: ~7 KiB of writes */
    pf_enabled = 0;
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == 0);
    total = written_total;
    reflen = pdf_ld32(FCRAM, PDF_OFF_TOTAL_LEN);
    assert(check() == PDF_CHECK_OK && !(pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_TRUNCATED));
    assert(ncommit == 3 && commit_at[2] == total && commit_at[0] < 4096);              /* what names the fault is safe in the first 4 KiB */
    memcpy(at, commit_at, sizeof(at));
    memcpy(refimg, FCRAM, reflen);
    assert(total > reflen && total < 20000);
    memcpy(oldimg, FCRAM, reflen);                                    /* an older, complete dump (seq 1) for the second sweep */
    oldlen = reflen;
    for (pass = 0; pass < 2; pass++) {
        for (k = 0; k <= (int64_t)total + 8; k++) {
            unsigned done = 0, in_header = 0, i;
            int r;

            for (i = 0; i < 3; i++) {
                done += (uint64_t)k >= at[i];
                in_header |= (uint64_t)k > at[i] - header && (uint64_t)k < at[i];
            }

            memset(fcbuf, 0xa5, sizeof(fcbuf));
            if (pass == 1)
                memcpy(FCRAM, oldimg, oldlen);
            tear = k;
            written_total = 0;
            (void)pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3);
            tear = -1;
            r = check();
            if (r == PDF_CHECK_OK) {
                /* only a fully written dump (the new one) or, in pass 1, the untouched old one may read back as complete */
                const uint32_t l = pdf_ld32(FCRAM, PDF_OFF_TOTAL_LEN);
                const int is_new = pdf_ld32(FCRAM, PDF_OFF_SEQ) == (pass == 1 ? 2u : 1u);

                if (is_new) {
                    assert((done || in_header) && !memcmp(FCRAM + PDF_HDR_BYTES, refimg + PDF_HDR_BYTES, l - PDF_HDR_BYTES));
                    assert(sec(PDF_S_REGS, 0, 0) && sec(PDF_S_PANICTEXT, 0, 0) && sec(PDF_S_SONYREC, 0, 0) && sec(PDF_S_THREAD, 0, 0) && sec(PDF_S_BACKTRACE, 0, 0));
                    assert(!sec(PDF_S_STACK, 0, 0) == (l < pdf_ld32(refimg, PDF_OFF_SECTAB + 16 * 5 + 8) + pdf_ld32(refimg, PDF_OFF_SECTAB + 16 * 5 + 12)));
                    assert((l == reflen) == !(pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_TRUNCATED));
                } else {
                    assert(pass == 1 && l == oldlen && !memcmp(FCRAM, oldimg, oldlen));
                }
            } else {
                assert(!done || in_header);                           /* once committed, only a cut inside the next header loses a dump */
            }
            if (k >= (int64_t)total) {
                assert(r == PDF_CHECK_OK && !memcmp(FCRAM + PDF_HDR_BYTES, refimg + PDF_HDR_BYTES, reflen - PDF_HDR_BYTES));
            }
        }
    }
}

static void test_wrong_softc(void)
{
    struct pd_frame f = mkframe(1);
    uint64_t *softcp;
    uint64_t good;
    unsigned i;

    fresh();
    softcp = (uint64_t *)(image + PDA_FCRAM_SOFTC);
    good = *softcp;
    *softcp = 0x1000;                                                  /* not a kernel pointer */
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == -1);
    *softcp = 0;
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == -1);
    *softcp = good + 4;                                                /* misaligned */
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == -1);
    *softcp = good;
    ((uint64_t *)good)[6] = 0;                                         /* BAR KVA zero */
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == -1);
    ((uint64_t *)good)[6] = 0xdead0000;                                /* BAR points outside every mapped range */
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == -1);
    ((uint64_t *)good)[6] = ~0ull - 0x100000ull;                       /* bar + region would wrap */
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == -1);
    for (i = 0; i < sizeof(fcbuf); i++)
        assert(fcbuf[i] == 0xa5);                                      /* nothing was written anywhere */
    assert(written_total == 0);
    /* the entry still resets (IMMEDIATE) and does not fault without a dump */
    ((uint64_t *)good)[6] = 0;
    RUN(ps5_panicdump_entry(&f));
    assert(icc_sends == 3);
}

static void test_overflow(void)
{
    struct pd_frame f = mkframe(1);
    uint32_t len, flags, total;
    const uint8_t *s;
    unsigned i;

    fresh();
    ring_ptr_big = 1;
    ring_len = 5u << 20;
    fill_pattern(ring_big, sizeof(ring_big), 11);
    assert(pd_stage1(&f, PDF_ENTRY_VPANIC, PDF_MODE_IMMEDIATE, 0, 3) == 0);
    assert(check() == PDF_CHECK_OK);
    total = pdf_ld32(FCRAM, PDF_OFF_TOTAL_LEN);
    assert(total == PDF_REGION_LEN);                                   /* the budget is used up to the last byte */
    assert(pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_TRUNCATED);
    s = sec(PDF_S_LOGRING, &len, &flags);
    assert(s && (flags & PDF_SF_SHORT) && len < ring_len && !memcmp(s, ring_big, len));
    assert(sec(PDF_S_PFROWS, 0, 0) == 0 && sec(PDF_S_PFPATHS, 0, 0) == 0);          /* nothing fits after the ring */
    s = sec(PDF_S_NOTES, &len, &flags);
    assert(s && len == sizeof(struct pdf_notes) && !(flags & PDF_SF_SHORT) && pdf_ld32(s, 0) == PDF_MODE_IMMEDIATE);   /* the reserve keeps the notes */
    for (i = 0; i < 0x1000; i++)
        assert(fcbuf[0x1000 + PDF_REGION_LEN + i] == 0xa5 && fcbuf[i] == 0xa5);      /* not one byte beyond the window */
    /* section table overflow: more than 16 sections never happens, but a full table is a clean truncation */
    fresh();
    W.nsec = PDF_MAX_SECTIONS;
    W.base = (ps5_u64)(uintptr_t)FCRAM;
    pd_w_open(PDF_S_NOTES, 0);
    assert(!W.open && (W.flags & PDF_F_TRUNCATED));
}

static void test_recursion(void)
{
    struct pd_frame f = mkframe(1), rf = mkframe(1);
    uint32_t len, flags;
    const uint8_t *s;

    /* a fault while the thread section is being written: the recursion entry commits what exists and resets exactly once */
    fresh();
    rec_in_thread_info = 1;
    rec_frame = &rf;
    pd_c.mode = PDF_MODE_IMMEDIATE;
    RUN(ps5_panicdump_entry(&f));
    rec_in_thread_info = 0;
    assert(check() == PDF_CHECK_OK);
    assert(pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_RECURSIVE);
    assert(sec(PDF_S_REGS, 0, 0) && sec(PDF_S_PANICTEXT, 0, 0) && sec(PDF_S_SONYREC, 0, 0) && !sec(PDF_S_THREAD, 0, 0) && !sec(PDF_S_LOGRING, 0, 0));
    assert(pd_c.depth == 2 && pdf_ld32(FCRAM + PDF_OFF_S2, 0x18) == 3);
    assert(icc_sends == 3 && evcount("icc_send") == 3);                   /* one reset sequence (three tries), not two */
    (void)s; (void)len; (void)flags;
    /* depth 3: reset without touching FCRAM at all */
    fresh();
    pd_c.depth = 2;
    memset(fcbuf, 0xa5, sizeof(fcbuf));
    RUN(ps5_panicdump_entry_rec(&rf));
    assert(pd_c.depth == 3 && icc_sends == 3 && written_total == 0 && FCRAM[0] == 0xa5);
    /* depth 6: park, no ICC at all */
    fresh();
    pd_c.depth = 5;
    RUN(ps5_panicdump_entry_rec(&rf));
    assert(icc_sends == 0);
    /* the send token: a second reset path (the rescue thread already took it) waits a bounded time, then sends once more */
    fresh();
    pd_c.send_token = 1;
    RUN(pd_reset_now(0));
    assert(icc_sends == 3);
}

static void test_mode_and_hooks(void)
{
    struct ps5_bases b = { (ps5_u64)(uintptr_t)image, (ps5_u64)(uintptr_t)image };
    struct pd_frame f = mkframe(1);
    ps5_u8 p2[11];
    uint64_t slot;

    assert(ps5_fw_bind_golden() == 0);
    fresh();
    ps5_panicdiag_set_sync(sync_stub);
    memset(&pd_c, 0, sizeof(pd_c));
    assert(ps5_panicdump_arm(&b) == 0);
    memcpy(&slot, image + PD_PAD_SLOT, 8);
    assert(slot == (uint64_t)(uintptr_t)&pd_desc && pd_desc.magic == PD_DESC_MAGIC && pd_desc.entry && pd_desc.stack_top == (uint64_t)(uintptr_t)(pd_stack + PD_STACK_BYTES));
    assert(ps5_panicdump_mode() == PDF_MODE_PARK);                      /* the default */
    {   /* each start leaves its mark at the region's end, and nothing else in the region */
        struct pdf_mark m;
        const uint8_t *region = fcbuf + 0x1000;
        unsigned i;

        memcpy(&m, region + PDF_MARK_OFF, sizeof(m));
        assert(m.magic == PDF_MARK_MAGIC && m.wall == 1798528245 && m.crc == pdf_crc32_final(pdf_crc32_update(PDF_CRC_INIT, &m, offsetof(struct pdf_mark, crc))));
        for (i = 0; i < PDF_MARK_OFF; i++)
            assert(region[i] == 0xa5);
        memset(fcbuf + 0x1000 + PDF_MARK_OFF, 0, sizeof(m));
        assert(ps5_panicdump_arm(&b) == 0 && !memcmp(region + PDF_MARK_OFF, "LKMARK01", 8));      /* PREPARE again after a HALT */
    }
    memcpy(p2, image + 0xaff5e0, 11);
    assert(p2[0] == 0x31 && p2[1] == 0xc0 && p2[2] == 0xc3 && p2[3] == 0xe5);     /* PARK: other CPUs keep running */
    assert(ps5_panicdump_set_mode(PDF_MODE_IMMEDIATE) == 0 && ps5_panicdump_mode() == PDF_MODE_IMMEDIATE);
    assert(!memcmp(image + 0xaff5e0, "\x55\x48\x89\xe5\xbe\xff\x00\x00\x00\x5d\xe9", 11));    /* IMMEDIATE: Sony's stop_cpus_hard is back */
    assert(ps5_panicdump_set_mode(PDF_MODE_PARK) == 0 && image[0xaff5e0] == 0x31);
    assert(ps5_panicdump_set_mode(7) == -1 && ps5_panicdump_mode() == PDF_MODE_PARK);
    assert(ps5_panicdump_set_mode(PDF_MODE_GRACEFUL) == 0 && image[0xaff5e0] == 0x31 && ps5_panicdump_set_mode(PDF_MODE_GRACEFUL) == 0);
    image[0xaff5e0 + 5] ^= 0x44;                                        /* neither stock nor patched: refuse, mode unchanged */
    assert(ps5_panicdump_set_mode(PDF_MODE_IMMEDIATE) == -1 && ps5_panicdump_mode() == PDF_MODE_GRACEFUL);
    image[0xaff5e0 + 5] ^= 0x44;
    /* PARK: stage 1, interrupts back on, then parked with no ICC */
    ps5_panicdump_set_mode(PDF_MODE_PARK);
    pd_c.depth = 0;
    memset(evbuf, 0, sizeof(evbuf));
    RUN(ps5_panicdump_entry(&f));
    assert(check() == PDF_CHECK_OK && pdf_ld32(FCRAM, PDF_OFF_MODE) == PDF_MODE_PARK && !(pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_RESET) && (pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_RUNNING));
    assert(icc_sends == 0 && evpos("sti") > evpos("sfence") && pd_c.req == 0);
    /* IMMEDIATE: reset from the panicking CPU, no rescue request */
    ps5_panicdump_set_mode(PDF_MODE_IMMEDIATE);
    pd_c.depth = 0;
    pd_c.send_token = 0;
    RUN(ps5_panicdump_entry(&f));
    assert(icc_sends == 3 && pd_c.req == 0);
    /* a #DF always takes the IMMEDIATE path, even in GRACEFUL, with RUNNING set (other CPUs were not stopped) */
    ps5_panicdump_set_mode(PDF_MODE_GRACEFUL);
    pd_c.depth = 0;
    pd_c.send_token = 0;
    icc_sends = 0;
    f = mkframe(2);
    RUN(ps5_panicdump_entry(&f));
    assert(check() == PDF_CHECK_OK && pdf_ld32(FCRAM, PDF_OFF_ENTRY) == PDF_ENTRY_DF && pdf_ld32(FCRAM, PDF_OFF_MODE) == PDF_MODE_IMMEDIATE && (pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_RUNNING));
    assert(icc_sends == 3 && pd_c.req == 0);

    /* disarm: the slot is zero BEFORE the rescue thread is stopped, then the descriptor is dead */
    stored_slot_at_stop = 1;
    ps5_panicdump_disarm(&b);
    assert(stored_slot_at_stop == 0 && pd_desc.magic == 0 && pd_desc.entry == 0);
    memcpy(&slot, image + PD_PAD_SLOT, 8);
    assert(slot == 0 && !pd_c.armed);

    /* an older core leaves: its own pad slot is zeroed, a newer core's stays */
    for (int newer = 0; newer < 2; ++newer) {
        const ps5_u64 other = 0xffffff8012345678ull;

        fresh();
        memset(&pd_c, 0, sizeof(pd_c));
        assert(ps5_panicdump_arm(&b) == 0);
        if (newer)
            memcpy(image + PD_PAD_SLOT, &other, 8);
        ps5_panicdump_leave();
        memcpy(&slot, image + PD_PAD_SLOT, 8);
        assert(slot == (newer ? other : 0) && !pd_c.armed && pd_desc.magic == 0 && pd_desc.entry == 0);
    }

    /* arm when the rescue thread cannot start: still armed (IMMEDIATE-style reset on a GRACEFUL panic) */
    fresh();
    fail_thread_start = 1;
    memset(&pd_c, 0, sizeof(pd_c));
    assert(ps5_panicdump_arm(&b) == 0 && pd_c.alive == 0 && strstr(logbuf, "rescue thread did not start"));
    assert(ps5_panicdump_set_mode(PDF_MODE_GRACEFUL) == 0);               /* the default is PARK: this case is the GRACEFUL one */
    pd_c.depth = 0;
    f = mkframe(1);
    RUN(ps5_panicdump_entry(&f));
    assert(icc_sends == 3 && s2_u32(0x18) == 2 && pd_c.req == 0);
    ps5_panicdump_disarm(&b);
}

static void test_quiesce(void)
{
    struct ps5_bases b = { (ps5_u64)(uintptr_t)image, (ps5_u64)(uintptr_t)image };

    /* the core's teardown stops the rescue thread (it would otherwise be waited for for ever) and the next arm brings it back; a panic in progress or the thread itself is left alone */
    fresh();
    memset(&pd_c, 0, sizeof(pd_c));
    assert(ps5_panicdump_arm(&b) == 0 && pd_c.thread_up == 1 && rescue_running);
    {
        unsigned i;

        for (i = 0; i < 2000 && !pd_c.alive; i++)
            usleep(1000);
        assert(pd_c.alive == 1);
    }
    pd_c.req = 2;                                                       /* a panic is being handled (or this is the rescue thread running stage 2) */
    ps5_panicdump_quiesce();
    assert(pd_c.thread_up == 1 && rescue_running);
    pd_c.req = 0;
    ps5_panicdump_quiesce();
    assert(pd_c.thread_up == 0 && !rescue_running && pd_c.alive == 0 && pd_c.armed == 1);
    ps5_panicdump_quiesce();                                            /* idempotent */
    assert(ps5_panicdump_arm(&b) == 0 && pd_c.thread_up == 1 && rescue_running);       /* PREPARE again after a HALT */
    ps5_panicdump_disarm(&b);
    assert(!rescue_running && !pd_c.armed);
}

/* GRACEFUL ---------------------------------------------------------------------------------------------------------------------------------------------------------------- */
static void graceful_setup(struct ps5_bases *b)
{
    fresh();
    memset(&pd_c, 0, sizeof(pd_c));
    assert(ps5_panicdump_arm(b) == 0 && ps5_panicdump_set_mode(PDF_MODE_GRACEFUL) == 0 && ps5_panicdump_mode() == PDF_MODE_GRACEFUL);   /* GRACEFUL */
    {   /* the thread is created long before any panic in real life: wait for it to be up */
        unsigned i;

        for (i = 0; i < 5000 && !pd_c.alive; i++)
            usleep(1000);
        assert(pd_c.alive == 1);
    }
    model_reset = 1;
    pd_c.deadline_ms = 4000;
    pd_c.depth = 0;
}

static void test_graceful(void)
{
    struct ps5_bases b = { (ps5_u64)(uintptr_t)image, (ps5_u64)(uintptr_t)image };
    struct pd_frame f = mkframe(1);
    int p[16];
    unsigned i;

    assert(ps5_fw_bind_golden() == 0);
    ps5_panicdiag_set_sync(sync_stub);
    graceful_setup(&b);
    bfs_ec_after = 0;
    RUN(ps5_panicdump_entry(&f));                                      /* the rescue thread's icc_send ends the (modelled) console: the panicking CPU is cut off in its wait */
    assert(check() == PDF_CHECK_OK && pdf_ld32(FCRAM, PDF_OFF_MODE) == PDF_MODE_GRACEFUL && (pdf_ld32(FCRAM, PDF_OFF_FLAGS) & PDF_F_RUNNING));
    /* stage-2 status ordering: for each step START < the Sony call < DONE; the next START after the previous DONE */
    p[0] = evpos("S2S0"); p[1] = evpos("stop_guest"); p[2] = evpos("S2D0");
    p[3] = evpos("S2S1"); p[4] = evpos("stop_hostio"); p[5] = evpos("S2D1");
    p[6] = evpos("S2S2"); p[7] = evpos("bufshutdown"); p[8] = evpos("S2D2");
    p[9] = evpos("S2S3"); p[10] = evpos("dounmount5"); p[11] = evpos("S2D3");
    p[12] = evpos("S2S4"); p[13] = evpos("nvme"); p[14] = evpos("S2D4");
    p[15] = evpos("S2S5");
    for (i = 0; i < 16; i++)
        assert(p[i] >= 0);
    for (i = 1; i < 16; i++)
        assert(p[i] > p[i - 1]);
    assert(evpos("icc_crash") > p[15]);                                     /* the ICC step is marked (and read back) before the reset is attempted */
    assert(evpos("S2S0") > evpos("sfence"));                                /* stage 2 starts only after stage 1's commit */
    assert(pdf_ld32(FCRAM, PDF_OFF_STATE) == PDF_STATE_COMPLETE);
    assert((s2_u32(0) & 0x3f) == 0x3f && (s2_u32(4) & 0x1f) == 0x1f && s2_u32(8) == 0);        /* started 0-5, done 0-4, nothing failed; ICC has no done bit */
    assert(s2_u32(0xc) >= 12 && s2_u32(0x18) == 0);
    /* unmount: reverse mount order, only nullfs and bfs: dounmount5 (nullfs), 4 (nullfs), 3 (bfs user), 2 (bfs system); devfs, ufs, tmpfs untouched */
    assert(evpos("dounmount5") < evpos("dounmount4") && evpos("dounmount4") < evpos("dounmount3") && evpos("dounmount3") < evpos("dounmount2"));
    assert(evcount("dounmount0") == 0 && evcount("dounmount1") == 0 && evcount("dounmount6") == 0);
    assert(s2_u32(0x20 + 4 * PDF_S2_UNMOUNT) == ((4u << 16) | (4u << 8) | 0u));
    assert(s2_u32(0x20 + 4 * 8) == (1u << 31) && s2_u32(0x20 + 4 * 9) == (1u << 31) && s2_u32(0x20 + 4 * 10) == ((1u << 31) | (1u << 16) | (1u << 18)) && s2_u32(0x20 + 4 * 11) == ((1u << 31) | (1u << 16) | (1u << 18)));
    assert(*(uint64_t *)(image + PDA_NVME_GLOBAL) == 0 && icc_crash_calls >= 1 && icc_sends >= 1);
    assert(evcount("icc_send") == 1 && evcount("icc_crash") == 1);          /* ONE sender: the token kept the panicking CPU out */
    assert(image[PDA_BUFSHUT_DONE] == 1);
    ps5_panicdump_disarm(&b);

    /* a BFS whose flush failed ([bfs+0xec] != 0 after the unmount): the step fails, the sequence still completes */
    graceful_setup(&b);
    bfs_ec_after = 1;
    RUN(ps5_panicdump_entry(&f));
    assert((s2_u32(8) & (1u << PDF_S2_UNMOUNT)) && !(s2_u32(4) & (1u << PDF_S2_UNMOUNT)) && (s2_u32(4) & (1u << PDF_S2_NVME)) && (s2_u32(0) & (1u << PDF_S2_ICC)));
    assert((s2_u32(0x20 + 4 * 10) & (1u << 17)) && s2_u32(0x20 + 4 * PDF_S2_UNMOUNT) == ((4u << 16) | (3u << 8) | 1u));
    ps5_panicdump_disarm(&b);
    /* dounmount error codes are recorded per mount */
    graceful_setup(&b);
    unmount_rc = 16;                                                   /* EBUSY */
    RUN(ps5_panicdump_entry(&f));
    assert((s2_u32(0x20 + 4 * 8) & 0xffff) == 16 && (s2_u32(8) & (1u << PDF_S2_UNMOUNT)));
    ps5_panicdump_disarm(&b);
    /* guest / hostio refusals are recorded as failures and the sequence continues */
    graceful_setup(&b);
    stop_guest_rc = 16;
    hostio_rc = 16;
    RUN(ps5_panicdump_entry(&f));
    assert((s2_u32(8) & 3u) == 3u && s2_u32(0x20) == 16 && s2_u32(0x24) == 16 && (s2_u32(4) & (1u << PDF_S2_NVME)));
    ps5_panicdump_disarm(&b);
}

static void test_fallbacks(void)
{
    struct ps5_bases b = { (ps5_u64)(uintptr_t)image, (ps5_u64)(uintptr_t)image };
    struct pd_frame f = mkframe(1);

    /* bufshutdown hangs: the per-step watchdog (2.2 s) fires before the 4 s deadline; the panicking CPU resets exactly once */
    graceful_setup(&b);
    hang_step = PDF_S2_BUFSHUT;
    fast_time = 1;
    RUN(ps5_panicdump_entry(&f));
    assert(s2_u32(0x18) == 4 && (s2_u32(0) & (1u << PDF_S2_BUFSHUT)) && !(s2_u32(4) & (1u << PDF_S2_BUFSHUT)) && !(s2_u32(0) & (1u << PDF_S2_UNMOUNT)));
    assert(icc_sends == 1 && evcount("icc_send") == 1 && (s2_u32(0) & (1u << PDF_S2_ICC)));      /* the panicking CPU sent (the modelled console died in the call) */
    ps5_panicdump_disarm(&b);                                           /* releases the hung thread; it finishes its steps but must not send a second reset (token taken) */
    assert(evcount("icc_send") == 1);

    /* total deadline: slow steps eat the 3 s budget before any step limit: deadline_ms clamps to 3000..5000 */
    graceful_setup(&b);
    ps5_panicdump_set_deadline_ms(10);
    assert(pd_c.deadline_ms == 3000);
    ps5_panicdump_set_deadline_ms(99999);
    assert(pd_c.deadline_ms == 5000);
    ps5_panicdump_set_deadline_ms(3000);
    slow_hostio_cycles = 1700ull * 1596000ull;
    slow_bufshut_cycles = 1200ull * 1596000ull;                          /* 2.9 s gone */
    hang_step = PDF_S2_UNMOUNT;
    fast_time = 1;
    RUN(ps5_panicdump_entry(&f));
    assert(s2_u32(0x18) == 1 && (s2_u32(0) & (1u << PDF_S2_UNMOUNT)) && !(s2_u32(4) & (1u << PDF_S2_UNMOUNT)) && !(s2_u32(0) & (1u << PDF_S2_NVME)));
    assert(icc_sends == 1);
    ps5_panicdump_disarm(&b);

    /* the rescue thread is alive (heartbeat flag) but never picks the request up (it is wedged elsewhere): 600 ms of virtual time, then the reset, reason 2 */
    fresh();
    memset(&pd_c, 0, sizeof(pd_c));
    fail_thread_start = 1;
    assert(ps5_panicdump_arm(&b) == 0 && ps5_panicdump_set_mode(PDF_MODE_GRACEFUL) == 0);
    pd_c.alive = 1;                                                      /* claim a thread that does not exist */
    pd_c.depth = 0;
    fast_time = 1;
    RUN(ps5_panicdump_entry(&f));
    assert(s2_u32(0x18) == 2 && icc_sends == 3 && pd_c.req == 1);
    pd_c.alive = 0;
    ps5_panicdump_disarm(&b);
}

/* ---- the real pad, executed on the host ----------------------------------------------------------------------------------------------------------------------------- */
static sigjmp_buf sj;
static volatile uint64_t entry_seen, rec_seen, entry_frame[24];
static volatile uint64_t entry_rsp;
static volatile int fault_seen;
static void on_segv(int sig, siginfo_t *si, void *uc) { (void)sig; (void)si; (void)uc; fault_seen = 1; siglongjmp(sj, 1); }

static void pad_entry_stub(struct pd_frame *f)
{
    memcpy((void *)entry_frame, f, sizeof(*f));
    entry_rsp = (uint64_t)(uintptr_t)f;
    entry_seen++;
    siglongjmp(sj, 2);
}
static void pad_rec_stub(struct pd_frame *f)
{
    (void)f;
    rec_seen++;
    siglongjmp(sj, 3);
}

__attribute__((noinline)) static uint64_t call_pad(uint64_t fn, uint64_t rdi, uint64_t rsi, uint64_t *rbx_out, uint64_t *r12_out)
{
    static uint64_t rbx_after, r12_after;                                /* globals: the asm changes rsp, so a stack operand would be mis-addressed */
    uint64_t ret;

    __asm__ volatile(
        "push %%rbx\n\t push %%r12\n\t push %%r13\n\t push %%r14\n\t push %%r15\n\t push %%rbp\n\t"
        "movabs $0xb0b0b0b0b0b0b0b0, %%rbx\n\t movabs $0x1212121212121212, %%r12\n\t movabs $0x1313131313131313, %%r13\n\t movabs $0x1414141414141414, %%r14\n\t"
        "movabs $0x1515151515151515, %%r15\n\t movabs $0xbbbbbbbbbbbbbbb0, %%rbp\n\t"
        "sub $8, %%rsp\n\t"                    /* keep 16-byte alignment at the call */
        "call *%[fn]\n\t"
        "add $8, %%rsp\n\t"
        "mov %%rbx, %[rb]\n\t mov %%r12, %[r12]\n\t"
        "pop %%rbp\n\t pop %%r15\n\t pop %%r14\n\t pop %%r13\n\t pop %%r12\n\t pop %%rbx\n\t"
        : "=a"(ret), [rb] "=m"(rbx_after), [r12] "=m"(r12_after)
        : [fn] "r"(fn), "D"(rdi), "S"(rsi)
        : "rcx", "rdx", "r8", "r9", "r10", "r11", "memory", "cc");
    *rbx_out = rbx_after;
    *r12_out = r12_after;
    return ret;
}

static void *map_at(uint64_t addr)
{
    void *p = mmap((void *)(uintptr_t)addr, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

    return p == MAP_FAILED ? 0 : p;
}

static void test_pad_execution(void)
{
    static uint8_t pcpu[0x100] __attribute__((aligned(64)));
    uint8_t *padpg = map_at(0x24000), *vpg = map_at(0x802000), *ppg = map_at(0xc95000);
    struct pd_desc *d = &pd_desc;
    struct sigaction sa;
    uint64_t rbx, r12, r;
    uint8_t *pad;

    if (!padpg || !vpg || !ppg) {
        printf("ps5_panicdump_host: pad execution SKIPPED (cannot map low addresses)\n");
        return;
    }
    pad = padpg + (PD_PAD_BASE - 0x24000);
    memcpy(pad, pd_pad_code, PD_PAD_CODE_LEN);
    memset(pad + PD_PAD_CODE_LEN, 0, 8);
    memset(vpg, 0xcc, 0x1000);
    memset(ppg, 0xcc, 0x1000);
    memcpy(vpg + (0x802be6 - 0x802000), "\xb8\x34\x12\x00\x00\x41\x5f\x5d\xc3", 9);        /* stock continuation: mov eax,0x1234; pop r15; pop rbp; ret */
    memcpy(ppg + (0xc951a0 - 0xc95000), "\xb8\x78\x56\x00\x00\xc3", 6);                    /* stock panic(): mov eax,0x5678; ret */
    {   /* the stock replay at the pad is exactly the bytes P3 overwrites in 0x802be0..0x802be5 */
        static const uint8_t replay[] = { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57 };
        unsigned i, found = 0;

        for (i = 0; i + sizeof(replay) <= PD_PAD_CODE_LEN; i++)
            if (!memcmp(pad + i, replay, sizeof(replay)))
                found++;
        assert(found == 1);
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    memset(pcpu, 0, sizeof(pcpu));
    *(uint32_t *)(pcpu + 0x34) = 5;
    assert(syscall(SYS_arch_prctl, 0x1001 /* ARCH_SET_GS */, (unsigned long)pcpu) == 0);

    /* 1. slot zero: stock behaviour for both entries; callee-saved registers and the arguments are intact, the scratch ones are not promised */
    r = call_pad(PD_PAD_VPANIC, 0x38b5030, 0, &rbx, &r12);
    assert((uint32_t)r == 0x1234 && rbx == 0xb0b0b0b0b0b0b0b0ull && r12 == 0x1212121212121212ull);
    r = call_pad(PD_PAD_DF, 0xb, 0x1234, &rbx, &r12);
    assert((uint32_t)r == 0x5678 && rbx == 0xb0b0b0b0b0b0b0b0ull);
    /* 2. a slot that points at something without the magic (core gone, memory reused): stock */
    {
        static uint64_t junk[8] = { 0x1122334455667788ull, 1, 2, 3, 0, 5, 6, 7 };

        *(uint64_t *)(pad + PD_PAD_CODE_LEN) = (uint64_t)(uintptr_t)junk;
        r = call_pad(PD_PAD_VPANIC, 1, 2, &rbx, &r12);
        assert((uint32_t)r == 0x1234 && junk[3] == 3 && junk[3] == 3);
    }
    /* 3. a live descriptor with a zero entry or stack field: stock too */
    memset(d, 0, sizeof(*d));
    d->magic = PD_DESC_MAGIC;
    *(uint64_t *)(pad + PD_PAD_CODE_LEN) = (uint64_t)(uintptr_t)d;
    r = call_pad(PD_PAD_VPANIC, 1, 2, &rbx, &r12);
    assert((uint32_t)r == 0x1234 && d->claim == 0);
    d->entry = (uint64_t)(uintptr_t)pad_entry_stub;
    r = call_pad(PD_PAD_VPANIC, 1, 2, &rbx, &r12);
    assert((uint32_t)r == 0x1234 && d->claim == 0);
    /* 4. a valid descriptor: the pad claims (cpu 5 -> 6), switches to the static stack and calls entry(frame) with the registers of the caller */
    d->stack_top = (uint64_t)(uintptr_t)(pd_stack + PD_STACK_BYTES);
    d->rec_entry = (uint64_t)(uintptr_t)pad_rec_stub;
    d->rec_stack_top = (uint64_t)(uintptr_t)(pd_rstack + PD_RSTACK_BYTES);
    memset((void *)entry_frame, 0, sizeof(entry_frame));
    if (sigsetjmp(sj, 1) == 0) {
        (void)call_pad(PD_PAD_VPANIC, 0x38b5030, 0, &rbx, &r12);
        assert(!"returned");
    }
    assert(entry_seen == 1 && d->claim == 6);
    assert(entry_rsp >= (uint64_t)(uintptr_t)pd_stack && entry_rsp < (uint64_t)(uintptr_t)(pd_stack + PD_STACK_BYTES) && sizeof(struct pd_frame) == 19 * 8);
    {
        const struct pd_frame *f = (const struct pd_frame *)(uintptr_t)entry_frame;
        const uint64_t ret_after = *(const uint64_t *)(uintptr_t)f->rsp_old;

        assert(f->kind == 1 && f->rbx == 0xb0b0b0b0b0b0b0b0ull && f->r12 == 0x1212121212121212ull && f->r13 == 0x1313131313131313ull && f->r14 == 0x1414141414141414ull &&
               f->r15 == 0x1515151515151515ull && f->rbp == 0xbbbbbbbbbbbbbbb0ull && f->rdi == 0x38b5030 && f->rsi == 0);
        assert(f->rip == ret_after && f->r9 == (uint64_t)(uintptr_t)d && f->r10 == d->entry && (f->rflags & 2));
    }
    /* 5. the #DF entry gives kind 2 (after releasing the claim) */
    d->claim = 0;
    if (sigsetjmp(sj, 1) == 0) {
        (void)call_pad(PD_PAD_DF, 0xb, 0x1234, &rbx, &r12);
        assert(!"returned");
    }
    assert(entry_seen == 2 && ((const struct pd_frame *)(uintptr_t)entry_frame)->kind == 2 && d->claim == 6);
    /* 6. the SAME cpu again (a fault inside the dump): the recursion entry on the recursion stack */
    if (sigsetjmp(sj, 1) == 0) {
        (void)call_pad(PD_PAD_VPANIC, 1, 2, &rbx, &r12);
        assert(!"returned");
    }
    assert(rec_seen == 1 && entry_seen == 2);
    /* 7. another cpu: parks with `sti` (privileged on the host: the fault is the proof it got there) at the loser label */
    *(uint32_t *)(pcpu + 0x34) = 9;
    fault_seen = 0;
    if (sigsetjmp(sj, 1) == 0) {
        (void)call_pad(PD_PAD_VPANIC, 1, 2, &rbx, &r12);
        assert(!"returned");
    }
    assert(fault_seen && rec_seen == 1 && entry_seen == 2);
    /* 8. disarmed again: the slot is 0 -> stock */
    memset(pad + PD_PAD_CODE_LEN, 0, 8);
    r = call_pad(PD_PAD_VPANIC, 1, 2, &rbx, &r12);
    assert((uint32_t)r == 0x1234);
    printf("ps5_panicdump_host: pad executed on the host (stock x4, claim, kind, recursion, loser)\n");
}

int main(void)
{
    main_pt = pthread_self();
    assert(ps5_fw_bind_golden() == 0);
    ps5_panicdiag_set_sync(sync_stub);
    test_stage1_content();
    test_torn();
    test_wrong_softc();
    test_overflow();
    test_recursion();
    test_mode_and_hooks();
    test_quiesce();
    test_graceful();
    test_fallbacks();
    test_pad_execution();
    printf("ps5_panicdump_host ok\n");
    return 0;
}
