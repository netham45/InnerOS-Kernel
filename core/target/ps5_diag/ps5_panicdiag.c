/*
 * ps5_panicdiag.c - see ps5_panicdiag.h.  TEMPORARY 10.60 panic diagnostic.  Position independent, no libc.
 *
 * All offsets are raw kernel image offsets (add the text base).  Evidence for each is in the panic-path review; the stock bytes below are copied from kernel_1060.bin.
 */
#include "ps5_panicdiag.h"
#include "../ps5/ps5_fw.h"

#define PD_HIDDEN __attribute__((visibility("hidden")))
extern int lkl_printf(const char *fmt, ...) PD_HIDDEN;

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
    const char *name;
};

/* Order = install order (stubs first, so no patch ever points at an unwritten stub); removal runs it backwards. */
static const struct pd_site pd_sites[] = {
    { 0x24230u, 0x20u, 13u, 0xcc, { 0 },
      { 0x31, 0xc0, 0x48, 0x89, 0x05, 0xa7, 0x20, 0x89, 0x03, 0xfb, 0xf4, 0xeb, 0xfd },
      "park" },                              /* xor eax,eax; mov [rip+d],rax (owner lock 0x38b62e0 := 0); sti; hlt; jmp .-1 */
    { 0x24260u, 0x20u, 4u, 0xcc, { 0 },
      { 0xfa, 0xf4, 0xeb, 0xfd },
      "dfpark" },                            /* cli; hlt; jmp .-1 */
    { 0x80333fu, 7u, 7u, 0, { 0xe8, 0x6c, 0xe4, 0xff, 0xff, 0x0f, 0x0b },
      { 0x50, 0x9d, 0xe9, 0x52, 0xfc, 0xff, 0xff },
      "P1 trap-dump-return" },               /* call systemdump; ud2  ->  push rax; popfq; jmp 0x802f98 (the routine's own epilogue) */
    { 0xaff5e0u, 11u, 3u, 0, { 0x55, 0x48, 0x89, 0xe5, 0xbe, 0xff, 0x00, 0x00, 0x00, 0x5d, 0xe9 },
      { 0x31, 0xc0, 0xc3 },
      "P2 stop_cpus_hard" },                 /* xor eax,eax; ret */
    { 0x802be0u, 13u, 5u, 0, { 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x89, 0xf3, 0xe8 },
      { 0xe9, 0x4b, 0x16, 0x82, 0xff },
      "P3 vpanic-dump" },                    /* jmp 0x24230 */
    { 0x42ce46u, 5u, 5u, 0, { 0xe8, 0x55, 0x83, 0x86, 0x00 },
      { 0xe8, 0x15, 0x74, 0xbf, 0xff },
      "P4 df-panic" },                       /* call 0x24260 */
};
#define PD_NSITES ((unsigned)(sizeof(pd_sites) / sizeof(pd_sites[0])))
_Static_assert(sizeof(pd_sites) / sizeof(pd_sites[0]) <= PD_MAX_SITES, "site table");

static ps5_u64 pd_text;                      /* set by a successful install: the reader's base */
static int pd_installed;
static ps5_u32 pd_polls;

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

/* 1 = the site holds the stock bytes (patched = 0) or our patch followed by the untouched stock tail (patched = 1).  the first mismatching byte goes to bad, its values to have and want. */
static int pd_match(ps5_u64 text, const struct pd_site *s, int patched, unsigned *bad, ps5_u8 *have, ps5_u8 *want)
{
    unsigned i;

    for (i = 0; i < s->vlen; i++) {
        const ps5_u8 w = (patched && i < s->wlen) ? s->patch[i] : pd_stock_byte(s, i);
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
            pd_wr8(text + s->off + i, patched ? s->patch[i] : pd_stock_byte(s, i));
        pd_wr8(text + s->off, patched ? s->patch[0] : pd_stock_byte(s, 0));
    }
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
    pd_write(text, install, install);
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
        pd_sync(text);
    }
    return rc;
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
    __atomic_store_n(&pd_installed, 1, __ATOMIC_RELEASE);
    lkl_printf("ps5: panicdiag: installed (%u sites, read back; park=%llx dfpark=%llx)\n", PD_NSITES, b->text + pd_sites[0].off, b->text + pd_sites[1].off);
    return 0;
}

int ps5_panicdiag_remove(const struct ps5_bases *b)
{
    int rc;

    if (ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE) != PD_FIRMWARE_1060)
        return 0;
    __atomic_store_n(&pd_installed, 0, __ATOMIC_RELEASE);      /* the reader stops first: nothing reads while the patch comes out */
    rc = pd_run(b->text, 0);
    lkl_printf("ps5: panicdiag: %s rc=%d\n", rc == 0 ? "removed (stock bytes verified)" : "NOT removed", rc);
    return rc;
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
