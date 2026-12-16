/*
 * ps5_panicdump.c - see ps5_panicdump.h and local://panic-dump-reset.md.  Position independent, no libc (the core is built -ffreestanding -fno-builtin: every copy below is an explicit loop).
 *
 * Sony addresses: raw offsets into kernel_1060.bin (live address = text base + offset).  Each constant names its verification (a disassembly read, `dis A-B`); nothing here was run on a
 * console.  Everything that touches the environment goes through struct pd_env, so tests/ps5_panicdump_host.c can fake FCRAM, kernel text/data and ICC and include this file whole.
 */
#include "ps5_panicdump.h"
#include "ps5_panicdiag.h"
#include "../ps5/ps5_fw.h"

#define PD_HIDDEN __attribute__((visibility("hidden")))
#ifndef PS5_PANICDUMP_HOST_TEST
extern int lkl_printf(const char *fmt, ...) PD_HIDDEN;
#else
int lkl_printf(const char *fmt, ...);
#endif

#define PD_FIRMWARE_1060   0x10600006ull
#define PD_TSC_HZ          1596000000ull     /* PS5 TSC (KNOWN_FACTS 32) */
#ifndef PS5_PANICDUMP_DEFAULT_MODE
#define PS5_PANICDUMP_DEFAULT_MODE PDF_MODE_PARK
#endif
#ifndef PS5_PANICDUMP_BOOT_CTL
#define PS5_PANICDUMP_BOOT_CTL 0u             /* build-time stage control byte (PS5_PD_CTL_*), used when the loader's stage word carries none: -DPS5_PANICDUMP_BOOT_CTL=0x4|1 etc. */
#endif

/* ---- Sony data (TEXT + raw offset) -------------------------------------------------------------------------------------------------------------------------------------------- */
#define PDA_PANICSTR       0x38b5170ull      /* panicstr pointer (ps5_panicdiag.c, console-proven reader) */
#define PDA_PANICBUF       0x38b5060ull      /* vpanic's vsnprintf buffer, 0x100 bytes (dis 7fd876-7fd897: vsnprintf(buf, 0x100, ...)) */
#define PDA_SAVED          0x38b51e8ull      /* panicking CPU's registers as saved by 0x24ba30, 0x1c0 bytes (dis 802ce5-802cfc, 8030d6.. 80317f) */
#define PDA_REC            0x38b53b8ull      /* system-error record, 0x1b0 bytes up to 0x38b5568 (panicdiag PD_REC..PD_REC_END) */
#define PDA_REC_RIP        0x38b5418ull      /* faulting rip as saved by 0x802f70 (dis 8031dd-8031e4: [rbx+0xe8] -> 0x38b5418) */
#define PDA_REC_RBP        0x38b5400ull      /* trap frame's rbp as saved by 0x802f70 (dis 8031bd-8031c1: [rbx+0x40] -> 0x38b5400) */
#define PDA_LBR_FROM       0x38b5528ull      /* dis 802c55 / 802fd2 */
#define PDA_LBR_TO         0x38b5530ull
#define PDA_OWNER          0x38b62e0ull      /* dump-owner word (dis 802c38 lock cmpxchg) */
#define PDA_FCRAM_SOFTC    0x3c63420ull      /* fcram driver softc pointer (design 2.2, attach 0xc84600); [softc+0x30] = KVA of the BAR mapping */
#define PDA_BUFSHUT_DONE   0x38b5028ull      /* kern_reboot's "already syncing" byte (dis 7fd3c8: mov byte [0x38b5028], 1 before bufshutdown) */
#define PDA_BUFSHUT_ARG    0x38b502cull      /* its argument (dis 7fd3c2: mov edi, [0x38b502c]) */
#define PDA_MOUNTLIST      0x1ac28b0ull      /* TAILQ_HEAD(mntlist): tqh_first +0, tqh_last +8 (dis 600725 loads [0x1ac28b0]; 600689 loads [0x1ac28b8]) */
#define PDA_MOUNTLIST_MTX  0x3556178ull      /* mountlist_mtx (dis 600674 and 6007e4 both resolve to it) */
#define PDA_NVME_GLOBAL    0x3366e68ull      /* the system NVMe controller pointer (dis 3e4bab stores it, 3e4ca0 loads and clears it) */
#define PD_IMAGE_BYTES     0x4000000ull      /* generous upper bound of the mapped kernel image for text+offset range checks */

/* ---- Sony code ---------------------------------------------------------------------------------------------------------------------------------------------------------------- */
#define PDF_ICC_CRASH      0xa42a60ull       /* void(td): [icc+0x1088]=td, [icc+0x1084]=1 (dis a42a60-a42a84) */
#define PDF_ICC_FINAL      0xa420b0ull       /* int(msg, 1) icc_query_on_final: requires msg[1]==4 (dis a420c1); mutex bypass when [obj+0x1081|0x1084] (dis a420d8-a420e1) */
#define PDF_ICC_PRE1       0x507a60ull       /* Sony panic tail prefix (dis 826b81, 826b86) */
#define PDF_ICC_PRE2       0x508bc0ull
#define PDF_BUFSHUTDOWN    0xa9bd00ull       /* bufshutdown(int show_busybufs), only caller 7fd3cf */
#define PDF_DOUNMOUNT      0x5ff820ull       /* dounmount(mp, flags, td): rdi=mp, esi=flags, rdx=td (dis 5ff838-5ff83e); consumes one mnt_ref (dis 5ff995 dec [mp+0x58]) */
#define PDF_MTX_LOCK       0x4eec40ull       /* __mtx_lock_flags(mtx, 0, 0, 0) (dis 600684) */
#define PDF_MTX_UNLOCK     0x4ef1d0ull       /* __mtx_unlock_flags(mtx, 0, 0, 0) (dis 6007f4) */
#define PDF_NVME_FINAL     0x3e4ca0ull       /* shutdown_final handler registered by 0x3e4b9b (event string "shutdown_final", dis 3e4c47-3e4c67): nvme_ctrlr_shutdown(global) 0x615e00 */

/* struct mount offsets (dis 600660 mount walk, 5ff820 dounmount, ca9a70 BFS unmount) */
#define PDM_NEXT           0x28u             /* mnt_list.tqe_next  (dis 60075e) */
#define PDM_PREV           0x30u             /* mnt_list.tqe_prev  (dis 6006d3) */
#define PDM_MTX            0x18u             /* mnt_mtx (dis 6007c0) */
#define PDM_REF            0x58u             /* mnt_ref (dis 6007d2) */
#define PDM_FSTYPE         0x1d0u            /* mnt_stat.f_fstypename[16] */
#define PDM_DATA           0x298u            /* mnt_data = struct bfs * for bfs mounts (dis ca9a70) */
#define PDB_E8             0xe8u             /* [bfs+0xe8] unmounted/clean-intent (dis ca9c45) */
#define PDB_EC             0xecu             /* [bfs+0xec] flush failed -> stays dirty (dis ca9c1e) */
#define PD_MNT_FORCE       0x80000u          /* MNT_FORCE (dis 600818) */

/* ICC "Reboot" message (dis 826240..826546): service 4, cmd 1, len 0x20, payload 00 01 depth(2) cause(0) hand(0) */
#define PD_ICC_MSG_BYTES   0x7f0u

/* ---- environment ---------------------------------------------------------------------------------------------------------------------------------------------------------- */
struct pd_tinfo {
    ps5_u64 kstack;                          /* stack bounds of the thread, 0 when unknown */
    ps5_u32 kpages, tid, pid, valid;
    char name[0x20];
};

struct pd_env {
    ps5_u64 (*rdtsc)(void);
    void (*sfence)(void);
    void (*uc_copy)(ps5_u64 dst, const void *src, ps5_u32 n, ps5_u32 wide);      /* FCRAM write */
    void (*uc_store32)(ps5_u64 dst, ps5_u32 v);                                  /* one aligned dword to FCRAM */
    ps5_u64 (*cr)(unsigned n);                                                   /* 0 2 3 4 */
    void (*irq)(int on);
    void (*pause)(void);
    void (*idle)(void);                                                          /* park for ever (tests: longjmp out) */
    int (*kptr_ok)(ps5_u64 a, ps5_u32 len);
    ps5_u64 (*curthread)(void);
    ps5_u32 (*cpuid)(void);
    void (*thread_info)(ps5_u64 td, struct pd_tinfo *out);
    /* Sony calls (text base added by the real implementations) */
    void (*icc_crash)(ps5_u64 td);
    int (*icc_send)(void *msg);
    void (*icc_prefix)(void);
    void (*bufshutdown)(void);
    int (*dounmount)(ps5_u64 mp, ps5_u64 td);
    void (*mtx_lock)(ps5_u64 mtx);
    void (*mtx_unlock)(ps5_u64 mtx);
    void (*nvme_final)(void);
    int (*stop_guest)(void);
    int (*stop_hostio)(void);
    /* core data sources */
    const void *(*core_hdr)(void);                                               /* blob header, 0x130 bytes */
    const void *(*log_ring)(ps5_u32 *len);
    ps5_u32 (*vitals)(void *buf, ps5_u32 cap);
    int (*pf_view)(struct ps5_pd_pfview *v);
    /* rescue thread */
    int (*thread_start)(void (*fn)(void *), void *arg);
    void (*thread_stop)(volatile ps5_u32 *word);                                 /* set *word != 0, wake, join */
    int (*sleep_ms)(volatile ps5_u32 *word, ps5_u32 ms);                         /* 1: ms elapsed (keep going), 0: *word changed */
};
static struct pd_env pd_e;

/* ---- state ---------------------------------------------------------------------------------------------------------------------------------------------------------------- */
#define PD_DESC_MAGIC      0x43534544504c4b4cull       /* "LKLPDESC", the value the pad compares (ps5_panicdump_pad.S) */
#define PD_STACK_BYTES     (16u * 1024u)
#define PD_RSTACK_BYTES    (8u * 1024u)

struct pd_desc {                                         /* offsets 0..0x2f are read by the pad (ps5_panicdump_pad.S) */
    ps5_u64 magic;                                       /* 0x00 */
    ps5_u64 entry;                                       /* 0x08 */
    ps5_u64 stack_top;                                   /* 0x10 */
    volatile ps5_u32 claim;                              /* 0x18 cpu + 1 of the panicking CPU */
    ps5_u32 rsvd;                                        /* 0x1c */
    ps5_u64 rec_stack_top;                               /* 0x20 */
    ps5_u64 rec_entry;                                   /* 0x28 */
};
_Static_assert(__builtin_offsetof(struct pd_desc, entry) == 8 && __builtin_offsetof(struct pd_desc, stack_top) == 0x10 && __builtin_offsetof(struct pd_desc, claim) == 0x18 &&
               __builtin_offsetof(struct pd_desc, rec_stack_top) == 0x20 && __builtin_offsetof(struct pd_desc, rec_entry) == 0x28, "pad reads these offsets");

struct pd_frame {                                        /* built by the pad, lowest address first */
    ps5_u64 r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rbp, rbx, rdx, rcx, rax, rsp_old, rip, rflags, kind;
};

struct pd_ctl {
    volatile ps5_u32 mode;                               /* PDF_MODE_* */
    volatile ps5_u32 req;                                /* 0 idle, 1 requested by the panicking CPU, 2 running, 3 returned */
    volatile ps5_u32 stop;                               /* thread stop word */
    volatile ps5_u32 action;                             /* PS5_PD_CTL_* actions for the rescue thread */
    volatile ps5_u32 step;                               /* PDF_S2_* running, 0xff none */
    volatile ps5_u32 send_token;                         /* 0 free, 1 taken: whoever holds it sends the ICC message */
    volatile ps5_u64 step_tsc;
    volatile ps5_u64 hb_tsc;                             /* rescue thread heartbeat */
    volatile ps5_u32 alive;
    ps5_u32 thread_up;                                   /* arm started the rescue thread and nobody stopped it since */
    volatile ps5_u32 depth;                              /* entries into the dump path (>1 = recursion) */
    volatile ps5_u32 synth_busy;
    ps5_u32 reset_flags;
    ps5_u32 deadline_ms;
    ps5_u32 pending_ctl;
    ps5_u32 armed;
};
static struct pd_ctl pd_c;
static struct pd_desc pd_desc;
static ps5_u8 pd_stack[PD_STACK_BYTES] __attribute__((aligned(16)));
static ps5_u8 pd_rstack[PD_RSTACK_BYTES] __attribute__((aligned(16)));
static ps5_u64 pd_text;
static ps5_u8 pd_msg[PD_ICC_MSG_BYTES] __attribute__((aligned(16)));

/* ---- plain helpers -------------------------------------------------------------------------------------------------------------------------------------------------------- */
static void pd_zero(void *p, ps5_u32 n)
{
    volatile ps5_u8 *b = (volatile ps5_u8 *)p;

    while (n--)
        *b++ = 0;
}

static void pd_copy(void *dst, const void *src, ps5_u32 n)
{
    ps5_u8 *d = (ps5_u8 *)dst;
    const volatile ps5_u8 *s = (const volatile ps5_u8 *)src;

    while (n--)
        *d++ = *s++;
}

static ps5_u64 pd_ld64(ps5_u64 a)
{
    return *(const volatile ps5_u64 *)(unsigned long)a;
}

static ps5_u32 pd_ld32(ps5_u64 a)
{
    return *(const volatile ps5_u32 *)(unsigned long)a;
}

static int pd_ok(ps5_u64 a, ps5_u32 len)
{
    return a + len >= a && pd_e.kptr_ok(a, len);
}

static ps5_u64 pd_tsc(void)
{
    return pd_e.rdtsc();
}

static ps5_u64 pd_ms_tsc(ps5_u32 ms)
{
    return (PD_TSC_HZ / 1000ull) * ms;
}

/* text-relative address: the whole 0..PD_IMAGE_BYTES window must be a kernel pointer range */
static ps5_u64 pd_t(ps5_u64 off)
{
    return pd_text + off;
}

/* ---- FCRAM writer ----------------------------------------------------------------------------------------------------------------------------------------------------- */
#define PD_BOUNCE 512u
#define PD_NOTES_RESERVE ((ps5_u32)sizeof(struct pdf_notes))

struct pd_w {
    ps5_u64 base;                                        /* KVA of the region start; 0 = FCRAM not located */
    ps5_u32 pos, flags, crc, nsec;
    ps5_u32 cur_type, cur_start, cur_flags, open;
    ps5_u32 reserve;                                     /* bytes kept free at the end of the region for the notes section */
    ps5_u32 active, committed, wide;
    ps5_u32 seq, entry, mode, cpu, running;                                  /* what a recursion entry needs to commit a partial dump */
    ps5_u64 t0;
    struct pdf_section tab[PDF_MAX_SECTIONS];
};
static struct pd_w W;
static ps5_u8 pd_bounce[PD_BOUNCE];
static ps5_u8 pd_hdr[PDF_HDR_BYTES];

static void pd_st32(ps5_u8 *b, ps5_u32 off, ps5_u32 v)
{
    unsigned i;

    for (i = 0; i < 4; i++)
        b[off + i] = (ps5_u8)(v >> (8 * i));
}

static void pd_st64(ps5_u8 *b, ps5_u32 off, ps5_u64 v)
{
    pd_st32(b, off, (ps5_u32)v);
    pd_st32(b, off + 4, (ps5_u32)(v >> 32));
}

/* Locate the BAR mapping: softc = [TEXT+0x3c63420], bar = [softc+0x30], both kernel pointers.  0 when anything is off. */
static ps5_u64 pd_fcram_base(void)
{
    ps5_u64 softc, bar;

    if (!pd_text || !pd_ok(pd_t(PDA_FCRAM_SOFTC), 8))
        return 0;
    softc = pd_ld64(pd_t(PDA_FCRAM_SOFTC));
    if (softc == 0 || (softc & 7) || !pd_ok(softc + PDF_SOFTC_BAR_OFF, 8))
        return 0;
    bar = pd_ld64(softc + PDF_SOFTC_BAR_OFF);
    if (bar == 0 || bar + PDF_REGION_END < bar || !pd_ok(bar + PDF_REGION_OFF, 8))
        return 0;
    return bar + PDF_REGION_OFF;
}

static void pd_fc_write(ps5_u32 off, const void *src, ps5_u32 n)
{
    pd_e.uc_copy(W.base + off, src, n, W.wide);
}

static void pd_fc_store32(ps5_u32 off, ps5_u32 v)
{
    pd_e.uc_store32(W.base + off, v);
}

static ps5_u64 pd_fc_ld64(ps5_u32 off)
{
    return pd_ld64(W.base + off);
}

static ps5_u32 pd_fc_ld32(ps5_u32 off)
{
    return pd_ld32(W.base + off);
}

/* section writer -------------------------------------------------------------------------------------------------------------------------------------------------- */
static void pd_w_open(ps5_u32 type, int notes)
{
    if (W.open || W.nsec >= PDF_MAX_SECTIONS) {
        W.flags |= PDF_F_TRUNCATED;
        W.open = 0;
        return;
    }
    (void)notes;
    W.open = 1;
    W.cur_type = type;
    W.cur_start = W.pos;
    W.cur_flags = 0;
}

static ps5_u32 pd_w_room(int notes)
{
    const ps5_u32 end = PDF_REGION_LEN - (notes ? 0u : W.reserve);

    return W.pos >= end ? 0 : end - W.pos;
}

/* Append n bytes from src (already range-checked by the caller; read once into the bounce buffer so the CRC covers what was stored). */
static void pd_w_put_x(const void *src, ps5_u32 n, int notes)
{
    const ps5_u8 *s = (const ps5_u8 *)src;

    if (!W.open)
        return;
    while (n) {
        ps5_u32 c = n > PD_BOUNCE ? PD_BOUNCE : n, room = pd_w_room(notes);

        if (c > room) {
            c = room;
            W.cur_flags |= PDF_SF_SHORT;
            W.flags |= PDF_F_TRUNCATED;
            n = c;                                       /* nothing after the room is stored */
            if (c == 0)
                return;
        }
        pd_copy(pd_bounce, s, c);
        pd_fc_write(W.pos, pd_bounce, c);
        W.crc = pdf_crc32_update(W.crc, pd_bounce, c);                       /* after the store: a fault in the store leaves crc and pos describing only what was written */
        W.pos += c;
        s += c;
        n -= c;
    }
}

static void pd_w_put(const void *src, ps5_u32 n)
{
    pd_w_put_x(src, n, 0);
}

static void pd_w_zero(ps5_u32 n)
{
    pd_zero(pd_bounce, PD_BOUNCE);
    while (n) {
        ps5_u32 c = n > PD_BOUNCE ? PD_BOUNCE : n, room = pd_w_room(0);

        if (c > room) {
            W.cur_flags |= PDF_SF_SHORT;
            W.flags |= PDF_F_TRUNCATED;
            c = room;
            n = c;
            if (c == 0)
                return;
        }
        pd_fc_write(W.pos, pd_bounce, c);
        W.crc = pdf_crc32_update(W.crc, pd_bounce, c);
        W.pos += c;
        n -= c;
    }
}

/* Kernel memory: copied when the whole range is a kernel pointer range, else n zero bytes and the section is marked SHORT (unreadable). */
static void pd_w_kern(ps5_u64 addr, ps5_u32 n)
{
    if (pd_ok(addr, n)) {
        pd_w_put((const void *)(unsigned long)addr, n);
    } else {
        W.cur_flags |= PDF_SF_SHORT;
        pd_w_zero(n);
    }
}

static void pd_w_close(void)
{
    if (!W.open)
        return;
    if (W.pos == W.cur_start && (W.flags & PDF_F_TRUNCATED)) {               /* the budget ended before this section got a byte: leave it out */
        W.open = 0;
        return;
    }
    W.tab[W.nsec].type = W.cur_type;
    W.tab[W.nsec].flags = W.cur_flags;
    W.tab[W.nsec].off = W.cur_start;
    W.tab[W.nsec].len = W.pos - W.cur_start;
    W.nsec++;
    W.open = 0;
}

/* Begin: invalidate whatever dump is there, clear the stage-2 block, reset the writer.  0 on success. */
static int pd_w_begin(ps5_u32 *seq)
{
    static const ps5_u8 zero[0xa8];
    ps5_u64 base = pd_fcram_base();
    ps5_u64 prev_magic;

    pd_zero(&W, sizeof(W));
    if (!base)
        return -1;
    W.base = base;
    W.wide = (pd_c.reset_flags & PD_RF_WIDE_COPY) ? 1u : 0u;
    prev_magic = pd_fc_ld64(PDF_OFF_MAGIC);
    *seq = (prev_magic == PDF_MAGIC) ? pd_fc_ld32(PDF_OFF_SEQ) + 1u : 1u;
    pd_fc_store32(PDF_OFF_STATE, PDF_STATE_WRITING);
    pd_fc_write(0x58, zero, 0x20);                                           /* 0x58..0x77 */
    pd_fc_write(0x7c, zero, 0x4);
    pd_fc_write(PDF_OFF_S2, zero, 0x80);
    W.pos = PDF_HDR_BYTES;
    W.crc = PDF_CRC_INIT;
    W.reserve = PD_NOTES_RESERVE;
    W.active = 1;
    return 0;
}

/* Commit: sfence, header, read-back, state := COMPLETE.  A partial section still open is closed first (the recursion entry relies on that).  Returns 0 or -1 (read-back mismatch). */
static int pd_w_commit(ps5_u64 tsc, ps5_u32 seq, ps5_u32 mode, ps5_u32 entry, ps5_u32 flags, ps5_u32 cpu, ps5_u64 tsc_end)
{
    ps5_u32 crc;
    ps5_u64 want_lo, want_hi;

    if (!W.base || W.committed)
        return -1;
    pd_w_close();
    pd_zero(pd_hdr, sizeof(pd_hdr));
    pd_st64(pd_hdr, PDF_OFF_MAGIC, PDF_MAGIC);
    pd_st32(pd_hdr, PDF_OFF_VERSION, PDF_VERSION);
    pd_st32(pd_hdr, PDF_OFF_HDRSIZE, PDF_HDR_BYTES);
    pd_st64(pd_hdr, PDF_OFF_SEQ, seq);
    pd_st64(pd_hdr, PDF_OFF_TSC, tsc);
    pd_st64(pd_hdr, PDF_OFF_TEXT_BASE, pd_text);
    pd_st32(pd_hdr, PDF_OFF_FW, (ps5_u32)PD_FIRMWARE_1060);
    pd_st32(pd_hdr, PDF_OFF_MODE, mode);
    pd_st32(pd_hdr, PDF_OFF_TOTAL_LEN, W.pos);
    pd_st32(pd_hdr, PDF_OFF_NSEC, W.nsec);
    pd_st32(pd_hdr, PDF_OFF_ENTRY, entry);
    pd_st32(pd_hdr, PDF_OFF_FLAGS, flags | W.flags);
    pd_st32(pd_hdr, PDF_OFF_CPU, cpu);
    pd_st64(pd_hdr, PDF_OFF_TSC_END, tsc_end);
    pd_st32(pd_hdr, PDF_OFF_DATA_CRC, pdf_crc32_final(W.crc));
    {
        ps5_u32 i;

        for (i = 0; i < W.nsec; i++) {
            pd_st32(pd_hdr, PDF_OFF_SECTAB + 16u * i + 0, W.tab[i].type);
            pd_st32(pd_hdr, PDF_OFF_SECTAB + 16u * i + 4, W.tab[i].flags);
            pd_st32(pd_hdr, PDF_OFF_SECTAB + 16u * i + 8, W.tab[i].off);
            pd_st32(pd_hdr, PDF_OFF_SECTAB + 16u * i + 12, W.tab[i].len);
        }
    }
    crc = pdf_crc32_update(PDF_CRC_INIT, pd_hdr, PDF_OFF_HDR_CRC);
    crc = pdf_crc32_update(crc, pd_hdr + PDF_OFF_SECTAB, PDF_HDR_BYTES - PDF_OFF_SECTAB);
    pd_st32(pd_hdr, PDF_OFF_HDR_CRC, pdf_crc32_final(crc));
    pd_e.sfence();                                                            /* sections are out before the header */
    pd_fc_write(0, pd_hdr, PDF_OFF_STATE);                                    /* 0x00..0x77 */
    pd_fc_write(PDF_OFF_SECTAB, pd_hdr + PDF_OFF_SECTAB, PDF_HDR_BYTES - PDF_OFF_SECTAB);
    pd_e.sfence();
    want_lo = pdf_ld64(pd_hdr, PDF_OFF_STATE - 8);
    want_hi = pdf_ld64(pd_hdr, PDF_HDR_BYTES - 8);
    if (pd_fc_ld64(PDF_OFF_STATE - 8) != want_lo || pd_fc_ld64(PDF_HDR_BYTES - 8) != want_hi)    /* read-back: drains the UC buffer and proves the header landed */
        return -1;
    pd_fc_store32(PDF_OFF_STATE, PDF_STATE_COMPLETE);
    pd_e.sfence();
    if (pd_fc_ld32(PDF_OFF_STATE) != PDF_STATE_COMPLETE)
        return -1;
    W.committed = 1;
    return 0;
}

/* ---- stage-2 status block in the header ------------------------------------------------------------------------------------------------------------------------ */
static int pd_s2_on(void)
{
    return W.base != 0 && W.committed;
}

/* One status update: the bit and its result first, the update counter last, then a read-back so the word is out before the next (possibly fatal) step. */
static void pd_s2_mark(unsigned step, unsigned what /* 0 start 1 done 2 failed */, ps5_u32 result)
{
    const ps5_u32 bit = 1u << step;

    if (!pd_s2_on())
        return;
    pd_c.step = step;
    if (what == 0)
        pd_c.step_tsc = pd_tsc();
    pd_fc_store32(PDF_OFF_S2 + 0x20 + 4u * step, result);
    if (what == 0)
        pd_fc_store32(PDF_OFF_S2 + 0, pd_fc_ld32(PDF_OFF_S2 + 0) | bit);
    else if (what == 1)
        pd_fc_store32(PDF_OFF_S2 + 4, pd_fc_ld32(PDF_OFF_S2 + 4) | bit);
    else
        pd_fc_store32(PDF_OFF_S2 + 8, pd_fc_ld32(PDF_OFF_S2 + 8) | bit);
    pd_e.uc_copy(W.base + PDF_OFF_S2 + 0x10, &(ps5_u64){ pd_tsc() }, 8, 0);
    pd_fc_store32(PDF_OFF_S2 + 0xc, pd_fc_ld32(PDF_OFF_S2 + 0xc) + 1u);
    (void)pd_fc_ld32(PDF_OFF_S2 + 0xc);
    if (what != 0)
        pd_c.step = 0xff;                                                    /* between steps no watchdog runs */
}

static void pd_s2_word(ps5_u32 off, ps5_u32 v)
{
    if (!pd_s2_on())
        return;
    pd_fc_store32(PDF_OFF_S2 + off, v);
    pd_fc_store32(PDF_OFF_S2 + 0xc, pd_fc_ld32(PDF_OFF_S2 + 0xc) + 1u);
    (void)pd_fc_ld32(PDF_OFF_S2 + 0xc);
}

/* ---- stage 1 -------------------------------------------------------------------------------------------------------------------------------------------------------------- */
static void pd_bounds(ps5_u64 addr, ps5_u64 near, const struct pd_tinfo *ti, ps5_u64 *lo, ps5_u64 *hi)
{
    *lo = *hi = 0;
    if (ti && ti->valid && ti->kstack && ti->kpages && ti->kpages < 64) {
        const ps5_u64 l = ti->kstack, h = ti->kstack + (ps5_u64)ti->kpages * 4096ull;

        if (addr >= l && addr < h && pd_ok(l, (ps5_u32)(h - l))) {
            *lo = l;
            *hi = h;
            return;
        }
    }
    {
        const ps5_u64 pg = addr & ~0xfffull, d = addr > near ? addr - near : near - addr;

        if (d < 0x10000ull && pd_ok(pg, 4096)) {         /* unknown stack: only the page the pointer sits in, and only when it is near the hook's rsp, is trusted */
            *lo = pg;
            *hi = pg + 4096ull;
        }
    }
}

#define PD_MAX_FRAMES 32u

static void pd_backtrace(ps5_u64 rbp, ps5_u64 rsp, ps5_u32 which, const struct pd_tinfo *ti)
{
    ps5_u64 lo, hi, ret[PD_MAX_FRAMES], prev = 0;
    ps5_u32 n = 0, stop = 0;
    struct pdf_bt h;

    pd_bounds(rbp, rsp, ti, &lo, &hi);
    while (n < PD_MAX_FRAMES) {
        ps5_u64 next;

        if (rbp == 0 || (rbp & 7)) {
            stop = 1;
            break;
        }
        if (lo == hi || rbp < lo || rbp + 16 > hi) {
            stop = 2;
            break;
        }
        if (rbp <= prev) {
            stop = 3;
            break;
        }
        next = pd_ld64(rbp);
        ret[n] = pd_ld64(rbp + 8);
        n++;
        prev = rbp;
        rbp = next;
    }
    pd_zero(&h, sizeof(h));
    h.start_rbp = rbp;                                                       /* where the walk ended */
    h.which = which;
    h.nframes = n;
    h.stop = stop;
    pd_w_put(&h, sizeof(h));
    pd_w_put(ret, n * 8u);
}

static void pd_regs_from_frame(struct pdf_regs *r, const struct pd_frame *f)
{
    pd_zero(r, sizeof(*r));
    r->rax = f->rax; r->rbx = f->rbx; r->rcx = f->rcx; r->rdx = f->rdx;
    r->rsi = f->rsi; r->rdi = f->rdi; r->rbp = f->rbp; r->rsp = f->rsp_old;
    r->r8 = f->r8; r->r9 = f->r9; r->r10 = f->r10; r->r11 = f->r11;
    r->r12 = f->r12; r->r13 = f->r13; r->r14 = f->r14; r->r15 = f->r15;
    r->rip = f->rip;
    r->rflags = f->rflags;
    r->cr0 = pd_e.cr(0);
    r->cr2 = pd_e.cr(2);
    r->cr3 = pd_e.cr(3);
    r->cr4 = pd_e.cr(4);
}

static void pd_sect_regs(const struct pd_frame *f)
{
    struct pdf_regs r;

    pd_regs_from_frame(&r, f);
    pd_w_open(PDF_S_REGS, 0);
    pd_w_put(&r, sizeof(r));
    pd_w_close();
}

static void pd_sect_text(void)
{
    struct pdf_panictext t;
    ps5_u32 i;

    pd_zero(&t, sizeof(t));
    if (pd_ok(pd_t(PDA_PANICSTR), 8))
        t.panicstr = pd_ld64(pd_t(PDA_PANICSTR));
    if (pd_ok(pd_t(PDA_OWNER), 8))
        t.owner = pd_ld64(pd_t(PDA_OWNER));
    if (pd_ok(pd_t(PDA_PANICBUF), sizeof(t.text))) {
        pd_copy(t.text, (const void *)(unsigned long)pd_t(PDA_PANICBUF), sizeof(t.text));
        t.text[sizeof(t.text) - 1] = 0;
        for (i = 0; i < sizeof(t.text) && t.text[i]; i++)
            if ((ps5_u8)t.text[i] < 0x20 || (ps5_u8)t.text[i] > 0x7e)
                t.text[i] = ' ';
    }
    pd_w_open(PDF_S_PANICTEXT, 0);
    pd_w_put(&t, sizeof(t));
    pd_w_close();
}

static void pd_sect_sonyrec(void)
{
    pd_w_open(PDF_S_SONYREC, 0);
    pd_w_kern(pd_t(PDA_SAVED), PDF_SONY_SAVED_LEN);
    pd_w_kern(pd_t(PDA_REC), PDF_SONY_REC_LEN);
    pd_w_kern(pd_t(PDA_LBR_FROM), 8);
    pd_w_kern(pd_t(PDA_LBR_TO), 8);
    pd_w_close();
}

static void pd_sect_thread(ps5_u64 td, ps5_u32 cpu, struct pd_tinfo *ti)
{
    struct pdf_thread t;

    pd_zero(&t, sizeof(t));
    pd_zero(ti, sizeof(*ti));
    t.td = td;
    t.cpuid = cpu;
    if (td && (td & 7) == 0 && pd_ok(td, 8)) {
        t.valid |= 1;
        pd_e.thread_info(td, ti);
        t.tid = ti->tid;
        t.pid = ti->pid;
        if (ti->valid)
            t.valid |= 2;
        pd_copy(t.name, ti->name, sizeof(t.name));
        t.name[sizeof(t.name) - 1] = 0;
    }
    pd_w_open(PDF_S_THREAD, 0);
    pd_w_put(&t, sizeof(t));
    pd_w_close();
}

static void pd_sect_bt(const struct pd_frame *f, const struct pd_tinfo *ti)
{
    pd_w_open(PDF_S_BACKTRACE, 0);
    pd_backtrace(f->rbp, f->rsp_old, 0, ti);
    if (pd_ok(pd_t(PDA_REC_RBP), 8))
        pd_backtrace(pd_ld64(pd_t(PDA_REC_RBP)), f->rsp_old, 1, ti);
    pd_w_close();
}

static void pd_sect_stack(const struct pd_frame *f, const struct pd_tinfo *ti)
{
    struct pdf_stack_hdr h;
    ps5_u64 lo, hi, rsp = f->rsp_old;
    ps5_u32 len = 0;

    pd_zero(&h, sizeof(h));
    pd_bounds(rsp, rsp, ti, &lo, &hi);
    if (lo != hi && rsp >= lo && rsp < hi && !(rsp & 7)) {
        const ps5_u64 room = hi - rsp;

        len = (ps5_u32)(room > 16384ull ? 16384ull : room);
        len &= ~7u;
    }
    h.rsp = rsp;
    h.lo = lo;
    h.hi = hi;
    h.len = len;
    pd_w_open(PDF_S_STACK, 0);
    pd_w_put(&h, sizeof(h));
    if (len)
        pd_w_put((const void *)(unsigned long)rsp, len);
    pd_w_close();
}

static ps5_u8 pd_vit[1024];

static void pd_sect_core(void)
{
    const void *hdr = pd_e.core_hdr ? pd_e.core_hdr() : (const void *)0;
    ps5_u32 ringlen = 0, vlen = 0;
    const void *ring = pd_e.log_ring ? pd_e.log_ring(&ringlen) : (const void *)0;

    if (hdr) {
        pd_w_open(PDF_S_COREHDR, 0);
        pd_w_put(hdr, 0x130u);
        pd_w_close();
    }
    if (pd_e.vitals)
        vlen = pd_e.vitals(pd_vit, sizeof(pd_vit));
    if (vlen && vlen <= sizeof(pd_vit)) {
        pd_w_open(PDF_S_VITALS, 0);
        pd_w_put(pd_vit, vlen);
        pd_w_close();
    }
    if (ring && ringlen) {
        pd_w_open(PDF_S_LOGRING, 0);
        pd_w_put(ring, ringlen);
        pd_w_close();
    }
}

#define PD_PF_ROWS_CAP  (1024u * 1024u)
#define PD_PF_PATHS_CAP (512u * 1024u)

static void pd_sect_pf(void)
{
    struct ps5_pd_pfview v;
    struct pdf_pf_hdr h;
    ps5_u32 n, skip;

    pd_zero(&v, sizeof(v));
    if (!pd_e.pf_view || pd_e.pf_view(&v) != 0)
        return;
    if (v.rows && v.row_size && v.nrows) {
        n = v.nrows;
        if ((ps5_u64)n * v.row_size > PD_PF_ROWS_CAP)
            n = PD_PF_ROWS_CAP / v.row_size;
        skip = v.nrows - n;                                                  /* the newest rows are at the end of the bank */
        pd_zero(&h, sizeof(h));
        h.w = v.w;
        h.nrows = n;
        h.row_size = v.row_size;
        h.total_rows = v.total_rows ? v.total_rows : v.nrows;
        pd_w_open(PDF_S_PFROWS, 0);
        pd_w_put(&h, sizeof(h));
        pd_w_put((const ps5_u8 *)v.rows + (ps5_u64)skip * v.row_size, n * v.row_size);
        pd_w_close();
    }
    if (v.paths && v.path_size && v.npaths) {
        n = v.npaths;
        if ((ps5_u64)n * v.path_size > PD_PF_PATHS_CAP)
            n = PD_PF_PATHS_CAP / v.path_size;
        pd_zero(&h, sizeof(h));
        h.w = v.w;
        h.nrows = n;
        h.row_size = v.path_size;
        h.total_rows = v.npaths;
        pd_w_open(PDF_S_PFPATHS, 0);
        pd_w_put(&h, sizeof(h));
        pd_w_put(v.paths, n * v.path_size);
        pd_w_close();
    }
}

/* Whole stage 1.  entry = PDF_ENTRY_*; running = other CPUs were not stopped.  Returns 0 (committed), -1 (FCRAM not located), -2 (commit failed). */
static int pd_stage1(const struct pd_frame *f, ps5_u32 entry, ps5_u32 mode, int running, ps5_u32 cpu)
{
    struct pd_tinfo ti;
    struct pdf_notes n;
    const ps5_u64 t0 = pd_tsc();
    ps5_u32 seq = 0, flags = 0;
    ps5_u64 td = pd_e.curthread();
    int rc;

    if (pd_w_begin(&seq) != 0) {
        W.active = 0;
        return -1;
    }
    if (running)
        flags |= PDF_F_RUNNING;
    if (mode != PDF_MODE_PARK && entry != PDF_ENTRY_SYNTH)
        flags |= PDF_F_RESET;
    if (pd_ok(pd_t(PDA_REC), PDF_SONY_REC_LEN) && pd_ld64(pd_t(PDA_REC_RIP)) == 0)
        flags |= PDF_F_NOTRAP;                                               /* 0x802f70 never filled the record (a plain panic(), not a trap) */
    W.seq = seq;
    W.entry = entry;
    W.mode = mode;
    W.cpu = cpu;
    W.t0 = t0;
    W.running = flags & PDF_F_RUNNING;
    pd_sect_regs(f);
    pd_sect_text();
    pd_sect_sonyrec();
    pd_sect_thread(td, cpu, &ti);
    pd_sect_bt(f, &ti);
    pd_sect_stack(f, &ti);
    pd_sect_core();
    pd_sect_pf();
    pd_zero(&n, sizeof(n));
    n.mode = mode;
    n.entry = entry;
    n.stage1_us = (ps5_u32)((pd_tsc() - t0) / (PD_TSC_HZ / 1000000ull));
    n.reset_flags = pd_c.reset_flags;
    n.deadline_tsc = mode == PDF_MODE_GRACEFUL ? t0 + pd_ms_tsc(pd_c.deadline_ms) : 0;
    n.budget_used = W.pos;
    n.entry_depth = pd_c.depth;
    pd_w_open(PDF_S_NOTES, 1);
    pd_w_put_x(&n, sizeof(n), 1);
    pd_w_close();
    rc = pd_w_commit(t0, seq, mode, entry, flags, cpu, pd_tsc());
    W.active = 0;
    return rc == 0 ? 0 : -2;
}

/* ---- reset primitive -------------------------------------------------------------------------------------------------------------------------------------------------- */
static void pd_build_reboot_msg(void)
{
    pd_zero(pd_msg, sizeof(pd_msg));
    pd_msg[1] = 4;                                                           /* service */
    pd_msg[2] = 1;                                                           /* cmd 1 (little endian word) */
    pd_msg[8] = 0x20;                                                        /* length */
    if (pd_c.reset_flags & PD_RF_PANIC_TAIL_BYTES) {                         /* 0x826b60: 00 01 01 00 | 00 | 10 00 00 00 */
        pd_msg[0xd] = 1;
        pd_msg[0xe] = 1;
        pd_msg[0x11] = 0x10;
    } else {                                                                 /* 0x826240 default: 00 01 02 00 00 00000000 */
        pd_msg[0xd] = 1;
        pd_msg[0xe] = 2;
    }
}

/* Send the ICC Reboot.  `td` = curthread of the sender.  Returns the icc_send result (normally the console resets inside the call). */
static int pd_icc_reboot(ps5_u64 td)
{
    if (pd_c.reset_flags & PD_RF_SONY_PREFIX)
        pd_e.icc_prefix();
    pd_e.icc_crash(td);
    pd_build_reboot_msg();
    return pd_e.icc_send(pd_msg);
}

/* Reset from the panicking CPU: never returns to its caller (idle).  The send token keeps the rescue thread and this CPU from sending twice. */
static void pd_reset_now(unsigned why)
{
    unsigned tries;

    if (__atomic_exchange_n(&pd_c.send_token, 1, __ATOMIC_ACQ_REL) != 0) {
        const ps5_u64 until = pd_tsc() + pd_ms_tsc(2000);          /* the other sender is in its ICC step: give it a moment */

        while (pd_tsc() < until)
            pd_e.pause();
    }
    pd_s2_word(0x18, why ? why : 0u);
    (void)why;
    for (tries = 0; tries < 3; tries++) {
        pd_s2_mark(PDF_S2_ICC, 0, tries);
        (void)pd_icc_reboot(pd_e.curthread());
    }
    pd_e.idle();
}

/* ---- stage 2 (rescue kthread) --------------------------------------------------------------------------------------------------------------------------------------------- */
static const ps5_u32 pd_step_ms[PDF_S2_NSTEPS] = { 600u, 1800u, 2200u, 2600u, 1200u, 2500u };

static int pd_fstype_is(ps5_u64 mp, const char *name)
{
    ps5_u32 i;

    for (i = 0; i < 16; i++) {
        const char c = *(const volatile char *)(unsigned long)(mp + PDM_FSTYPE + i);

        if (c != name[i])
            return 0;
        if (c == 0)
            return 1;
    }
    return 0;
}

#define PD_MAX_UNMOUNT 12u

/* Reverse-order walk: the newest nullfs/bfs mount not yet tried, with a reference held for dounmount (which drops it).  Returns the mount or 0. */
static ps5_u64 pd_next_mount(const ps5_u64 *tried, ps5_u32 ntried, ps5_u32 *is_bfs)
{
    ps5_u64 head = pd_t(PDA_MOUNTLIST), mp, last;
    ps5_u32 hops = 0, i;

    if (!pd_ok(head, 16))
        return 0;
    last = pd_ld64(head + 8);                                                /* &last->tqe_next */
    if (!last || !pd_ok(last, 16))
        return 0;
    last = pd_ld64(last + 8);                                                /* last->tqe_prev = &prev->tqe_next */
    if (!last || !pd_ok(last, 8))
        return 0;
    mp = pd_ld64(last);                                                      /* TAILQ_LAST */
    while (mp && hops++ < 64u) {
        ps5_u64 prevp;

        if ((mp & 7) || !pd_ok(mp, PDM_DATA + 8))
            return 0;
        for (i = 0; i < ntried && tried[i] != mp; i++)
            ;
        if (i == ntried) {
            const int bfs = pd_fstype_is(mp, "bfs"), nul = pd_fstype_is(mp, "nullfs");

            if (bfs || nul) {
                *is_bfs = bfs ? 1u : 0u;
                return mp;
            }
        }
        prevp = pd_ld64(mp + PDM_PREV);                                      /* TAILQ_PREV */
        if (!prevp || !pd_ok(prevp, 16))
            return 0;
        prevp = pd_ld64(prevp + 8);
        if (!prevp || !pd_ok(prevp, 8))
            return 0;
        mp = pd_ld64(prevp);
    }
    return 0;
}

/* Returns the step result word; *bad = 1 when any mount is not provably clean. */
static ps5_u32 pd_unmount_all(ps5_u64 td, int *bad)
{
    ps5_u64 tried[PD_MAX_UNMOUNT];
    ps5_u32 n = 0, okn = 0, failn = 0;
    const ps5_u64 mtx = pd_t(PDA_MOUNTLIST_MTX);

    *bad = 0;
    while (n < PD_MAX_UNMOUNT) {
        ps5_u32 is_bfs = 0, w;
        ps5_u64 mp, bfs = 0;
        int rc;
        ps5_u32 ec_pre = 0, ec_post = 0, post_known = 0;

        pd_e.mtx_lock(mtx);
        mp = pd_next_mount(tried, n, &is_bfs);
        if (!mp) {
            pd_e.mtx_unlock(mtx);
            break;
        }
        tried[n] = mp;
        if (is_bfs) {
            bfs = pd_ld64(mp + PDM_DATA);
            if (bfs && !(bfs & 7) && pd_ok(bfs, 0x100))
                ec_pre = pd_ld32(bfs + PDB_EC);
            else
                bfs = 0;
        }
        pd_e.mtx_lock(mp + PDM_MTX);
        *(volatile ps5_u32 *)(unsigned long)(mp + PDM_REF) += 1;             /* MNT_REF: dounmount drops it again */
        pd_e.mtx_unlock(mp + PDM_MTX);
        pd_e.mtx_unlock(mtx);
        rc = pd_e.dounmount(mp, td);
        if (is_bfs && bfs && pd_ok(bfs, 0x100)) {                           /* the softc is freed by a successful unmount: a stale but mapped slab, best effort */
            ec_post = pd_ld32(bfs + PDB_EC);
            post_known = 1;
        }
        w = (ps5_u32)(rc & 0xffff) | (is_bfs ? 1u << 16 : 0u) | ((ec_pre || ec_post) ? 1u << 17 : 0u) | (post_known ? 1u << 18 : 0u) | 1u << 31;
        if (n < 8u)
            pd_s2_word(0x20 + 4u * (PDF_S2_MOUNTS + n), w);
        if (rc == 0 && !ec_pre && !ec_post)
            okn++;
        else {
            failn++;
            *bad = 1;
        }
        n++;
    }
    return (n << 16) | (okn << 8) | failn;
}

static void pd_stage2(ps5_u64 td)
{
    int bad = 0, rc;
    ps5_u32 r;

    pd_s2_mark(PDF_S2_GUEST, 0, 0);
    rc = pd_e.stop_guest();
    pd_s2_mark(PDF_S2_GUEST, rc == 0 ? 1u : 2u, (ps5_u32)rc);

    pd_s2_mark(PDF_S2_HOSTIO, 0, 0);
    rc = pd_e.stop_hostio();
    pd_s2_mark(PDF_S2_HOSTIO, rc == 0 ? 1u : 2u, (ps5_u32)rc);               /* continues on failure: the unmount still flushes what it can */

    pd_s2_mark(PDF_S2_BUFSHUT, 0, 0);
    if (pd_ld32(pd_t(PDA_BUFSHUT_DONE)) & 0xff) {
        pd_s2_mark(PDF_S2_BUFSHUT, 1, 2);                                    /* somebody else already ran it */
    } else {
        pd_e.bufshutdown();
        pd_s2_mark(PDF_S2_BUFSHUT, 1, 0);
    }

    pd_s2_mark(PDF_S2_UNMOUNT, 0, 0);
    r = pd_unmount_all(td, &bad);
    pd_s2_mark(PDF_S2_UNMOUNT, bad ? 2u : 1u, r);

    pd_s2_mark(PDF_S2_NVME, 0, 0);
    if (pd_ld64(pd_t(PDA_NVME_GLOBAL)) == 0) {
        pd_s2_mark(PDF_S2_NVME, 1, 1);                                       /* nothing registered: nothing to notify */
    } else {
        pd_e.nvme_final();
        pd_s2_mark(PDF_S2_NVME, pd_ld64(pd_t(PDA_NVME_GLOBAL)) == 0 ? 1u : 2u, 0);
    }

    if (__atomic_exchange_n(&pd_c.send_token, 1, __ATOMIC_ACQ_REL) != 0)
        return;                                                              /* the panicking CPU already took the reset */
    pd_s2_mark(PDF_S2_ICC, 0, 0);
    (void)pd_icc_reboot(td);
    pd_s2_mark(PDF_S2_ICC, 2, 1);                                            /* only reached when the send returned without resetting */
}

/* The panicking CPU's wait: IF as the panicker had it, TSC deadline, per-step watchdog.  Never returns. */
static void pd_graceful_wait(const struct pd_frame *f, ps5_u64 t_commit)
{
    const ps5_u64 deadline = t_commit + pd_ms_tsc(pd_c.deadline_ms);
    ps5_u32 why = 1;

    if (f->rflags & 0x200u)
        pd_e.irq(1);
    for (;;) {
        const ps5_u64 now = pd_tsc();
        const ps5_u32 step = pd_c.step, req = pd_c.req;

        if (now >= deadline) {
            why = 1;
            break;
        }
        if (step < PDF_S2_NSTEPS && req == 2 && now - pd_c.step_tsc > pd_ms_tsc(pd_step_ms[step])) {
            why = 4;
            break;
        }
        if (req == 3) {
            why = 5;                                                         /* the rescue thread returned without resetting */
            break;
        }
        if (req == 1 && now - t_commit > pd_ms_tsc(600)) {
            why = 2;                                                         /* nobody picked the request up */
            break;
        }
        pd_e.pause();
    }
    pd_e.irq(0);
    pd_reset_now(why);
}

/* ---- entries (called by the pad on the static stack) ---------------------------------------------------------------------------------------------------- */
void ps5_panicdump_entry(struct pd_frame *f);
void ps5_panicdump_entry_rec(struct pd_frame *f);

void ps5_panicdump_entry(struct pd_frame *f)
{
    const ps5_u32 mode = pd_c.mode, cpu = pd_e.cpuid();
    const ps5_u32 entry = (f->kind == 2) ? PDF_ENTRY_DF : PDF_ENTRY_VPANIC;
    ps5_u64 t;
    int rc;

    pd_e.irq(0);
    __atomic_add_fetch(&pd_c.depth, 1, __ATOMIC_ACQ_REL);
    rc = pd_stage1(f, entry, entry == PDF_ENTRY_DF && mode == PDF_MODE_GRACEFUL ? PDF_MODE_IMMEDIATE : mode,
                   entry == PDF_ENTRY_DF || mode != PDF_MODE_IMMEDIATE, cpu);
    (void)rc;
    t = pd_tsc();
    if (entry == PDF_ENTRY_DF || mode == PDF_MODE_IMMEDIATE)
        pd_reset_now(0);
    if (mode == PDF_MODE_PARK) {
        pd_e.irq(1);
        for (;;)
            pd_e.idle();
    }
    /* GRACEFUL */
    if (!pd_c.alive) {
        pd_s2_word(0x18, 2);                                                 /* no rescue thread: straight to the reset */
        pd_reset_now(2);
    }
    __atomic_store_n(&pd_c.req, 1, __ATOMIC_RELEASE);
    pd_graceful_wait(f, t);
}

void ps5_panicdump_entry_rec(struct pd_frame *f)
{
    const ps5_u32 d = __atomic_add_fetch(&pd_c.depth, 1, __ATOMIC_ACQ_REL);

    pd_e.irq(0);
    (void)f;
    if (d >= 6) {
        for (;;)
            pd_e.idle();
    }
    if (d == 2 && W.active && !W.committed && W.base) {                      /* a fault inside stage 1: keep what was written */
        (void)pd_w_commit(W.t0, W.seq, W.mode, W.entry, PDF_F_RECURSIVE | W.running, W.cpu, pd_tsc());
        W.active = 0;
    }
    pd_s2_word(0x18, 3);
    pd_reset_now(3);
}

/* ---- rescue thread -------------------------------------------------------------------------------------------------------------------------------------------------------- */
static void pd_rescue(void *arg)
{
    (void)arg;
    __atomic_store_n(&pd_c.alive, 1, __ATOMIC_RELEASE);
    while (!pd_c.stop) {
        const ps5_u32 act = __atomic_exchange_n(&pd_c.action, 0, __ATOMIC_ACQ_REL);

        pd_c.hb_tsc = pd_tsc();
        if (act & PS5_PD_CTL_SYNTH)
            (void)ps5_panicdump_synth();
        if (act & PS5_PD_CTL_RESETNOW)
            pd_reset_now(0);
        if (act & PS5_PD_CTL_PANIC)
            __asm__ volatile("ud2");
        if (__sync_val_compare_and_swap(&pd_c.req, 1, 2) == 1) {
            pd_stage2(pd_e.curthread());
            __atomic_store_n(&pd_c.req, 3, __ATOMIC_RELEASE);
            while (!pd_c.stop)                                               /* the host layer may be gone after the teardown step: no more host waits */
                pd_e.pause();
            break;
        }
        if (!pd_e.sleep_ms(&pd_c.stop, 5))
            break;
    }
    __atomic_store_n(&pd_c.alive, 0, __ATOMIC_RELEASE);
}

/* ---- public API ------------------------------------------------------------------------------------------------------------------------------------------------------------ */
int ps5_panicdump_synth(void)
{
    struct pd_frame f;
    int rc;

    pd_zero(&f, sizeof(f));
    f.kind = 1;
    f.rsp_old = (ps5_u64)(unsigned long)__builtin_frame_address(0);
    f.rbp = (ps5_u64)(unsigned long)__builtin_frame_address(0);
    f.rflags = 0x200;
    __atomic_store_n(&pd_c.synth_busy, 1, __ATOMIC_RELEASE);
    rc = pd_stage1(&f, PDF_ENTRY_SYNTH, pd_c.mode, 1, pd_e.cpuid());
    __atomic_store_n(&pd_c.synth_busy, 0, __ATOMIC_RELEASE);
    if (rc == -1)
        return -1;
    return pdf_check((const ps5_u8 *)(unsigned long)W.base, PDF_REGION_LEN);          /* reads back through the BAR: header, then total_len bytes */
}

unsigned ps5_panicdump_mode(void)
{
    return pd_c.mode;
}

void ps5_panicdump_set_deadline_ms(unsigned ms)
{
    pd_c.deadline_ms = ms < 3000u ? 3000u : (ms > 5000u ? 5000u : ms);
}

void ps5_panicdump_stage_ctl(unsigned ctl)
{
    pd_c.pending_ctl = ctl;
    if (pd_c.armed) {
        if (ctl & PS5_PD_CTL_MODE_MASK)
            (void)ps5_panicdump_set_mode((ctl & PS5_PD_CTL_MODE_MASK) - 1u);
        __atomic_or_fetch(&pd_c.action, ctl & (PS5_PD_CTL_SYNTH | PS5_PD_CTL_PANIC | PS5_PD_CTL_RESETNOW), __ATOMIC_RELEASE);
    }
}

static void pd_wr64(ps5_u64 a, ps5_u64 v)
{
    *(volatile ps5_u64 *)(unsigned long)a = v;
}

#include "ps5_panicdump_pad.inc"

int ps5_panicdump_set_mode(unsigned mode)
{
    if (mode > PDF_MODE_GRACEFUL)
        return -1;
    if (pd_c.armed) {
        struct ps5_bases b;

        b.text = pd_text;
        b.data = pd_text;
        /* PARK and GRACEFUL keep the other CPUs running (stop_cpus_hard returns at once); IMMEDIATE needs Sony's stop. */
        if (ps5_panicdiag_set_stop_cpus(&b, mode == PDF_MODE_IMMEDIATE) != 0)
            return -1;
    }
    __atomic_store_n(&pd_c.mode, mode, __ATOMIC_RELEASE);
    return 0;
}

#ifndef PS5_PANICDUMP_HOST_TEST
/* ---- the real environment ------------------------------------------------------------------------------------------------------------------------------------------- */
#include "lkl_kabi.h"
#include "../ps5/ps5_vitals.h"

extern struct lkl_kabi lkl_core_kabi PD_HIDDEN;
extern char lkl_blob_header[] PD_HIDDEN;                 /* image base: struct lkl_blob_header (core/entry/blob_header.c) */
extern char lkl_core_log[] PD_HIDDEN;                    /* struct lkl_log_ring (core/host/host_log.c), 0x40080 bytes */
extern void lkl_core_set_dead(unsigned reason) PD_HIDDEN;
extern int lkl_core_teardown(unsigned timeout_ms) PD_HIDDEN;
extern unsigned long host_thread_create_named(void (*fn)(void *), void *arg, const char *name) PD_HIDDEN;
extern int host_thread_join_handle(unsigned long tid) PD_HIDDEN;
extern int lkl_host_wait_ms_teardown(unsigned *word, unsigned val, unsigned timeout_ms) PD_HIDDEN;
extern void lkl_host_wake(const void *word) PD_HIDDEN;
extern void ps5_vitals_snapshot(struct ps5_vitals *v) __attribute__((weak));
extern int lkl_pf_panic_view(struct ps5_pd_pfview *v) __attribute__((weak));
extern int ps5_pf_priority(const char *role, unsigned priority) __attribute__((weak));

#define PD_LOG_RING_BYTES 0x40080u
#define PD_DEAD_HALT      6u                             /* LKL_HOST_DEAD_HALT: Linux is gone, not a failure */
#define PD_HOSTIO_MS      900u

static unsigned long pd_rescue_tid;

static ps5_u64 r_rdtsc(void)
{
    ps5_u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((ps5_u64)hi << 32) | lo;
}

static void r_sfence(void)
{
    __asm__ volatile("sfence" ::: "memory");
}

/* FCRAM is device memory behind a BAR (mapped uncached): byte moves like Sony's own writer (`rep movsb`, dis 0xc842d0); movsq only when PD_RF_WIDE_COPY was set after the phase-1 test. */
static void r_uc_copy(ps5_u64 dst, const void *src, ps5_u32 n, ps5_u32 wide)
{
    unsigned long d = (unsigned long)dst, c = n;
    const void *s = src;

    if (wide && n >= 8) {
        unsigned long q = n / 8;

        __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(q) :: "memory");
        c = n & 7u;
    }
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(c) :: "memory");
}

static void r_uc_store32(ps5_u64 dst, ps5_u32 v)
{
    *(volatile ps5_u32 *)(unsigned long)dst = v;
    __asm__ volatile("sfence" ::: "memory");
}

static ps5_u64 r_cr(unsigned n)
{
    ps5_u64 v = 0;

    switch (n) {
    case 0: __asm__ volatile("mov %%cr0, %0" : "=r"(v)); break;
    case 2: __asm__ volatile("mov %%cr2, %0" : "=r"(v)); break;
    case 3: __asm__ volatile("mov %%cr3, %0" : "=r"(v)); break;
    case 4: __asm__ volatile("mov %%cr4, %0" : "=r"(v)); break;
    default: break;
    }
    return v;
}

static void r_irq(int on)
{
    if (on)
        __asm__ volatile("sti" ::: "memory");
    else
        __asm__ volatile("cli" ::: "memory");
}

static void r_pause(void)
{
    __asm__ volatile("pause" ::: "memory");
}

static void r_idle(void)
{
    __asm__ volatile("hlt" ::: "memory");
}

static int r_kptr_ok(ps5_u64 a, ps5_u32 len)
{
    return a >= 0xffff800000000000ull && a + len >= a && len <= (64u << 20);
}

static ps5_u64 r_curthread(void)
{
    ps5_u64 td;

    __asm__ volatile("movq %%gs:0, %0" : "=r"(td));
    return td;
}

static ps5_u32 r_cpuid(void)
{
    ps5_u32 id;

    __asm__ volatile("movl %%gs:0x34, %0" : "=r"(id));
    return id;
}

static void r_thread_info(ps5_u64 td, struct pd_tinfo *o)
{
    const struct lkl_kabi *k = &lkl_core_kabi;
    ps5_u64 proc;
    ps5_u32 i;

    pd_zero(o, sizeof(*o));
    if (!r_kptr_ok(td, 0x1000u))
        return;
    if (k->thread_td_tid >= 0x1000u || k->thread_td_proc >= 0x1000u || k->thread_td_name >= 0x1000u || k->proc_p_pid >= 0x1000u)
        return;
    o->tid = pd_ld32(td + k->thread_td_tid);
    for (i = 0; i < sizeof(o->name) - 1; i++) {
        const char c = *(const volatile char *)(unsigned long)(td + k->thread_td_name + i);

        if (c == 0)
            break;
        o->name[i] = (c >= 0x20 && c < 0x7f) ? c : '?';
    }
    proc = pd_ld64(td + k->thread_td_proc);
    if (proc && !(proc & 7) && pd_ok(proc, k->proc_p_pid + 4u)) {
        o->pid = pd_ld32(proc + k->proc_p_pid);
        o->valid = 1;
    }
    if (k->thread_td_kstack < 0x1000u && k->thread_td_kstack_pages < 0x1000u) {
        o->kstack = pd_ld64(td + k->thread_td_kstack);
        o->kpages = pd_ld32(td + k->thread_td_kstack_pages);
    }
}

static void r_icc_crash(ps5_u64 td)
{
    ((void (*)(ps5_u64))(unsigned long)pd_t(PDF_ICC_CRASH))(td);
}

static int r_icc_send(void *msg)
{
    return ((int (*)(void *, int))(unsigned long)pd_t(PDF_ICC_FINAL))(msg, 1);
}

static void r_icc_prefix(void)
{
    ((void (*)(void))(unsigned long)pd_t(PDF_ICC_PRE1))();
    ((void (*)(void))(unsigned long)pd_t(PDF_ICC_PRE2))();
}

static void r_bufshutdown(void)
{
    *(volatile ps5_u8 *)(unsigned long)pd_t(PDA_BUFSHUT_DONE) = 1;           /* what kern_reboot does before the call (dis 7fd3c8) */
    ((void (*)(int))(unsigned long)pd_t(PDF_BUFSHUTDOWN))((int)pd_ld32(pd_t(PDA_BUFSHUT_ARG)));
}

static int r_dounmount(ps5_u64 mp, ps5_u64 td)
{
    return ((int (*)(ps5_u64, int, ps5_u64))(unsigned long)pd_t(PDF_DOUNMOUNT))(mp, (int)PD_MNT_FORCE, td);
}

static void r_mtx_lock(ps5_u64 m)
{
    ((void (*)(ps5_u64, int, const char *, int))(unsigned long)pd_t(PDF_MTX_LOCK))(m, 0, (const char *)0, 0);
}

static void r_mtx_unlock(ps5_u64 m)
{
    ((void (*)(ps5_u64, int, const char *, int))(unsigned long)pd_t(PDF_MTX_UNLOCK))(m, 0, (const char *)0, 0);
}

static void r_nvme_final(void)
{
    ((void (*)(void))(unsigned long)pd_t(PDF_NVME_FINAL))();
}

/* Stop the guest: DEAD(HALT) is the core's own "Linux is gone" state; every entry unwinds and no host operation is issued afterwards. */
static int r_stop_guest(void)
{
    lkl_core_set_dead(PD_DEAD_HALT);
    return 0;
}

/* Our block and socket host I/O and the host files: the core's DEAD drain (joins the workers, closes the descriptors, stops the net kthread, releases the host layer).  Our own thread counts
 * as a kthread, so the very last step (host_fini) answers EBUSY; the devices are closed by then. */
static int r_stop_hostio(void)
{
    return lkl_core_teardown(PD_HOSTIO_MS);
}

static const void *r_core_hdr(void)
{
    return lkl_blob_header;
}

static const void *r_log_ring(ps5_u32 *len)
{
    *len = PD_LOG_RING_BYTES;
    return lkl_core_log;
}

static ps5_u32 r_vitals(void *buf, ps5_u32 cap)
{
    struct ps5_vitals v;
    ps5_u32 n = (ps5_u32)sizeof(v);

    if (!ps5_vitals_snapshot || n > cap)
        return 0;
    ps5_vitals_snapshot(&v);
    pd_copy(buf, &v, n);
    return n;
}

static int r_pf_view(struct ps5_pd_pfview *v)
{
    return lkl_pf_panic_view ? lkl_pf_panic_view(v) : -1;
}

static void r_rescue_entry(void *arg)
{
    if (ps5_pf_priority)
        (void)ps5_pf_priority("panicdump", 767);
    pd_rescue(arg);
}

static int r_thread_start(void (*fn)(void *), void *arg)
{
    (void)fn;
    pd_rescue_tid = host_thread_create_named(r_rescue_entry, arg, "lkl-pdump");
    return pd_rescue_tid ? 0 : -1;
}

static void r_thread_stop(volatile ps5_u32 *word)
{
    *word = 1;
    lkl_host_wake((const void *)word);
    if (pd_rescue_tid)
        (void)host_thread_join_handle(pd_rescue_tid);
    pd_rescue_tid = 0;
}

static int r_sleep_ms(volatile ps5_u32 *word, ps5_u32 ms)
{
    return lkl_host_wait_ms_teardown((unsigned *)(unsigned long)word, 0, ms) == 2;
}

static void pd_env_real(void)
{
    pd_e.rdtsc = r_rdtsc;
    pd_e.sfence = r_sfence;
    pd_e.uc_copy = r_uc_copy;
    pd_e.uc_store32 = r_uc_store32;
    pd_e.cr = r_cr;
    pd_e.irq = r_irq;
    pd_e.pause = r_pause;
    pd_e.idle = r_idle;
    pd_e.kptr_ok = r_kptr_ok;
    pd_e.curthread = r_curthread;
    pd_e.cpuid = r_cpuid;
    pd_e.thread_info = r_thread_info;
    pd_e.icc_crash = r_icc_crash;
    pd_e.icc_send = r_icc_send;
    pd_e.icc_prefix = r_icc_prefix;
    pd_e.bufshutdown = r_bufshutdown;
    pd_e.dounmount = r_dounmount;
    pd_e.mtx_lock = r_mtx_lock;
    pd_e.mtx_unlock = r_mtx_unlock;
    pd_e.nvme_final = r_nvme_final;
    pd_e.stop_guest = r_stop_guest;
    pd_e.stop_hostio = r_stop_hostio;
    pd_e.core_hdr = r_core_hdr;
    pd_e.log_ring = r_log_ring;
    pd_e.vitals = r_vitals;
    pd_e.pf_view = r_pf_view;
    pd_e.thread_start = r_thread_start;
    pd_e.thread_stop = r_thread_stop;
    pd_e.sleep_ms = r_sleep_ms;
}
#endif

int ps5_panicdump_arm(const struct ps5_bases *b)
{
    if (ps5_fw(PS5_FW_LOADER_PROFILE_FIRMWARE) != PD_FIRMWARE_1060)
        return 1;
    if (pd_c.armed) {                                                        /* PREPARE again after a HALT: the host layer is new, so is the rescue thread */
        if (!pd_c.thread_up) {
            pd_c.stop = 0;
            pd_c.thread_up = pd_e.thread_start(pd_rescue, 0) == 0 ? 1u : 0u;
            if (!pd_c.thread_up)
                lkl_printf("ps5: panicdump: rescue thread did not start: GRACEFUL will fall back to IMMEDIATE\n");
        }
        return 0;
    }
    pd_text = b->text;
#ifndef PS5_PANICDUMP_HOST_TEST
    pd_env_real();
#endif
    if (!pd_e.rdtsc)
        return 4;
    pd_zero(&pd_desc, sizeof(pd_desc));
    pd_c.mode = PS5_PANICDUMP_DEFAULT_MODE;
    if (!pd_c.pending_ctl)
        pd_c.pending_ctl = PS5_PANICDUMP_BOOT_CTL;
    pd_c.deadline_ms = 4000;
    pd_c.stop = 0;
    pd_c.req = 0;
    pd_c.step = 0xff;
    pd_c.send_token = 0;
    pd_c.depth = 0;
    pd_c.action = 0;
    pd_desc.entry = (ps5_u64)(unsigned long)&ps5_panicdump_entry;
    pd_desc.stack_top = (ps5_u64)(unsigned long)(pd_stack + PD_STACK_BYTES);
    pd_desc.rec_entry = (ps5_u64)(unsigned long)&ps5_panicdump_entry_rec;
    pd_desc.rec_stack_top = (ps5_u64)(unsigned long)(pd_rstack + PD_RSTACK_BYTES);
    pd_desc.claim = 0;
    pd_desc.magic = PD_DESC_MAGIC;
    if (pd_e.thread_start(pd_rescue, 0) != 0)
        lkl_printf("ps5: panicdump: rescue thread did not start: GRACEFUL will fall back to IMMEDIATE\n");
    else
        pd_c.thread_up = 1;
    pd_c.armed = 1;
    {
        const unsigned ctl = pd_c.pending_ctl;

        if (ctl & PS5_PD_CTL_MODE_MASK)
            pd_c.mode = (ctl & PS5_PD_CTL_MODE_MASK) - 1u;
    }
    if (ps5_panicdump_set_mode(pd_c.mode) != 0) {
        lkl_printf("ps5: panicdump: stop_cpus_hard patch failed: not armed\n");
        pd_c.armed = 0;
        return 5;
    }
    pd_wr64(pd_t(PD_PAD_SLOT), (ps5_u64)(unsigned long)&pd_desc);           /* last: the pad is live from here */
    lkl_printf("ps5: panicdump: armed mode=%u (0 park, 1 immediate, 2 graceful) pad=%llx desc=%llx stack=%llx\n", pd_c.mode, pd_t(PD_PAD_BASE), (ps5_u64)(unsigned long)&pd_desc,
               pd_desc.stack_top);
    if (pd_c.pending_ctl & (PS5_PD_CTL_SYNTH | PS5_PD_CTL_PANIC | PS5_PD_CTL_RESETNOW))
        __atomic_or_fetch(&pd_c.action, pd_c.pending_ctl & (PS5_PD_CTL_SYNTH | PS5_PD_CTL_PANIC | PS5_PD_CTL_RESETNOW), __ATOMIC_RELEASE);
    pd_c.pending_ctl &= PS5_PD_CTL_MODE_MASK;                                /* actions run once */
    return 0;
}

/* teardown_once (core/entry/boot.c) calls this before it waits for the host kthreads to leave: the rescue thread is one of them.  Nothing to do for the rescue thread itself (it runs the teardown
 * in stage 2: req == 2) or while a panic is being handled.  The thread comes back with the next ps5_panicdump_arm. */
void ps5_panicdump_quiesce(void)
{
    if (!pd_c.armed || !pd_c.thread_up || pd_c.req != 0)
        return;
    pd_e.thread_stop(&pd_c.stop);
    pd_c.thread_up = 0;
    pd_c.alive = 0;
}

void ps5_panicdump_disarm(const struct ps5_bases *b)
{
    (void)b;
    if (!pd_c.armed)
        return;
    pd_wr64(pd_t(PD_PAD_SLOT), 0);                                           /* first: no new entry reaches the core */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    pd_desc.magic = 0;
    pd_c.armed = 0;
    if (pd_c.thread_up)
        pd_e.thread_stop(&pd_c.stop);
    pd_c.thread_up = 0;
    pd_desc.entry = pd_desc.rec_entry = pd_desc.stack_top = pd_desc.rec_stack_top = 0;
    pd_c.alive = 0;
}
