/*
 * ps5_panicdump_fmt.h - the FCRAM crash-dump format written by core/target/ps5_diag/ps5_panicdump.c and read after the reboot (manager boot forensics, ps5/panicdump_decode.py).
 *
 * SELF-CONTAINED: only <stdint.h>/<stddef.h>; no core headers.  The manager may include or copy this file.  All integers little endian, all structs are laid out with explicit
 * offsets (no packing pragma needed: every member is naturally aligned, asserted below).
 *
 * Where: FCRAM region [PDF_REGION_OFF, PDF_REGION_OFF + PDF_REGION_LEN) = [0x1fa00000, 0x1fe00000), inside Sony's crash window [0x1f000000, 0x20000000) and below the hypervisor's debug fs
 * at 0x1fe00000.  The header is at the region base, NOT at +0x100 of Sony's window and with a magic that is not Sony's, so neither the kernel (kern.crashdump.dumpmode) nor mini-syscore
 * ever mistakes it for a Sony report.  KVA(off) = *(u64*)(*(u64*)(TEXT+0x3c63420)+0x30) + off  (TEXT = kernel text base).
 *
 * Commit protocol (writer):  state := WRITING;  sections;  sfence;  header fields + section table;  read back the last qword written (drains the UC write buffer);  state := COMPLETE.
 * The header is written again, state staying COMPLETE, each time more sections are out: a dump that was cut off has PDF_F_TRUNCATED and the sections of its last header.
 * A reader accepts a dump only when magic matches, state == COMPLETE, hdr_crc matches and data_crc matches (pdf_check below); anything else is torn/foreign.
 * The region has no magic before its first commit, so WRITING without one is a dump that was cut off before that.
 * The stage-2 block (0x80..0xff) is NOT covered by any checksum: the rescue kthread updates it AFTER the dump is COMPLETE, one aligned dword/qword store per change, and it tells the
 * next boot how far the graceful shutdown got.
 *
 * data_crc covers [PDF_HDR_BYTES, total_len) = the section bodies exactly as stored (the writer checksums the bytes it copied, not the live source).
 * hdr_crc covers header bytes [0, PDF_OFF_HDR_CRC) followed by the section table [PDF_OFF_SECTAB, PDF_HDR_BYTES).
 * CRC algorithm: CRC-32/ISO-HDLC (zlib crc32: reflected, poly 0xedb88320, init 0xffffffff, xorout 0xffffffff), i.e. python zlib.crc32 over the same bytes.
 */
#ifndef PS5_PANICDUMP_FMT_H
#define PS5_PANICDUMP_FMT_H

#include <stddef.h>
#include <stdint.h>

#define PDF_REGION_OFF      0x1fa00000ull
#define PDF_REGION_LEN      0x400000ull                 /* 4 MiB budget */
#define PDF_REGION_END      (PDF_REGION_OFF + PDF_REGION_LEN)
#define PDF_TEXT_SOFTC_OFF  0x3c63420ull                /* TEXT + this: pointer to the fcram softc; [softc + 0x30] = KVA of the BAR mapping (Sony 0xc84600) */
#define PDF_SOFTC_BAR_OFF   0x30u

#define PDF_MAGIC           0x504d554450444b4cull       /* bytes "LKDPDUMP" */
#define PDF_VERSION         1u
#define PDF_HDR_BYTES       0x200u
#define PDF_MAX_SECTIONS    16u

/* header offsets */
#define PDF_OFF_MAGIC       0x00u
#define PDF_OFF_VERSION     0x08u
#define PDF_OFF_HDRSIZE     0x0cu
#define PDF_OFF_SEQ         0x10u
#define PDF_OFF_TSC         0x18u
#define PDF_OFF_TEXT_BASE   0x20u
#define PDF_OFF_FW          0x28u
#define PDF_OFF_MODE        0x2cu
#define PDF_OFF_TOTAL_LEN   0x30u
#define PDF_OFF_NSEC        0x34u
#define PDF_OFF_ENTRY       0x38u
#define PDF_OFF_FLAGS       0x3cu
#define PDF_OFF_CPU         0x40u
#define PDF_OFF_TSC_END     0x48u
#define PDF_OFF_DATA_CRC    0x50u
#define PDF_OFF_HDR_CRC     0x54u
#define PDF_OFF_STATE       0x78u
#define PDF_OFF_S2          0x80u
#define PDF_OFF_SECTAB      0x100u

/* state word values (written last) */
#define PDF_STATE_EMPTY     0u
#define PDF_STATE_WRITING   0x54495257u                 /* "WRIT" */
#define PDF_STATE_COMPLETE  0x504d4f43u                 /* "COMP" */
#define PDF_STATE_CONSUMED  0x534e4f43u                 /* "CONS": the reader may stamp this after it shipped the dump */

/* mode at panic time */
#define PDF_MODE_PARK       0u
#define PDF_MODE_IMMEDIATE  1u
#define PDF_MODE_GRACEFUL   2u

/* entry: which funnel produced the dump */
#define PDF_ENTRY_VPANIC    1u                          /* P3 landing pad (panic()/vpanic) */
#define PDF_ENTRY_DF        2u                          /* P4 (#DF handler's panic call) */

/* flags */
#define PDF_F_TRUNCATED     0x01u                       /* the 4 MiB budget ran out: later sections are shortened or missing */
#define PDF_F_RUNNING       0x02u                       /* other CPUs were not stopped while the dump was written (GRACEFUL/#DF/PARK with P2): sections may be torn */
#define PDF_F_RECURSIVE     0x04u                       /* a fault re-entered the dump path while stage 1 ran: the sections written so far were committed by the recursion entry */
#define PDF_F_NOTRAP        0x08u                       /* no Sony trap record (record section holds the stale/zero record) */
#define PDF_F_RESET         0x10u                       /* the writer intends to reset after this dump (IMMEDIATE/GRACEFUL) */

/* section table entry at PDF_OFF_SECTAB + 16*i: offsets are from the region base */
struct pdf_section {
    uint32_t type, flags, off, len;
};
#define PDF_SF_SHORT        0x1u                        /* section body shorter than the source (budget or range check) */

/* section types */
#define PDF_S_REGS          1u                          /* struct pdf_regs */
#define PDF_S_PANICTEXT     2u                          /* struct pdf_panictext */
#define PDF_S_SONYREC       3u                          /* struct pdf_sonyrec: Sony's own records (raw) */
#define PDF_S_THREAD        4u                          /* struct pdf_thread */
#define PDF_S_BACKTRACE     5u                          /* struct pdf_bt (one per start point) repeated, back to back */
#define PDF_S_STACK         6u                          /* struct pdf_stack_hdr + raw bytes from rsp */
#define PDF_S_COREHDR       7u                          /* the core blob header, raw (0x130 bytes) */
#define PDF_S_VITALS        8u                          /* struct ps5_vitals, raw (len = sizeof at write time) */
#define PDF_S_LOGRING       9u                          /* the whole lkl_log_ring, raw (0x40080 bytes): head, 15 reserved qwords, 2048 x 128-byte entries */
#define PDF_S_PFROWS        10u                         /* struct pdf_pf_hdr + rows (raw lkl_pf_record, newest window) */
#define PDF_S_PFPATHS       11u                         /* struct pdf_pf_hdr + path table (pdf_pf_path entries) */
#define PDF_S_NOTES         12u                         /* struct pdf_notes: mode, timing, step counters of the writer itself */

/* The mark: the core writes it into the region's last bytes at each start.  The next boot reads it to learn whether the memory outlives the way the console went off; a dump that fills the region
 * takes its place. */
#define PDF_MARK_OFF        (PDF_REGION_LEN - 0x20u)
#define PDF_MARK_MAGIC      0x31304b52414d4b4cull       /* bytes "LKMARK01" */
struct pdf_mark {
    uint64_t magic;
    uint64_t wall;                                      /* seconds since 1970, the console's clock */
    uint64_t tsc;
    uint32_t crc;                                       /* over the bytes before it */
    uint32_t rsvd;
};

/* stage-2 block at PDF_OFF_S2 (not checksummed) */
#define PDF_S2_GUEST        0u                          /* guest stopped */
#define PDF_S2_HOSTIO       1u                          /* host block + socket I/O stopped, host files closed */
#define PDF_S2_BUFSHUT      2u                          /* bufshutdown 0xa9bd00 returned */
#define PDF_S2_UNMOUNT      3u                          /* every mount force-unmounted (see s2_result[PDF_S2_UNMOUNT] and the per-mount words) */
#define PDF_S2_NVME         4u                          /* NVMe shutdown notification done */
#define PDF_S2_ICC          5u                          /* ICC Reboot sent (a started bit with no done bit is the normal outcome: the console resets inside the call) */
#define PDF_S2_NSTEPS       6u
#define PDF_S2_MOUNTS       8u                          /* per-mount result words s2_result[8 + i], i = reverse mount order */

struct pdf_s2 {                                         /* 0x80 bytes at PDF_OFF_S2 */
    uint32_t started;                                   /* bit i: step i began */
    uint32_t done;                                      /* bit i: step i finished OK */
    uint32_t failed;                                    /* bit i: step i failed or hit its watchdog */
    uint32_t updates;                                   /* incremented once per update: a reader can tell a stage 2 that never started (0) */
    uint64_t tsc;                                       /* TSC of the last update */
    uint32_t fallback;                                  /* why the panicking CPU reset itself: 0 none (IMMEDIATE/PARK or the rescue thread did it), 1 deadline passed, 2 rescue thread absent or never picked the request up,
                                                         * 3 recursion (a fault re-entered the dump path), 4 a step exceeded its watchdog, 5 the rescue thread returned without resetting */
    uint32_t rsvd;
    uint32_t result[16];                                /* [step]: step detail (see ps5_panicdump.c); [8+i]: per-mount word = errno(16) | is_bfs<<16 | bfs_ec_nonzero<<17 | attempted<<31 */
    uint32_t pad[8];
};

/* ---- section bodies ---- */
struct pdf_regs {                                       /* 0x100 bytes */
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, rflags, cs, ss;                       /* rip = return address of the hook (the call site in vpanic / the #DF handler) */
    uint64_t cr0, cr2, cr3, cr4;
    uint64_t gs_base, kgs_base, fs_base, efer;
    uint64_t rsvd[4];
};
struct pdf_panictext {
    uint64_t panicstr;                                  /* value of panicstr (0: none) */
    uint64_t owner;                                     /* dump-owner word 0x38b62e0 */
    char text[0x100];                                   /* vpanic's buffer 0x38b5060, NUL terminated by the writer */
};
#define PDF_SONY_SAVED_LEN  0x1c0u                      /* 0x38b51e8: panicking CPU's registers as saved by 0x24ba30 */
#define PDF_SONY_REC_LEN    0x1b0u                      /* 0x38b53b8..0x38b5568 */
struct pdf_sonyrec {
    uint8_t saved[PDF_SONY_SAVED_LEN];
    uint8_t rec[PDF_SONY_REC_LEN];
    uint64_t lbr_from, lbr_to;                          /* 0x38b5528 / 0x38b5530 */
};
struct pdf_thread {
    uint64_t td;                                        /* gs:[0] */
    uint32_t cpuid;                                     /* gs:[0x34] */
    uint32_t tid;
    uint32_t pid;
    uint32_t valid;                                     /* bit0 td readable, bit1 proc readable */
    char name[0x20];                                    /* td_name copy */
    uint64_t rsvd;
};
struct pdf_bt {                                         /* followed by nframes qwords (return addresses, as stored on the stack) */
    uint64_t start_rbp;
    uint32_t which;                                     /* 0 = rbp at hook entry, 1 = rbp from Sony's trap record (0x38b5400) */
    uint32_t nframes;
    uint32_t stop;                                      /* why the walk ended: 0 max, 1 null/misaligned rbp, 2 outside the stack range, 3 not increasing, 4 text range */
    uint32_t rsvd;
};
struct pdf_stack_hdr {
    uint64_t rsp;
    uint64_t lo, hi;                                    /* kernel stack bounds used for the range check (0 if unknown) */
    uint32_t len;                                       /* raw bytes following */
    uint32_t rsvd;
};
struct pdf_pf_hdr {
    uint64_t w;                                         /* window number of the newest bank */
    uint32_t nrows, row_size;                           /* PDF_S_PFROWS: rows following; PDF_S_PFPATHS: npaths, entry size */
    uint32_t total_rows;                                /* rows the bank held */
    uint32_t rsvd;
};
struct pdf_notes {
    uint32_t mode, entry;
    uint32_t stage1_us;                                 /* microseconds the stage-1 copy took (TSC based, 1.596 GHz assumed) */
    uint32_t reset_flags;                               /* PD_RF_* the reset primitive ran with */
    uint64_t deadline_tsc;                              /* GRACEFUL: panicking CPU's deadline (0: none) */
    uint64_t budget_used;
    uint32_t entry_depth;                               /* how many times the pad was entered (>1: recursion) */
    uint32_t rsvd;
};

#define PDF_CRC_INIT        0xffffffffu
static inline uint32_t pdf_crc32_update(uint32_t crc, const void *p, size_t n)
{
    static const uint32_t t[16] = { 0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu, 0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
                                    0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu, 0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu };
    const uint8_t *b = (const uint8_t *)p;

    while (n--) {
        crc ^= *b++;
        crc = (crc >> 4) ^ t[crc & 15u];
        crc = (crc >> 4) ^ t[crc & 15u];
    }
    return crc;
}
static inline uint32_t pdf_crc32_final(uint32_t crc)
{
    return ~crc;
}

/* Reader/validator over a copy of the region (avail >= PDF_HDR_BYTES bytes at base).  Returns one of PDF_CHECK_*; PDF_CHECK_OK means the dump is complete and intact. */
#define PDF_CHECK_OK        0
#define PDF_CHECK_EMPTY     1                           /* magic absent: no dump */
#define PDF_CHECK_STATE     2                           /* magic ok, state is not COMPLETE/CONSUMED (torn write) */
#define PDF_CHECK_HDRCRC    3
#define PDF_CHECK_LEN       4                           /* total_len / section table outside the region or the buffer */
#define PDF_CHECK_DATACRC   5
#define PDF_CHECK_VERSION   6
#define PDF_CHECK_CONSUMED  7                           /* intact and already stamped CONSUMED */

static inline uint32_t pdf_ld32(const uint8_t *b, size_t o)
{
    return (uint32_t)b[o] | (uint32_t)b[o + 1] << 8 | (uint32_t)b[o + 2] << 16 | (uint32_t)b[o + 3] << 24;
}
static inline uint64_t pdf_ld64(const uint8_t *b, size_t o)
{
    return (uint64_t)pdf_ld32(b, o) | (uint64_t)pdf_ld32(b, o + 4) << 32;
}

static inline int pdf_check(const uint8_t *base, size_t avail)
{
    uint32_t nsec, total, i, crc;

    if (avail < PDF_HDR_BYTES || pdf_ld64(base, PDF_OFF_MAGIC) != PDF_MAGIC)
        return PDF_CHECK_EMPTY;
    if (pdf_ld32(base, PDF_OFF_VERSION) != PDF_VERSION || pdf_ld32(base, PDF_OFF_HDRSIZE) != PDF_HDR_BYTES)
        return PDF_CHECK_VERSION;
    if (pdf_ld32(base, PDF_OFF_STATE) != PDF_STATE_COMPLETE && pdf_ld32(base, PDF_OFF_STATE) != PDF_STATE_CONSUMED)
        return PDF_CHECK_STATE;
    crc = pdf_crc32_update(PDF_CRC_INIT, base, PDF_OFF_HDR_CRC);
    crc = pdf_crc32_update(crc, base + PDF_OFF_SECTAB, PDF_HDR_BYTES - PDF_OFF_SECTAB);
    if (pdf_crc32_final(crc) != pdf_ld32(base, PDF_OFF_HDR_CRC))
        return PDF_CHECK_HDRCRC;
    total = pdf_ld32(base, PDF_OFF_TOTAL_LEN);
    nsec = pdf_ld32(base, PDF_OFF_NSEC);
    if (total < PDF_HDR_BYTES || total > PDF_REGION_LEN || total > avail || nsec > PDF_MAX_SECTIONS)
        return PDF_CHECK_LEN;
    for (i = 0; i < nsec; i++) {
        const uint32_t off = pdf_ld32(base, PDF_OFF_SECTAB + 16u * i + 8u), len = pdf_ld32(base, PDF_OFF_SECTAB + 16u * i + 12u);

        if (off < PDF_HDR_BYTES || len > total || off > total - len)
            return PDF_CHECK_LEN;
    }
    if (pdf_crc32_final(pdf_crc32_update(PDF_CRC_INIT, base + PDF_HDR_BYTES, total - PDF_HDR_BYTES)) != pdf_ld32(base, PDF_OFF_DATA_CRC))
        return PDF_CHECK_DATACRC;
    return pdf_ld32(base, PDF_OFF_STATE) == PDF_STATE_CONSUMED ? PDF_CHECK_CONSUMED : PDF_CHECK_OK;
}

_Static_assert(offsetof(struct pdf_s2, started) == 0 && offsetof(struct pdf_s2, tsc) == 0x10 && offsetof(struct pdf_s2, fallback) == 0x18 && offsetof(struct pdf_s2, result) == 0x20 &&
               sizeof(struct pdf_s2) == 0x80, "pdf_s2 layout");
_Static_assert(sizeof(struct pdf_section) == 16 && PDF_OFF_SECTAB + PDF_MAX_SECTIONS * 16u == PDF_HDR_BYTES, "section table fills the header");
_Static_assert(PDF_OFF_S2 + sizeof(struct pdf_s2) == PDF_OFF_SECTAB, "stage-2 block fills 0x80..0xff");
_Static_assert(sizeof(struct pdf_regs) == 0x100 && sizeof(struct pdf_panictext) == 0x110 && sizeof(struct pdf_thread) == 0x40 &&
               sizeof(struct pdf_sonyrec) == PDF_SONY_SAVED_LEN + PDF_SONY_REC_LEN + 16 && sizeof(struct pdf_bt) == 24 && sizeof(struct pdf_stack_hdr) == 32 &&
               sizeof(struct pdf_pf_hdr) == 24 && sizeof(struct pdf_notes) == 40, "section body layouts");

#endif
