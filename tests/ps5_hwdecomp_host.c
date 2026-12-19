/*
 * ps5_hwdecomp_host.c - host test of the hardware decompression experiment's framing, size table, driver and bounds (core/target/ps5_hwdecomp/ps5_hwdecomp_lib.c) against a SOFTWARE Kraken decoder.
 *
 * The decoder is powzix's ooz (GPL, so not in this repository): tests/ps5_hwdecomp_host.py builds it from $OOZ_SRC into a shared library with `int ooz_decompress(src, n, dst, dn)` and passes its path as
 * argv[1]; argv[2] is the LOCAL sample file ($PS5_HWDECOMP_SAMPLES: real blocks of the user's own installed game, made by tools/ps5-hwdecomp-samples.py; nothing of any game is in this repository).
 * Without both, only what needs neither runs (SHA-256, framing and its refusals, the sample file parser, all on synthetic blocks) and the engine model is skipped.
 *
 * The "engine" is a software model of a53io_decompress_kblocks / a53io_decompress_block under one hypothesis about what the hardware wants (which call, whether it is given the chunk body, the chunk with its
 * header or the whole block, and which table bit carries the chunk mode).  It rebuilds a PC block from what the driver hands it and decodes THAT with ooz, so a framing the hypothesis does not accept fails
 * the way the console would (an error status or different bytes), and a framing it does accept must reproduce the software decode bit for bit.  The driver must find the hypothesis from nothing.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps5_hwdecomp_lib.c"

static struct hd_sample samples[HD_MAX_SAMPLES];     /* from the local sample file ($PS5_HWDECOMP_SAMPLES), never from this repository */
static unsigned ns;
#define NS ns
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static int (*ooz)(const unsigned char *, size_t, unsigned char *, size_t);

/* ---- the software engine model ---- */
struct pend { int used, api; void *dst; unsigned declen, srclen; const unsigned char *src; hd_u64 entry; };
struct engine {
    int api_ok[2];                  /* which of K / B it accepts */
    int src;                        /* HD_SRC_*: what it is given */
    int var;                        /* K: which extra-bits encoding carries the mode; -1 = none works (always an error status) */
    int flip_after;                 /* corrupt one output byte from the n-th decode on (0 never) */
    int overrun_after;              /* write one byte past the output from the n-th decode on */
    int hang_at;                    /* the n-th wait times out */
    int jump_at;                    /* the n-th wait takes 50 s */
    int stale_after;                /* from the n-th decode on report success without writing anything */
    int alloc_fail;
    unsigned submits, waits, decodes, allocs;
    hd_u64 now;
    struct pend p[64];
    unsigned nextid;
};

static int e_submit(struct engine *e, int api, void *dst, unsigned declen, const void *src, unsigned srclen, hd_u64 entry, hd_u32 *id)
{
    unsigned i;

    e->submits++;
    e->now += 3000;
    if (!e->api_ok[api])
        return 22;
    for (i = 0; i < 64; i++)
        if (!e->p[i].used) {
            e->p[i] = (struct pend){ 1, api, dst, declen, srclen, src, entry };
            *id = i + 1;
            return 0;
        }
    return 12;
}

static int e_submit_k(void *c, void *dst, hd_u32 declen, const void *src, const hd_u64 *table, hd_u32 *id)
{
    /* the kernel's own checks (0x6a5d20): declen 1..256 KiB, every entry nonzero and under 0x20001, the first with bit 63 */
    if (declen == 0 || declen > 0x40000 || (table[0] >> 63) == 0 || (table[0] & 0xffffffffffffull) == 0 || (table[0] & 0xffffffffffffull) > 0x20000)
        return 22;
    return e_submit(c, HD_API_K, dst, declen, src, (unsigned)(table[0] & 0xffffffffffffull), table[0], id);
}

static int e_submit_b(void *c, void *dst, hd_u32 cap, const void *src, hd_u32 len, hd_u32 *id)
{
    if (len > 0x20000)
        return 22;
    return e_submit(c, HD_API_B, dst, cap, src, len, 0, id);
}

static int e_wait(void *c, hd_u32 id, hd_u16 *status, hd_u32 *result, int timeout_ms)
{
    struct engine *e = c;
    struct pend *p;
    unsigned char blk[0x20010], out[0x10040];
    unsigned mode = 0, n, extra;
    int got;

    (void)timeout_ms;
    e->waits++;
    *status = 0;
    *result = 0;
    CHECK(id >= 1 && id <= 64 && e->p[id - 1].used);
    p = &e->p[id - 1];
    if ((int)e->waits == e->hang_at)
        return HD_ETIMEDOUT;                    /* the request stays pending: its slot is never freed */
    p->used = 0;
    e->now += 40000 + (++e->decodes % 50 == 0 ? 400000 : 0);
    if ((int)e->waits == e->jump_at)
        e->now += 50000000000ull;
    if (e->var < 0) {
        *status = 0x10;
        return 0;
    }
    extra = (unsigned)(p->entry >> 48);
    if (p->api == HD_API_K) {
        if (!(extra & 0x8000)) { *status = 0x11; return 0; }
        switch (e->var) {
        case 1: mode = (extra >> 11) & 0xf; break;
        case 2: mode = extra & 0xf; break;
        case 3: mode = (extra >> 1) & 0xf; break;
        case 4: mode = (extra >> 14) & 1; break;
        default: mode = 0;
        }
    }
    if (e->src == HD_SRC_FULL) {
        if (p->srclen > sizeof(blk)) { *status = 0x12; return 0; }
        memcpy(blk, p->src, p->srclen);
        n = p->srclen;
    } else {
        const unsigned char *body = p->src;
        unsigned blen = p->srclen, ch;

        if (e->src == HD_SRC_CHUNK) {
            ch = (unsigned)body[0] << 16 | (unsigned)body[1] << 8 | body[2];
            body += 3;
            blen -= 3;
        } else {
            ch = 0x800000u | mode << 19 | blen;
        }
        blk[0] = 0x8c; blk[1] = 0x06;
        n = blen + 3 - 1;
        blk[2] = (unsigned char)(n >> 16); blk[3] = (unsigned char)(n >> 8); blk[4] = (unsigned char)n;
        blk[5] = (unsigned char)(ch >> 16); blk[6] = (unsigned char)(ch >> 8); blk[7] = (unsigned char)ch;
        memcpy(blk + 8, body, blen);
        n = blen + 8;
    }
    if (e->stale_after && (int)e->decodes >= e->stale_after) {
        *result = p->declen;
        return 0;
    }
    got = ooz(blk, n, out, p->declen);
    if (got != (int)p->declen) {
        *status = 0x13;                         /* an error completion: nothing is written */
        return 0;
    }
    memcpy(p->dst, out, p->declen);
    *result = p->declen;
    if (e->flip_after && (int)e->decodes >= e->flip_after)
        ((unsigned char *)p->dst)[100] ^= 1;
    if (e->overrun_after && (int)e->decodes >= e->overrun_after)
        ((unsigned char *)p->dst)[HD_CHUNK_MAX + 8] = 0;
    return 0;
}

static hd_u64 e_now(void *c)
{
    return ((struct engine *)c)->now;
}

static void *e_alloc(void *c, hd_u64 n)
{
    struct engine *e = c;

    e->allocs++;
    return e->alloc_fail ? NULL : calloc(1, n);
}

static struct hd_result run(struct engine *e, const struct hd_sample *s, unsigned n)
{
    static hd_u32 lat[HD_LOOP_ITERS];
    static struct hd_result r;
    struct hd_ops ops = { e, e_submit_k, e_submit_b, e_wait, e_now, e_alloc };

    hd_experiment(&ops, s, n, lat, &r);
    return r;
}

static struct engine eng(int api_k, int api_b, int src, int var)
{
    struct engine e;

    memset(&e, 0, sizeof(e));
    e.api_ok[0] = api_k;
    e.api_ok[1] = api_b;
    e.src = src;
    e.var = var;
    return e;
}

static void sha_tests(void)
{
    static const struct { const char *msg; const char *hex; } v[] = {
        { "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
        { "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
        { "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
    };
    unsigned i, k;
    hd_u8 d[32];
    char hex[65];

    for (i = 0; i < 3; i++) {
        hd_sha256(v[i].msg, (hd_u32)strlen(v[i].msg), d);
        for (k = 0; k < 32; k++)
            sprintf(hex + 2 * k, "%02x", d[k]);
        CHECK(strcmp(hex, v[i].hex) == 0);
    }
    /* the python half compares hd_sha256 with hashlib over the bytes of every block of the local sample file (when there is one): print them */
    for (i = 0; i < NS; i++) {
        hd_sha256(samples[i].block, samples[i].block_len, d);
        printf("blocksha %u ", i);
        for (k = 0; k < 32; k++)
            printf("%02x", d[k]);
        printf("\n");
    }
}

/* A block with the structure of an IoStore Kraken block and NO game data: the 2 + 3 + 3 byte headers and `body` bytes of arithmetic filler.  It cannot be decoded, only framed. */
static hd_u32 synth(hd_u8 *b, unsigned body, unsigned mode)
{
    const unsigned q = body + 3 - 1, ch = 0x800000u | mode << 19 | body;
    unsigned i;

    b[0] = 0x8c; b[1] = 0x06;
    b[2] = (hd_u8)(q >> 16); b[3] = (hd_u8)(q >> 8); b[4] = (hd_u8)q;
    b[5] = (hd_u8)(ch >> 16); b[6] = (hd_u8)(ch >> 8); b[7] = (hd_u8)ch;
    for (i = 0; i < body; i++)
        b[8 + i] = (hd_u8)(i * 7 + 1);
    return 8 + body;
}

static void frame_tests(void)
{
    unsigned v, mode;
    struct hd_frame f;
    static hd_u8 blk[9000];

    for (mode = 0; mode <= 1; mode++) {
        const hd_u32 n = synth(blk, 4222, mode);

        CHECK(hd_frame_parse(blk, n, 65536, &f) == HD_FE_OK);
        CHECK(f.body_off == 8 && f.body_len == 4222 && f.body_len + 8 == n && f.mode == mode && (f.chunk_hdr & 0x800000));
        CHECK(hd_extra_bits(&f, 0) == 0x8000);
        for (v = 0; v < HD_NVARIANTS; v++) {
            const hd_u16 x = hd_extra_bits(&f, v);

            CHECK(x & 0x8000);
            if (mode == 0)
                CHECK(x == 0x8000);
        }
        if (mode == 1)
            CHECK(hd_extra_bits(&f, 1) == 0x8800 && hd_extra_bits(&f, 2) == 0x8001 && hd_extra_bits(&f, 3) == 0x8002 && hd_extra_bits(&f, 4) == 0xc000);
        CHECK(hd_table_entry(0x1234, 0x8800) == (0x1234ull | 0x8800ull << 48));
        CHECK(hd_table_entry(f.body_len, hd_extra_bits(&f, 1)) >> 63 == 1);
    }
    /* refusals: nothing is guessed */
    {
        const hd_u32 n = synth(blk, 4222, 0);

        CHECK(hd_frame_parse(blk, 7, 65536, &f) == HD_FE_SHORT);
        blk[1] = 0x0a;                                                   /* Mermaid */
        CHECK(hd_frame_parse(blk, n, 65536, &f) == HD_FE_BLOCKHDR);
        synth(blk, 4222, 0);
        blk[0] = 0xcc;                                                   /* stored block */
        CHECK(hd_frame_parse(blk, n, 65536, &f) == HD_FE_BLOCKHDR);
        synth(blk, 4222, 0);
        CHECK(hd_frame_parse(blk, n - 1, 65536, &f) == HD_FE_QUANTUM);   /* the quantum must be the whole block */
        CHECK(hd_frame_parse(blk, n, 0x20001, &f) == HD_FE_SIZE);        /* more than one chunk */
        CHECK(hd_frame_parse(blk, n, 3000, &f) == HD_FE_STORED);         /* compressed size >= decoded size */
        blk[5] &= 0x7f;                                                  /* entropy-only chunk */
        CHECK(hd_frame_parse(blk, n, 65536, &f) == HD_FE_NOLZ);
        synth(blk, 4222, 0);
        blk[7] ^= 1;                                                     /* chunk size disagrees with the quantum */
        CHECK(hd_frame_parse(blk, n, 65536, &f) == HD_FE_CHUNK);
        blk[2] = 0x03; blk[3] = 0xff; blk[4] = 0xff;                     /* the memset / whole-match quantum */
        CHECK(hd_frame_parse(blk, n, 65536, &f) == HD_FE_QUANTUM);
    }

}

/* The sample file parser, on a file made here from the synthetic blocks (no game data). */
static hd_u32 put32(hd_u8 *p, hd_u32 v)
{
    p[0] = (hd_u8)v; p[1] = (hd_u8)(v >> 8); p[2] = (hd_u8)(v >> 16); p[3] = (hd_u8)(v >> 24);
    return 4;
}

static hd_u32 make_file(hd_u8 *f, unsigned count, hd_u32 bodylen)
{
    static hd_u8 blk[9000];
    hd_u32 n = synth(blk, bodylen, 0), off = HD_FILE_HEAD + count * HD_FILE_ENTRY, i, k;

    memcpy(f, HD_FILE_MAGIC, 8);
    put32(f + 8, count);
    put32(f + 12, 0);
    for (i = 0; i < count; i++) {
        hd_u8 *e = f + HD_FILE_HEAD + i * HD_FILE_ENTRY;

        put32(e, n); put32(e + 4, 65536); put32(e + 8, 1000 + i); put32(e + 12, i & 1);
        for (k = 0; k < 32; k++)
            e[16 + k] = (hd_u8)(i * 32 + k);
        memcpy(f + off, blk, n);
        off += n;
    }
    return off;
}

static void parse_tests(void)
{
    static hd_u8 f[HD_FILE_MAX], g[HD_FILE_MAX];
    struct hd_sample out[HD_MAX_SAMPLES];
    unsigned n = 99, i;
    const hd_u32 len = make_file(f, 3, 4222);

    CHECK(hd_samples_parse(f, len, out, HD_MAX_SAMPLES, &n) == HD_SE_OK && n == 3);
    for (i = 0; i < 3; i++) {
        CHECK(out[i].block_len == 8 + 4222 && out[i].dec_len == 65536 && out[i].index == 1000 + i && out[i].mode == (i & 1) && out[i].sha[31] == i * 32 + 31 && out[i].sha[0] == i * 32);
        CHECK(out[i].block == f + HD_FILE_HEAD + 3 * HD_FILE_ENTRY + i * (8 + 4222));     /* the blocks point into the file */
        CHECK(out[i].block[0] == 0x8c);
    }
    CHECK(hd_samples_parse(f, 15, out, HD_MAX_SAMPLES, &n) == HD_SE_SHORT && n == 0);
    memcpy(g, f, len); g[0] = 'X';
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_MAGIC);
    memcpy(g, f, len); put32(g + 8, 0);
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_COUNT);
    memcpy(g, f, len); put32(g + 8, HD_MAX_SAMPLES + 1);
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_COUNT);
    CHECK(hd_samples_parse(f, len, out, 2, &n) == HD_SE_COUNT);                         /* more than the caller has room for */
    memcpy(g, f, len); put32(g + 12, 1);
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_COUNT);            /* reserved word */
    CHECK(hd_samples_parse(f, len - 1, out, HD_MAX_SAMPLES, &n) == HD_SE_BOUNDS);       /* last block cut short */
    CHECK(hd_samples_parse(f, HD_FILE_HEAD + 2 * HD_FILE_ENTRY, out, HD_MAX_SAMPLES, &n) == HD_SE_BOUNDS);   /* table cut short */
    memcpy(g, f, len + 1); g[len] = 0;
    CHECK(hd_samples_parse(g, len + 1, out, HD_MAX_SAMPLES, &n) == HD_SE_TRAILING);
    memcpy(g, f, len); put32(g + HD_FILE_HEAD, 0);
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_SIZE);             /* empty block */
    memcpy(g, f, len); put32(g + HD_FILE_HEAD, HD_CHUNK_MAX + 1);
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_SIZE);             /* block over 128 KiB */
    memcpy(g, f, len); put32(g + HD_FILE_HEAD + 4, 0);
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_SIZE);             /* zero decoded size */
    memcpy(g, f, len); put32(g + HD_FILE_HEAD, 4222 + 8 + 5);                          /* a block length that runs past the file */
    CHECK(hd_samples_parse(g, len, out, HD_MAX_SAMPLES, &n) == HD_SE_BOUNDS);
}

/* The real samples: the local file the tool made from the user's own game ($PS5_HWDECOMP_SAMPLES).  Without it (or without the decoder) the engine model is skipped. */
static int load_samples(const char *path)
{
    static hd_u8 file[HD_FILE_MAX];
    FILE *fp = fopen(path, "rb");
    size_t got;

    CHECK(fp);
    got = fread(file, 1, sizeof(file), fp);
    fclose(fp);
    CHECK(hd_samples_parse(file, (hd_u32)got, samples, HD_MAX_SAMPLES, &ns) == HD_SE_OK);
    return 1;
}

static void sample_hash_tests(void)
{
    unsigned k;

    CHECK(ns == 4);                                                  /* the model below knows the tool's order: mode 0, 1, 0, 1 */
    for (k = 0; k < ns; k++) {
        struct hd_frame fr;

        CHECK(hd_frame_parse(samples[k].block, samples[k].block_len, samples[k].dec_len, &fr) == HD_FE_OK && fr.mode == (k & 1));
    }
    unsigned i;
    static unsigned char out[0x10040];
    hd_u8 d[32];

    for (i = 0; i < NS; i++) {
        CHECK(ooz(samples[i].block, samples[i].block_len, out, samples[i].dec_len) == (int)samples[i].dec_len);
        hd_sha256(out, samples[i].dec_len, d);
        CHECK(memcmp(d, samples[i].sha, 32) == 0);                /* the embedded digest IS the software decode */
    }
}

static void model_tests(void)
{
    struct engine e;
    struct hd_result r;
    unsigned i;

    /* the hypothesis: kblocks, chunk body, the mode in bits 11..14 */
    e = eng(1, 1, HD_SRC_BODY, 1);
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_OK && r.have_winner && r.win_api == HD_API_K && r.win_src == HD_SRC_BODY);
    CHECK(r.win_var1 == 1 && r.matched == NS && r.iters == HD_LOOP_ITERS && r.q_iters == HD_LOOP_ITERS && !r.leaked);
    CHECK(r.nattempts == 3 && r.att[0].outcome == HD_OUT_MATCH && r.att[1].var == 0 && r.att[1].outcome == HD_OUT_DIFF && r.att[2].var == 1 && r.att[2].outcome == HD_OUT_MATCH);
    for (i = 0; i < NS; i++)
        CHECK(r.sample_out[i] == HD_OUT_MATCH);
    CHECK(r.p50_us == 43 && r.p99_us == 443 && r.min_us == 43 && r.max_us == 443);                 /* 3 us submit + 40 us decode; 20 of 1000 take +400 us */
    CHECK(r.mibps >= 1150 && r.mibps <= 1300 && r.mibps_q >= 1150 && r.mibps_q <= 1300);
    CHECK(e.allocs == 1);

    /* the other encodings of the mode are found the same way */
    for (i = 2; i <= 4; i++) {
        e = eng(1, 1, HD_SRC_BODY, (int)i);
        r = run(&e, samples, NS);
        CHECK(r.state == HD_ST_OK && r.win_api == HD_API_K && r.win_var1 == i && r.matched == NS);
    }

    /* the engine wants the chunk with its header: kblocks/body fails, kblocks/chunk wins; the mode rides in the chunk header, so the first variant does */
    e = eng(1, 1, HD_SRC_CHUNK, 0);
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_OK && r.win_api == HD_API_K && r.win_src == HD_SRC_CHUNK && r.win_var1 == 0 && r.matched == NS && r.att[0].outcome != HD_OUT_MATCH);

    /* only the block call: no extra bits, so a mode-1 block cannot be told and only the mode-0 ones match; the loops use those */
    e = eng(0, 1, HD_SRC_BODY, 0);
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_OK && r.win_api == HD_API_B && r.win_src == HD_SRC_BODY && r.win_var1 == 0xff && r.matched == 2);
    CHECK(r.att[0].outcome == HD_OUT_SUBMIT && r.att[0].rc == 22 && r.att[1].outcome == HD_OUT_SUBMIT);
    CHECK(r.sample_out[0] == HD_OUT_MATCH && r.sample_out[1] == HD_OUT_DIFF && r.sample_out[2] == HD_OUT_MATCH && r.sample_out[3] == HD_OUT_DIFF);

    /* the block call wants the whole PC block: found last */
    e = eng(0, 1, HD_SRC_FULL, 0);
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_OK && r.win_api == HD_API_B && r.win_src == HD_SRC_FULL && r.matched == NS && r.nattempts == 5);

    /* nothing the experiment tries is accepted: no framing, no loop, no bytes counted */
    e = eng(1, 1, HD_SRC_BODY, -1);
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_NO_FRAMING && !r.have_winner && r.nattempts == 6 && r.iters == 0 && r.mibps == 0);

    /* a wait that times out: stop for good, buffers left to the A53, not a single further call */
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.hang_at = 3;
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_TIMEOUT && r.leaked == 1 && e.waits == 3 && e.submits == 3 && r.att[2].outcome == HD_OUT_TIMEOUT);
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.hang_at = 300;                                                 /* in the serial loop */
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_TIMEOUT && r.leaked == 1 && r.fail_out == HD_OUT_TIMEOUT && e.waits == 300 && e.submits == 300);
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.hang_at = 1100;                                                /* in the pipelined loop: the ones already submitted are still waited for, the hang is the last call */
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_TIMEOUT && r.leaked == 1 && e.waits == 1100 && r.iters == HD_LOOP_ITERS);

    /* a wrong byte in the loop stops it at once and the statistics cover what completed */
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.flip_after = 500;
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_LOOP_FAIL && r.fail_out == HD_OUT_DIFF && r.iters > 400 && r.iters < 500 && r.q_iters == 0 && r.p50_us == 43);
    CHECK(e.waits == e.submits && e.waits > r.iters);               /* no call after the failing one */
    /* an engine that reports success and writes nothing is caught even when the buffer still holds the right bytes of the previous decode (one sample, one slot) */
    e = eng(1, 1, HD_SRC_BODY, 0);
    e.stale_after = 100;
    r = run(&e, samples, 1);
    CHECK(r.state == HD_ST_LOOP_FAIL && r.fail_out == HD_OUT_DIFF && r.iters > 90 && r.iters < 100);
    /* a wait that times out in the first attempt, and in the all-samples pass */
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.hang_at = 1;
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_TIMEOUT && r.leaked == 1 && e.submits == 1 && e.waits == 1 && r.nattempts == 1 && r.att[0].outcome == HD_OUT_TIMEOUT);
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.hang_at = 5;
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_TIMEOUT && r.leaked == 1 && e.submits == 5 && e.waits == 5 && r.sample_out[1] == HD_OUT_TIMEOUT);
    /* a write past the output buffer is caught by the guard */
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.overrun_after = 50;
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_LOOP_FAIL && r.fail_out == HD_OUT_GUARD);

    /* the whole-run bound */
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.jump_at = 40;
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_BUDGET && r.iters > 0 && r.iters < 40);

    /* no memory, and a sample that is not framable: no call at all */
    e = eng(1, 1, HD_SRC_BODY, 1);
    e.alloc_fail = 1;
    r = run(&e, samples, NS);
    CHECK(r.state == HD_ST_NO_MEMORY && e.submits == 0);
    {
        struct hd_sample bad[2];
        hd_u8 blk[64];

        memcpy(bad, samples, sizeof(bad));
        memcpy(blk, samples[1].block, 8);
        bad[1].block = blk;
        bad[1].block_len = 8;
        e = eng(1, 1, HD_SRC_BODY, 1);
        r = run(&e, bad, 2);
        CHECK(r.state == HD_ST_BAD_SAMPLE && e.submits == 0);
        r = run(&e, bad, 0);
        CHECK(r.state == HD_ST_BAD_SAMPLE);
    }
}

int main(int argc, char **argv)
{
    int have_samples = 0;

    if (argc > 2 && argv[2][0])
        have_samples = load_samples(argv[2]);       /* the local sample file made from the user's own game */
    sha_tests();
    frame_tests();
    parse_tests();
    if (argc > 1 && argv[1][0] && have_samples) {
        void *h = dlopen(argv[1], RTLD_NOW);

        CHECK(h);
        *(void **)&ooz = dlsym(h, "ooz_decompress");
        CHECK(ooz);
        sample_hash_tests();
        model_tests();
        printf("hwdecomp host: OK (framing, size table, sample file and driver against a software Kraken decoder on the local samples)\n");
    } else {
        printf("hwdecomp host: OK (SHA-256, framing and the sample file parser on synthetic blocks; the engine model SKIPPED: it needs a software decoder and the local sample file)\n");
    }
    return 0;
}
