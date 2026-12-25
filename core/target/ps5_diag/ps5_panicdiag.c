/*
 * ps5_panicdiag.c - see ps5_panicdiag.h.  TEMPORARY 10.60 panic diagnostic.  Position independent, no libc.
 *
 * All offsets are raw kernel image offsets (add the text base).  Evidence for each is in the panic-path review; the stock bytes below are copied from kernel_1060.bin.
 */
#include "ps5_panicdiag.h"
#include "ps5_panicdump.h"
#include "../ps5/ps5_fw.h"
#define PD_PAD_WANT_CODE 1
#include "ps5_panicdump_pad.inc"

#define PD_HIDDEN __attribute__((visibility("hidden")))
extern int lkl_printf(const char *fmt, ...) PD_HIDDEN;
extern int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) PD_HIDDEN;

#define PD_FIRMWARE_1060   0x10600006ull

/* Data the reader looks at (TEXT_BASE + offset, KNOWN_FACTS 55). */
#define PD_PANICSTR        0x38b5170ull      /* panicstr: pointer, non-zero once panic() ran */
#define PD_PANICBUF        0x38b5060ull      /* vpanic's vsnprintf buffer */
#define PD_PANICBUF_LEN    0x100u
#define PD_REC             0x38b53b8ull      /* Sony's static system-error record (written by 0x802f70 before systemdump) */
#define PD_REC_END         0x38b5568ull      /* 54 qwords = nine lines of six */
#define PD_OWNER           0x38b62e0ull      /* dump-owner lock word */
#define PD_MSGBUFTRIGGER   0x33e9e38ull      /* msgbuftrigger: printf sets it only while panicstr is zero */
#define PD_TEXT_BYTES      0xcc0000ull       /* kernel text size, for decoding code addresses in the record */
#define PD_REC_QWORDS      ((unsigned)((PD_REC_END - PD_REC) / 8))
/* record slots written by 0x802f70 from the trap frame (frame +0x30 rax, +0x38 rbx, +0x18 rcx, +0x10 rdx, +0x100 rsp, +0x40 rbp, +8 rsi, +0 rdi, +0xe8 rip) */
#define PD_SLOT(addr)      ((unsigned)(((addr) - PD_REC) / 8))
#define PD_RAX             0x38b53d8ull
#define PD_RBX             0x38b53e0ull
#define PD_RCX             0x38b53e8ull
#define PD_RDX             0x38b53f0ull
#define PD_RSP             0x38b53f8ull
#define PD_RBP             0x38b5400ull
#define PD_RSI             0x38b5408ull
#define PD_RDI             0x38b5410ull
#define PD_RIP             0x38b5418ull
#define PD_LBR_FROM        0x38b5528ull
#define PD_LBR_TO          0x38b5530ull

#define PD_MAX_SITES       8u
#define PD_REPORT_FULL     3u                /* full record dump on the first emissions, then every PD_REPORT_EVERY-th */
#define PD_REPORT_EVERY    64u
#define PD_EMIT_TSC        (80ull * 1596000ull)   /* 80 ms of the PS5 TSC (1.596 GHz, KNOWN_FACTS 32) between emissions */
#define PD_TEXT_CHUNK      100u

struct pd_site {
    ps5_u32 off, vlen, wlen;
    ps5_u8 fill;                             /* non-zero: the stock bytes are `vlen` copies of it (stripped-function int3 hole) */
    ps5_u8 stock[16], patch[16];
    const ps5_u8 *wbytes;                    /* when set, the wlen patch bytes come from here instead of patch[] (the landing pad) */
    const char *name;
};

/* rel32 of a jump/call at `at` (5 bytes long) to the pad entry `to`, as four bytes */
#define PD_REL(at, to, n) ((ps5_u8)((((ps5_u32)((to) - ((at) + 5u))) >> (8 * (n))) & 0xffu))

/* Order = install order (the landing pad first, so no patch ever points at unwritten pad bytes); removal runs it backwards.  The pad slot (8 bytes after the pad code) is not a site: ps5_panicdump_arm
 * writes it last and ps5_panicdump_disarm zeroes it first; install zeroes it before any patch goes live. */
static const struct pd_site pd_sites[] = {
    { PD_PAD_BASE, PD_PAD_CODE_LEN, PD_PAD_CODE_LEN, 0xcc, { 0 }, { 0 }, pd_pad_code,
      "pad" },                               /* ps5_panicdump_pad.S in the stripped 0xcc hole */
    { 0x802ffeu, 5u, 5u, 0, { 0xe8, 0x5d, 0xfa, 0x23, 0x00 }, { 0x0f, 0x1f, 0x44, 0x00, 0x00 }, (const ps5_u8 *)0,
      "N1 trap icc-crash-flag" },            /* call 0xa42a60 (ICC "in crash": every other ICC user would hang) -> 5-byte nop */
    { 0x8030c2u, 5u, 5u, 0, { 0xe8, 0x59, 0x57, 0xad, 0xff }, { 0x0f, 0x1f, 0x44, 0x00, 0x00 }, (const ps5_u8 *)0,
      "N2 trap emc-crash-begin" },           /* call 0x2d8820 (ICC service 7 cmd 1) -> nop */
    { 0x8030ccu, 5u, 5u, 0, { 0xe8, 0xbf, 0x56, 0xad, 0xff }, { 0x0f, 0x1f, 0x44, 0x00, 0x00 }, (const ps5_u8 *)0,
      "N3 trap emc-crash-begin2" },          /* call 0x2d8790(5) (ICC service 7 cmd 0, arg 5) -> nop */
    { 0x80333fu, 7u, 7u, 0, { 0xe8, 0x6c, 0xe4, 0xff, 0xff, 0x0f, 0x0b },
      { 0x50, 0x9d, 0xe9, 0x52, 0xfc, 0xff, 0xff }, (const ps5_u8 *)0,
      "P1 trap-dump-return" },               /* call systemdump; ud2  ->  push rax; popfq; jmp 0x802f98 (the routine's own epilogue) */
    { 0x802be0u, 13u, 5u, 0, { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x89, 0xf3, 0xe8 },
      { 0xe9, PD_REL(0x802be0u, PD_PAD_VPANIC, 0), PD_REL(0x802be0u, PD_PAD_VPANIC, 1), PD_REL(0x802be0u, PD_PAD_VPANIC, 2), PD_REL(0x802be0u, PD_PAD_VPANIC, 3) }, (const ps5_u8 *)0,
      "P3 vpanic-dump" },                    /* jmp pad_vpanic (the pad replays push rbp; mov rbp,rsp; push r15 and rejoins at 0x802be6 when the core is gone) */
    { 0x42ce46u, 5u, 5u, 0, { 0xe8, 0x55, 0x83, 0x86, 0x00 },
      { 0xe8, PD_REL(0x42ce46u, PD_PAD_DF, 0), PD_REL(0x42ce46u, PD_PAD_DF, 1), PD_REL(0x42ce46u, PD_PAD_DF, 2), PD_REL(0x42ce46u, PD_PAD_DF, 3) }, (const ps5_u8 *)0,
      "P4 df-panic" },                       /* call pad_df (stock: jmp 0xc951a0 = panic) */
};
#define PD_NSITES ((unsigned)(sizeof(pd_sites) / sizeof(pd_sites[0])))
_Static_assert(sizeof(pd_sites) / sizeof(pd_sites[0]) <= PD_MAX_SITES, "site table");

/* P2 is not in the table: ps5_panicdump_set_mode flips it at runtime (PARK/GRACEFUL keep the other CPUs running, IMMEDIATE wants Sony's stop). */
#define PD_P2_OFF   0xaff5e0u
#define PD_P2_LEN   11u
#define PD_P2_WLEN  3u
static const ps5_u8 pd_p2_stock[PD_P2_LEN] = { 0x55, 0x48, 0x89, 0xe5, 0xbe, 0xff, 0x00, 0x00, 0x00, 0x5d, 0xe9 };
static const ps5_u8 pd_p2_patch[PD_P2_WLEN] = { 0x31, 0xc0, 0xc3 };   /* xor eax,eax; ret */

static ps5_u64 pd_text;                      /* set by a successful install: the reader's base */
static int pd_installed;
static ps5_u32 pd_polls;
static ps5_u64 pd_rec_base;                  /* hash of Sony's crash record when the patch went in: a different hash later means a trap or panic wrote it */
static ps5_u32 pd_crash_n;
static ps5_u64 pd_crash_last;

/* Kernel text is directly writable (user, 2026-12-13; the same stores the CFI routes use): plain volatile loads and stores at text + raw offset. */
static ps5_u8 pd_rd8(ps5_u64 a)
{
    return *(const volatile ps5_u8 *)(unsigned long)a;
}

static void pd_wr8(ps5_u64 a, ps5_u8 v)
{
    *(volatile ps5_u8 *)(unsigned long)a = v;
}

/* After text stores: invalidate the kernel pmap's TLB entries on every CPU and run the all-core instruction synchronisation (the sequence the CFI routes use after their text writes). */
static void pd_sync_kernel(ps5_u64 text)
{
    ((void (*)(void *))(unsigned long)(text + ps5_fw(PS5_FW_PS5_FUNC_PMAP_INVALIDATE_ALL)))((void *)(unsigned long)(text + ps5_fw(PS5_FW_PS5_DATA_KERNEL_PMAP)));
    ((void (*)(void))(unsigned long)(text + ps5_fw(PS5_FW_PS5_FUNC_ALL_CORE_INSTRUCTION)))();
}

static void (*pd_sync)(ps5_u64 text) = pd_sync_kernel;

void ps5_panicdiag_set_sync(void (*sync)(ps5_u64 text))
{
    pd_sync = sync ? sync : pd_sync_kernel;
}

static ps5_u8 pd_stock_byte(const struct pd_site *s, unsigned i)
{
    return s->fill ? s->fill : s->stock[i];
}

static ps5_u8 pd_patch_byte(const struct pd_site *s, unsigned i)
{
    return s->wbytes ? s->wbytes[i] : s->patch[i];
}

/* 1 = the site holds the stock bytes (patched = 0) or our patch followed by the untouched stock tail (patched = 1).  the first mismatching byte goes to bad, its values to have and want. */
static int pd_match(ps5_u64 text, const struct pd_site *s, int patched, unsigned *bad, ps5_u8 *have, ps5_u8 *want)
{
    unsigned i;

    for (i = 0; i < s->vlen; i++) {
        const ps5_u8 w = (patched && i < s->wlen) ? pd_patch_byte(s, i) : pd_stock_byte(s, i);
        const ps5_u8 h = pd_rd8(text + s->off + i);

        if (h != w) {
            *bad = i;
            *have = h;
            *want = w;
            return 0;
        }
    }
    return 1;
}

/* Write `patched` (1) or the stock bytes (0) into every site: the first byte last, so a CPU never sees a half-written first instruction byte followed by new operands. */
static void pd_write(ps5_u64 text, int patched, int forward)
{
    unsigned n;

    for (n = 0; n < PD_NSITES; n++) {
        const struct pd_site *s = &pd_sites[forward ? n : PD_NSITES - 1 - n];
        unsigned i;

        for (i = 1; i < s->wlen; i++)
            pd_wr8(text + s->off + i, patched ? pd_patch_byte(s, i) : pd_stock_byte(s, i));
        pd_wr8(text + s->off, patched ? pd_patch_byte(s, 0) : pd_stock_byte(s, 0));
    }
}

/* The 8-byte pad slot after the pad code: zeroed before any patch goes live (a pointer left by a killed loader must not be believed), 0xcc again once the pad is out. */
static void pd_slot_fill(ps5_u64 text, ps5_u8 v)
{
    unsigned i;

    for (i = 0; i < 8; i++)
        pd_wr8(text + PD_PAD_SLOT + i, v);
}

/* One pass over every site.  install = 1 moves stock -> patched, install = 0 patched -> stock; a state that is already the target is success without a write.  Returns 0 or a ps5_panicdiag.h code. */
static int pd_run(ps5_u64 text, int install)
{
    unsigned n, in_target = 0, in_other = 0;
    int rc = 0;

    for (n = 0; n < PD_NSITES; n++) {
        const struct pd_site *s = &pd_sites[n];
        unsigned bad = 0;
        ps5_u8 have = 0, want = 0;
        const int stock = pd_match(text, s, 0, &bad, &have, &want);
        int patched = 0;

        if (!stock) {
            const unsigned sbad = bad;
            const ps5_u8 shave = have, swant = want;

            patched = pd_match(text, s, 1, &bad, &have, &want);
            if (!patched) {
                lkl_printf("ps5: panicdiag: %s: site %u (%s, +%x) matches neither stock nor patched: byte %u have %02x, stock %02x; nothing written\n",
                           install ? "NOT installed" : "NOT removed", n, s->name, s->off, sbad, shave, swant);
                return 2;
            }
        }
        if (install ? patched : stock)
            in_target++;
        else
            in_other++;
    }
    if (in_target == PD_NSITES)                            /* already in the requested state */
        return 0;
    if (in_other != PD_NSITES) {                           /* a mix: something else has been writing here */
        lkl_printf("ps5: panicdiag: %s: %u of %u sites already in the target state (mixed); nothing written\n", install ? "NOT installed" : "NOT removed", in_target, PD_NSITES);
        return 2;
    }
    if (install)
        pd_slot_fill(text, 0x00);
    pd_write(text, install, install);
    if (!install)
        pd_slot_fill(text, 0xcc);
    pd_sync(text);
    for (n = 0; n < PD_NSITES; n++) {
        unsigned bad = 0;
        ps5_u8 have = 0, want = 0;

        if (!pd_match(text, &pd_sites[n], install, &bad, &have, &want)) {
            lkl_printf("ps5: panicdiag: read-back mismatch at site %u (%s, +%x) byte %u: have %02x want %02x; restoring\n", n, pd_sites[n].name, pd_sites[n].off, bad, have, want);
            rc = 5;
        }
    }
    if (rc) {
        pd_write(text, !install, !install);
        pd_slot_fill(text, install ? 0xcc : 0x00);
        pd_sync(text);
    }
    return rc;
}

/* Fold of Sony's 54-qword crash record (non-zero entries only change it when something wrote it). */
static ps5_u64 pd_rec_hash(ps5_u64 text)
{
    ps5_u64 h = 0xcbf29ce484222325ull;
    unsigned i;

    for (i = 0; i < PD_REC_QWORDS; i++) {
        h ^= *(const volatile ps5_u64 *)(unsigned long)(text + PD_REC + 8ull * i);
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

/* The single P2 site: 1 = patched, 0 = stock, -1 = neither (something else wrote it). */
static int pd_p2_state(ps5_u64 text)
{
    unsigned i;
    int stock = 1, patched = 1;

    for (i = 0; i < PD_P2_LEN; i++) {
        const ps5_u8 h = pd_rd8(text + PD_P2_OFF + i);

        if (h != pd_p2_stock[i])
            stock = 0;
        if (h != (i < PD_P2_WLEN ? pd_p2_patch[i] : pd_p2_stock[i]))
            patched = 0;
    }
    return stock ? 0 : (patched ? 1 : -1);
}

int ps5_panicdiag_set_stop_cpus(const struct ps5_bases *b, int stock)
{
    unsigned i;
    const int want = stock ? 0 : 1, have = pd_p2_state(b->text);

    if (have < 0) {
        lkl_printf("ps5: panicdiag: P2 (stop_cpus_hard, +%x) matches neither stock nor patched: not changed\n", PD_P2_OFF);
        return 2;
    }
    if (have == want)
        return 0;
    for (i = 1; i < PD_P2_WLEN; i++)
        pd_wr8(b->text + PD_P2_OFF + i, want ? pd_p2_patch[i] : pd_p2_stock[i]);
    pd_wr8(b->text + PD_P2_OFF, want ? pd_p2_patch[0] : pd_p2_stock[0]);
    pd_sync(b->text);
    if (pd_p2_state(b->text) != want) {
        lkl_printf("ps5: panicdiag: P2 read-back mismatch\n");
        return 5;
    }
    return 0;
}

int ps5_panicdiag_install(const struct ps5_bases *b)
{
    const ps5_u64 fw = ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE);
    int rc;

    if (fw != PD_FIRMWARE_1060) {
        lkl_printf("ps5: panicdiag: skipped (firmware %llx is not 10.60)\n", fw);
        return 1;
    }
    rc = pd_run(b->text, 1);
    if (rc) {
        lkl_printf("ps5: panicdiag: install failed rc=%d (the kernel is as it was)\n", rc);
        return rc;
    }
    pd_text = b->text;
    __atomic_store_n(&pd_rec_base, pd_rec_hash(b->text), __ATOMIC_RELAXED);
    __atomic_store_n(&pd_crash_n, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&pd_installed, 1, __ATOMIC_RELEASE);
    lkl_printf("ps5: panicdiag: installed (%u sites, read back; pad=%llx)\n", PD_NSITES, b->text + PD_PAD_BASE);
    rc = ps5_panicdump_arm(b);
    if (rc)
        lkl_printf("ps5: panicdiag: panicdump not armed (rc=%d): the pad replays stock behaviour\n", rc);
    return 0;
}

int ps5_panicdiag_remove(const struct ps5_bases *b)
{
    int rc;

    if (ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE) != PD_FIRMWARE_1060)
        return 0;
    __atomic_store_n(&pd_installed, 0, __ATOMIC_RELEASE);      /* the reader stops first: nothing reads while the patch comes out */
    ps5_panicdump_disarm(b);                                   /* pad slot zero first, then the rescue thread is stopped and joined */
    rc = ps5_panicdiag_set_stop_cpus(b, 1);
    if (rc == 0)
        rc = pd_run(b->text, 0);
    lkl_printf("ps5: panicdiag: %s rc=%d\n", rc == 0 ? "removed (stock bytes verified)" : "NOT removed", rc);
    return rc;
}

void ps5_panicdiag_leave(const struct ps5_bases *b)
{
    (void)b;
    if (!__atomic_exchange_n(&pd_installed, 0, __ATOMIC_ACQ_REL))
        return;
    ps5_panicdump_leave();
}

static ps5_u64 pd_rd(ps5_u64 off)
{
    return *(const volatile ps5_u64 *)(unsigned long)(pd_text + off);
}

static void pd_dump_record(void)
{
    unsigned i, k;
    ps5_u64 rec[PD_REC_QWORDS];

    for (i = 0; i < PD_REC_QWORDS; i++)
        rec[i] = pd_rd(PD_REC + 8ull * i);
    lkl_printf("ps5: panicdiag: regs rip=%llx rsp=%llx rbp=%llx rax=%llx rbx=%llx\n", rec[PD_SLOT(PD_RIP)], rec[PD_SLOT(PD_RSP)], rec[PD_SLOT(PD_RBP)], rec[PD_SLOT(PD_RAX)], rec[PD_SLOT(PD_RBX)]);
    lkl_printf("ps5: panicdiag: regs rcx=%llx rdx=%llx rsi=%llx rdi=%llx lbr=%llx>%llx owner=%llx\n", rec[PD_SLOT(PD_RCX)], rec[PD_SLOT(PD_RDX)], rec[PD_SLOT(PD_RSI)], rec[PD_SLOT(PD_RDI)],
               pd_rd(PD_LBR_FROM), pd_rd(PD_LBR_TO), pd_rd(PD_OWNER));
    lkl_printf("ps5: panicdiag: text=%llx (code addresses below are text+offset)\n", pd_text);
    for (i = 0; i < PD_REC_QWORDS; i += 6) {
        lkl_printf("ps5: panicdiag: rec+%03x %016llx %016llx %016llx %016llx %016llx %016llx\n", i * 8u,
                   rec[i], i + 1 < PD_REC_QWORDS ? rec[i + 1] : 0, i + 2 < PD_REC_QWORDS ? rec[i + 2] : 0,
                   i + 3 < PD_REC_QWORDS ? rec[i + 3] : 0, i + 4 < PD_REC_QWORDS ? rec[i + 4] : 0, i + 5 < PD_REC_QWORDS ? rec[i + 5] : 0);
    }
    /* Code addresses in the record (the saved backtrace, rip, return addresses) as kernel-text offsets: three per line. */
    for (i = 0, k = 0; i < PD_REC_QWORDS; i++) {
        const ps5_u64 v = rec[i];

        if (v < pd_text || v - pd_text >= PD_TEXT_BYTES)
            continue;
        lkl_printf("ps5: panicdiag: tx rec+%03x=text+%llx\n", i * 8u, v - pd_text);
        k++;
        if (k == 24)
            break;
    }
}

/* The reader is called from the guest's timer programming (host_timer.c) and must be cheap until a panic exists: one load.  Once panicstr is set it emits at once and then every PD_EMIT_MS, because
 * the panicking console is expected to die shortly after: the first line already carries the panic site (rip, rsp, rbp, rax) and the panic text follows; Sony's whole crash record is dumped on
 * the first PD_REPORT_FULL emissions and every PD_REPORT_EVERY-th after that. */
static ps5_u64 pd_now_tsc(void)
{
    ps5_u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((ps5_u64)hi << 32) | lo;
}

static ps5_u64 (*pd_clock)(void) = pd_now_tsc;
static ps5_u64 pd_last;

void ps5_panicdiag_set_clock(ps5_u64 (*clock)(void))
{
    pd_clock = clock ? clock : pd_now_tsc;
}

void ps5_panicdiag_poll(void)
{
    ps5_u64 ps, now;
    ps5_u32 seq;
    char text[PD_PANICBUF_LEN + 1];
    unsigned i;

    if (!__atomic_load_n(&pd_installed, __ATOMIC_ACQUIRE))
        return;
    ps = pd_rd(PD_PANICSTR);
    if (ps == 0)
        return;
    now = pd_clock();
    if (pd_polls != 0 && now - pd_last < PD_EMIT_TSC)
        return;
    pd_last = now;
    seq = __atomic_add_fetch(&pd_polls, 1, __ATOMIC_RELAXED);
    for (i = 0; i < PD_PANICBUF_LEN; i++) {
        const ps5_u8 c = pd_rd8(pd_text + PD_PANICBUF + i);

        if (c == 0)
            break;
        text[i] = (c >= 0x20 && c < 0x7f) ? (char)c : ' ';
    }
    text[i] = 0;
    lkl_printf("ps5: panicdiag: PANIC n=%u panicstr=%llx rip=%llx rsp=%llx rbp=%llx rax=%llx text=%llx\n", seq, ps, pd_rd(PD_RIP), pd_rd(PD_RSP), pd_rd(PD_RBP), pd_rd(PD_RAX), pd_text);
    for (i = 0; text[i] != 0; i += PD_TEXT_CHUNK) {          /* lkl_printf formats into 200 bytes: the panic text goes out in chunks */
        char chunk[PD_TEXT_CHUNK + 1];
        unsigned k;

        for (k = 0; k < PD_TEXT_CHUNK && text[i + k] != 0; k++)
            chunk[k] = text[i + k];
        chunk[k] = 0;
        lkl_printf("ps5: panicdiag: PANIC n=%u msg[%u]=\"%s\"\n", seq, i, chunk);
    }
    if (seq <= PD_REPORT_FULL || seq % PD_REPORT_EVERY == 0)
        pd_dump_record();
    /* printf sets msgbuftrigger only while panicstr == 0, so a reader blocked on the FreeBSD-style log device is never woken by anything printed after the panic: set it by hand. */
    pd_wr8(pd_text + PD_MSGBUFTRIGGER, 1);
}

/* ---- crash report for the pf heartbeat thread (collect-pf95b: 0 `panicdiag: PANIC` lines in 34 sessions that had the patch, 14 of them deaths) -------------------
 * The reader above runs from the guest's timer programming and writes through lkl_printf, so it needs a live guest, the lease, the compositor's console-ring read (up to a
 * second) and the TCP stream; and it keys on panicstr alone.  Three ways to die leave it silent: a double fault (P4 parks with `cli; hlt` before panic() sets panicstr), a fatal trap
 * whose CPU held the lease (the guest never programs another timer), and any death whose report would have to cross the TCP stream in the last second.  This function has none of those
 * dependencies: the pf heartbeat thread (ps5_pf.c, a core kthread, no guest, no lease) calls it every tick, it reads panicstr, the dump-owner word and a hash of Sony's crash record
 * (written by 0x802f70 on both the trap and the double-fault funnel), and while any of them shows a crash it hands lines to `sink` at most every PD_CRASH_MS: the registers and
 * LBR from the record, the panic text, and on the first emissions the whole record.  The frontend forwards them by UDP within 20 ms (common/ps5log gasp channel).
 * Returns 0 when nothing happened (cheap: three loads and a 54-word fold), else the state bits (1 panicstr set, 2 Sony's record changed, 4 dump-owner word set). */
#define PD_CRASH_MS 20u
#define PD_CRASH_TSC (PD_CRASH_MS * 1596000ull)
#define PD_CRASH_LINE 480u

static void pd_crash_line(void (*sink)(const char *s, int n), const char *fmt, ps5_u64 a, ps5_u64 b, ps5_u64 c, ps5_u64 d, ps5_u64 e, ps5_u64 f, ps5_u64 g, ps5_u64 h)
{
    char line[PD_CRASH_LINE];
    int n = host_snprintf(line, sizeof(line) - 1, fmt, a, b, c, d, e, f, g, h);

    if (n <= 0)
        return;
    if ((unsigned)n >= sizeof(line) - 1)
        n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    sink(line, n);
}

unsigned ps5_panicdiag_crash_report(void (*sink)(const char *s, int n))
{
    ps5_u64 ps, owner, hash, now;
    unsigned state, n, i, k;
    ps5_u64 rec[PD_REC_QWORDS];

    if (!sink || !__atomic_load_n(&pd_installed, __ATOMIC_ACQUIRE))
        return 0;
    ps = pd_rd(PD_PANICSTR);
    owner = pd_rd(PD_OWNER);
    hash = pd_rec_hash(pd_text);
    state = (ps ? 1u : 0u) | (hash != __atomic_load_n(&pd_rec_base, __ATOMIC_RELAXED) ? 2u : 0u) | (owner ? 4u : 0u);
    if (!state)
        return 0;
    now = pd_clock();
    n = __atomic_load_n(&pd_crash_n, __ATOMIC_RELAXED);
    if (n != 0 && now - pd_crash_last < PD_CRASH_TSC)
        return state;
    pd_crash_last = now;
    __atomic_store_n(&pd_crash_n, ++n, __ATOMIC_RELAXED);
    for (i = 0; i < PD_REC_QWORDS; i++)
        rec[i] = pd_rd(PD_REC + 8ull * i);
    pd_crash_line(sink, "pf core crash n=%llu state=%llx panicstr=%llx owner=%llx tsc=%llx text=%llx lbr=%llx>%llx", n, state, ps, owner, now, pd_text, pd_rd(PD_LBR_FROM), pd_rd(PD_LBR_TO));
    pd_crash_line(sink, "pf core crash n=%llu rip=%llx rsp=%llx rbp=%llx rax=%llx rbx=%llx rcx=%llx rdx=%llx", n, rec[PD_SLOT(PD_RIP)], rec[PD_SLOT(PD_RSP)], rec[PD_SLOT(PD_RBP)], rec[PD_SLOT(PD_RAX)],
                  rec[PD_SLOT(PD_RBX)], rec[PD_SLOT(PD_RCX)], rec[PD_SLOT(PD_RDX)]);
    pd_crash_line(sink, "pf core crash n=%llu rsi=%llx rdi=%llx rip_text=%llx rec_hash=%llx", n, rec[PD_SLOT(PD_RSI)], rec[PD_SLOT(PD_RDI)], rec[PD_SLOT(PD_RIP)] - pd_text, hash, 0, 0, 0);
    if (ps) {                                                /* the panic text, 100 bytes per line (the relay carries 1100) */
        char text[PD_PANICBUF_LEN + 1];

        for (i = 0; i < PD_PANICBUF_LEN; i++) {
            const ps5_u8 c = pd_rd8(pd_text + PD_PANICBUF + i);

            if (c == 0)
                break;
            text[i] = (c >= 0x20 && c < 0x7f && c != '"') ? (char)c : ' ';
        }
        text[i] = 0;
        for (i = 0; text[i] != 0; i += PD_TEXT_CHUNK) {
            char chunk[PD_TEXT_CHUNK + 1], line[PD_CRASH_LINE];
            int len;

            for (k = 0; k < PD_TEXT_CHUNK && text[i + k] != 0; k++)
                chunk[k] = text[i + k];
            chunk[k] = 0;
            len = host_snprintf(line, sizeof(line) - 2, "pf core crash n=%u msg[%u]=\"%s\"", n, i, chunk);
            if (len > 0) {
                if ((unsigned)len >= sizeof(line) - 2)
                    len = (int)sizeof(line) - 3;
                line[len++] = '\n';
                sink(line, len);
            }
        }
    }
    if (n <= PD_REPORT_FULL) {                               /* the whole record, six qwords per line, then the code addresses in it as kernel-text offsets */
        for (i = 0; i < PD_REC_QWORDS; i += 6)
            pd_crash_line(sink, "pf core crash n=%llu rec+%llx %llx %llx %llx %llx %llx %llx", n, i * 8ull, rec[i], i + 1 < PD_REC_QWORDS ? rec[i + 1] : 0,
                          i + 2 < PD_REC_QWORDS ? rec[i + 2] : 0, i + 3 < PD_REC_QWORDS ? rec[i + 3] : 0, i + 4 < PD_REC_QWORDS ? rec[i + 4] : 0,
                          i + 5 < PD_REC_QWORDS ? rec[i + 5] : 0);
        for (i = 0, k = 0; i < PD_REC_QWORDS && k < 24; i++) {
            const ps5_u64 v = rec[i];

            if (v < pd_text || v - pd_text >= PD_TEXT_BYTES)
                continue;
            pd_crash_line(sink, "pf core crash n=%llu tx rec+%llx=text+%llx", n, i * 8ull, v - pd_text, 0, 0, 0, 0, 0);
            k++;
        }
    }
    return state;
}
