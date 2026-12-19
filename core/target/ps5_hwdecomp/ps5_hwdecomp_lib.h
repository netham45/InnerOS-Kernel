/*
 * ps5_hwdecomp_lib.h - the PS5 hardware decompression experiment, the part that has no kernel in it (docs/PS5_HWDECOMP.md).
 *
 * Question it answers on the console: does the I/O complex's decompression engine (the ZDE units behind the kernel's a53io_decompress_* calls, kernel_1060.bin 0x6a5d20 / 0x6a5b10) accept the
 * Oodle Kraken blocks of a PC Unreal IoStore (Borderlands 4: 64 KiB blocks, `8C 06`), and how fast?  A few real blocks, with the SHA-256 of their software-decoded output, are read at run time from a
 * LOCAL sample file made from the user's own installed game (HD_FILE_*; tools/ps5-hwdecomp-samples.py): no game data is in this repository.  This file frames a block for the engine, drives the calls through hd_ops (the console binds them to the kernel in ps5_hwdecomp.c; tests/ps5_hwdecomp_host.c binds a
 * software model of the engine over a real software Kraken decoder), compares every output, and times a loop.  It is position independent and has no libc.
 *
 * What is known and what is guessed (V = read from the kernel / the recovered a53 firmware sources, I = inference; nothing here ran on the console):
 *  V  a53io_decompress_kblocks(dst, 0, declen, src, 0, table, 0, 0, &id): declen 1..256 KiB, `table` = one u64 per 128 KiB chunk, low 48 bits the chunk's compressed byte count (1..128 KiB), high
 *     16 bits "extra bits" whose bit 63 the FIRST chunk must have set; wait with a53io_wait_completion(id, &status16, &result32, timeout_ms) (timeout 0 = forever, -1 = poll, else milliseconds).
 *  V  a53io_decompress_block(dst, dst_capacity, src, src_len, 0, &id): the memory to memory form devpfs uses; src <= 128 KiB, no table.
 *  V  the software "headerless" Kraken decoder in the same kernel takes a chunk WITHOUT the 2 byte block header and the 3 byte quantum header, and its mode / lz / memcpy choices as parameters.
 *  I  that the table's extra bits carry those choices: bit 15 = the chunk header's "LZ" bit (0x800000 of the 24 bit chunk header), the next four bits the chunk mode.  Which bit holds the mode is a
 *     guess, so the experiment tries five encodings (hd_extra_bits) on the first mode-1 sample.  Mode 0 (the common case at the highest compression levels) needs none of them.
 *  I  that the engine wants the chunk body only (HD_SRC_BODY).  The experiment also tries the chunk with its header (HD_SRC_CHUNK) and the whole PC block (HD_SRC_FULL).
 *
 * RISK (also in docs/PS5_HWDECOMP.md): every a53io request goes through the one A53 ring that serves the SSD (BFS reads, swap, AMPR).  ps5_ampr_diag.c documents that the A53MM context mutex is held across
 * an unbounded sleep by the AMPR wait; this experiment's own wait is bounded (HD_WAIT_MS), but a decode the engine never finishes would leave its ring entry, and the request buffers, owned by the A53.  The
 * experiment therefore stops at the first timeout, leaks its buffers for good, and never retries.  A hung engine can still stall SSD I/O console wide: the experiment is opt-in (ps5_hwdecomp=1).
 */
#ifndef PS5_HWDECOMP_LIB_H
#define PS5_HWDECOMP_LIB_H

typedef unsigned char hd_u8;
typedef unsigned short hd_u16;
typedef unsigned int hd_u32;
typedef unsigned long long hd_u64;

#define HD_CHUNK_MAX      0x20000u        /* one chunk of the engine's table: 128 KiB, in and out (a53io_decompress_kblocks refuses 0x20001 and more) */
#define HD_ALIGN          0x4000u         /* the PS5's 16 KiB page: every buffer handed to the engine starts on one (a53io bounces an unaligned buffer through its own staging) */
#define HD_ETIMEDOUT      35              /* the kernel's EWOULDBLOCK, what a53io_wait_completion returns when its timeout ran out */
#define HD_WAIT_MS        2000            /* every wait */
#define HD_BUDGET_NS      40000000000ull  /* the whole experiment, from its first call: no further call is made after this */
#define HD_LOOP_ITERS     1000u
#define HD_Q              4u              /* depth of the pipelined run */
#define HD_MAX_ATTEMPTS   12u
#define HD_MAX_SAMPLES    8u
#define HD_NVARIANTS      5u

enum hd_api { HD_API_K = 0, HD_API_B = 1 };                                      /* a53io_decompress_kblocks (with a table) / a53io_decompress_block */
enum hd_src { HD_SRC_BODY = 0, HD_SRC_CHUNK = 1, HD_SRC_FULL = 2 };              /* what is given to the engine: the chunk body / the chunk with its 3 byte header / the whole PC block */
enum hd_out { HD_OUT_MATCH = 0, HD_OUT_DIFF = 1, HD_OUT_SUBMIT = 2, HD_OUT_WAIT = 3, HD_OUT_STATUS = 4, HD_OUT_TIMEOUT = 5, HD_OUT_GUARD = 6, HD_OUT_SKIP = 7 };
enum hd_state {
    HD_ST_OK = 0,           /* a framing decoded the samples (see matched) and the loops ran clean */
    HD_ST_NO_FRAMING = 1,   /* no attempt on the first sample produced its software-decoded bytes */
    HD_ST_TIMEOUT = 2,      /* a wait ran out: the buffers are leaked, nothing else was called */
    HD_ST_NO_MEMORY = 3,
    HD_ST_BAD_SAMPLE = 4,   /* a sample is not a single-chunk LZ Kraken block this framing handles (a file the tool should not have written) */
    HD_ST_BUDGET = 5,       /* HD_BUDGET_NS ran out between calls */
    HD_ST_LOOP_FAIL = 6     /* a loop iteration failed (error or mismatch): the loop stopped at the first */
};
enum hd_ferr { HD_FE_OK = 0, HD_FE_SHORT = 1, HD_FE_BLOCKHDR = 2, HD_FE_QUANTUM = 3, HD_FE_STORED = 4, HD_FE_CHUNK = 5, HD_FE_NOLZ = 6, HD_FE_SIZE = 7 };

struct hd_sample {
    const hd_u8 *block;     /* the PC block exactly as the .ucas stores it (2 byte block header, quantum header, chunk header, body) */
    hd_u32 block_len;
    hd_u32 dec_len;         /* its decoded size (64 KiB) */
    hd_u32 index;           /* its number in the container (provenance only) */
    hd_u32 mode;            /* its chunk mode as the extractor saw it (provenance; the framing reads it from the block) */
    hd_u8 sha[32];          /* SHA-256 of the software decoder's output */
};

/* The block cut up.  Kraken (powzix ooz Kraken_DecodeStep / Kraken_DecodeQuantum): a 2 byte block header (0x8C|restart<<7|uncompressed<<6, decoder 6 | checksum<<7), then per 256 KiB quantum a 3 byte
 * header (18 bit compressed size - 1; 0x3ffff = a special form), then per 128 KiB chunk a 3 byte chunk header (bit 23 LZ, bits 19..22 mode, bits 0..18 body size).  Only the case an IoStore block is
 * (one quantum, one LZ chunk of at most 128 KiB) is framed; anything else is refused, never guessed. */
struct hd_frame {
    const hd_u8 *blk;
    hd_u32 blk_len;
    hd_u32 dec_len;
    hd_u32 body_off;        /* offset of the chunk body in blk (8) */
    hd_u32 body_len;        /* the chunk's body bytes */
    hd_u32 chunk_hdr;       /* the 24 bit chunk header */
    hd_u32 mode;            /* chunk_hdr bits 19..22 */
};

/* 0 or an hd_ferr. */
int hd_frame_parse(const hd_u8 *blk, hd_u32 blk_len, hd_u32 dec_len, struct hd_frame *f);
/* The 16 extra bits of the engine's table entry, encoding `variant` (0..HD_NVARIANTS-1) of "which bit carries the mode":
 *   0  bit 15 only (the LZ flag; no mode)        1  the chunk header's flag and mode bits (header bits 19..23) lifted to bits 11..15: flag at 15, mode at 11..14
 *   2  bit 15 | mode                             3  bit 15 | mode << 1             4  bit 15 | mode << 14
 * For mode 0 every variant is 0x8000. */
hd_u16 hd_extra_bits(const struct hd_frame *f, unsigned variant);
/* One table entry: the chunk's compressed byte count in the low 48 bits, the extra bits above (what a53io_decompress_kblocks reads). */
hd_u64 hd_table_entry(hd_u32 len, hd_u16 extra);

void hd_sha256(const void *data, hd_u32 len, hd_u8 out[32]);

/* The local sample file (never in the repository; made by tools/ps5-hwdecomp-samples.py from the user's installed game and a software Kraken decoder), all little endian:
 *   char magic[8] = "HWDS0001"; u32 count (1..HD_MAX_SAMPLES); u32 reserved (0);
 *   count x { u32 block_len; u32 dec_len; u32 index (the block's number in its container, provenance); u32 mode (its chunk mode, provenance); u8 sha256[32] } = 48 bytes each;
 *   then the blocks, back to back in entry order, exactly block_len bytes each, and nothing after the last.
 * A block is the PC block as the .ucas stores it; sha256 is the digest of its SOFTWARE-decoded output of dec_len bytes. */
#define HD_FILE_MAGIC     "HWDS0001"
#define HD_FILE_HEAD      16u
#define HD_FILE_ENTRY     48u
#define HD_FILE_MAX       0x100000u       /* the largest sample file read (8 blocks of at most 128 KiB, and the table) */
enum hd_serr { HD_SE_OK = 0, HD_SE_SHORT = 1, HD_SE_MAGIC = 2, HD_SE_COUNT = 3, HD_SE_BOUNDS = 4, HD_SE_SIZE = 5, HD_SE_TRAILING = 6 };
/* Parse and validate `file` (len bytes) into out[0..*n); the blocks point INTO `file`, which must outlive them.  Returns 0 or an hd_serr; refuses a block over 128 KiB, a zero size, any overrun. */
int hd_samples_parse(const hd_u8 *file, hd_u32 len, struct hd_sample *out, unsigned max, unsigned *n);

/* The calls.  All return 0 or a positive errno of the kernel; `id` is the request id the wait takes. */
struct hd_ops {
    void *ctx;
    int (*submit_k)(void *ctx, void *dst, hd_u32 declen, const void *src, const hd_u64 *table, hd_u32 *id);
    int (*submit_b)(void *ctx, void *dst, hd_u32 dst_cap, const void *src, hd_u32 src_len, hd_u32 *id);
    int (*wait)(void *ctx, hd_u32 id, hd_u16 *status, hd_u32 *result, int timeout_ms);      /* HD_ETIMEDOUT when the timeout ran out; the request then stays the A53's */
    hd_u64 (*now_ns)(void *ctx);
    void *(*alloc)(void *ctx, hd_u64 bytes);                                               /* wired kernel memory, zeroed; never freed (see RISK) */
};

struct hd_attempt_res {
    hd_u8 api, src, var, outcome;
    int rc;                 /* submit or wait errno */
    hd_u32 status;          /* the request's 16 bit status word */
    hd_u32 result;          /* the request's 32 bit result (the decoded byte count when the engine reports it) */
};

struct hd_result {
    hd_u32 state;
    hd_u32 nattempts;
    struct hd_attempt_res att[HD_MAX_ATTEMPTS];
    hd_u32 have_winner;
    hd_u8 win_api, win_src, win_var1;       /* the framing that decoded the first sample; win_var1 = the extra-bits variant that decoded a mode-1 sample, 0xff when none did */
    hd_u32 nsamples;
    hd_u8 sample_out[HD_MAX_SAMPLES];       /* an hd_out per sample with the winning framing */
    hd_u32 matched;
    hd_u32 iters;                           /* serial iterations that completed and matched */
    hd_u32 p50_us, p99_us, min_us, max_us;
    hd_u32 mibps;                           /* serial: decoded MiB/s over the timed calls only */
    hd_u32 q_iters, mibps_q;                /* pipelined HD_Q deep */
    hd_u32 fail_iter, fail_out;             /* the first loop failure */
    hd_u32 leaked;                          /* buffers left to the A53 (a timeout) */
};

/* Run everything.  `lat` has room for HD_LOOP_ITERS u32 (the caller keeps it off the thread's small stack).  Bounded: each wait HD_WAIT_MS, the whole run HD_BUDGET_NS, at most
 * HD_MAX_ATTEMPTS framing attempts, and it stops for good at the first timeout. */
void hd_experiment(const struct hd_ops *ops, const struct hd_sample *s, unsigned n, hd_u32 *lat, struct hd_result *r);

#endif
