/* ps5_hwdecomp_lib.c - see ps5_hwdecomp_lib.h.  Position independent, no libc, small stack (the core's kthreads have 32 KiB): every large object is in the wired region or in the caller's `lat`. */
#include "ps5_hwdecomp_lib.h"
#include "../ps5/ps5_mem.h"

/* ---- SHA-256 (FIPS 180-4) ---- */
static const hd_u32 K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static hd_u32 ror(hd_u32 x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha_block(hd_u32 h[8], const hd_u8 *p)
{
    hd_u32 w[64], a, b, c, d, e, f, g, hh, t1, t2;
    unsigned i;

    for (i = 0; i < 16; i++)
        w[i] = (hd_u32)p[4 * i] << 24 | (hd_u32)p[4 * i + 1] << 16 | (hd_u32)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (; i < 64; i++) {
        const hd_u32 s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const hd_u32 s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void hd_sha256(const void *data, hd_u32 len, hd_u8 out[32])
{
    hd_u32 h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    const hd_u8 *p = (const hd_u8 *)data;
    hd_u8 tail[128];
    hd_u32 rem = len, i, tl;
    hd_u64 bits = (hd_u64)len * 8;

    for (; rem >= 64; rem -= 64, p += 64)
        sha_block(h, p);
    for (i = 0; i < rem; i++)
        tail[i] = p[i];
    tail[rem] = 0x80;
    tl = rem + 1 <= 56 ? 64 : 128;
    for (i = rem + 1; i < tl - 8; i++)
        tail[i] = 0;
    for (i = 0; i < 8; i++)
        tail[tl - 1 - i] = (hd_u8)(bits >> (8 * i));
    sha_block(h, tail);
    if (tl == 128)
        sha_block(h, tail + 64);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (hd_u8)(h[i] >> 24);
        out[4 * i + 1] = (hd_u8)(h[i] >> 16);
        out[4 * i + 2] = (hd_u8)(h[i] >> 8);
        out[4 * i + 3] = (hd_u8)h[i];
    }
}

/* ---- framing ---- */
int hd_frame_parse(const hd_u8 *b, hd_u32 n, hd_u32 dec_len, struct hd_frame *f)
{
    hd_u32 q, size, ch;

    if (n < 8)
        return HD_FE_SHORT;
    /* block header: 0x?C with bits 4,5 clear (bit 6 = stored, bit 7 = restart decoder), decoder 6 (Kraken), no checksums */
    if ((b[0] & 0x3f) != 0x0c || (b[0] & 0x40) != 0 || b[1] != 6)
        return HD_FE_BLOCKHDR;
    if (dec_len == 0 || dec_len > HD_CHUNK_MAX)
        return HD_FE_SIZE;
    q = (hd_u32)b[2] << 16 | (hd_u32)b[3] << 8 | b[4];
    size = q & 0x3ffff;
    if (size == 0x3ffff)
        return HD_FE_QUANTUM;                   /* the memset / whole-match forms */
    if (size + 1 + 5 != n)
        return HD_FE_QUANTUM;                   /* the quantum must be the whole block */
    if (size + 1 >= dec_len)
        return HD_FE_STORED;                    /* a quantum as large as its output is stored raw: no chunk header */
    ch = (hd_u32)b[5] << 16 | (hd_u32)b[6] << 8 | b[7];
    if (!(ch & 0x800000))
        return HD_FE_NOLZ;                      /* an entropy-only chunk: another decoder path */
    if ((ch & 0x7ffff) + 3 != size + 1 || (ch & 0x7ffff) >= dec_len)
        return HD_FE_CHUNK;
    f->blk = b;
    f->blk_len = n;
    f->dec_len = dec_len;
    f->body_off = 8;
    f->body_len = ch & 0x7ffff;
    f->chunk_hdr = ch;
    f->mode = (ch >> 19) & 0xf;
    return HD_FE_OK;
}

hd_u16 hd_extra_bits(const struct hd_frame *f, unsigned variant)
{
    switch (variant) {
    case 1:  return (hd_u16)(((f->chunk_hdr >> 19) & 0x1f) << 11);
    case 2:  return (hd_u16)(0x8000u | f->mode);
    case 3:  return (hd_u16)(0x8000u | (f->mode << 1));
    case 4:  return (hd_u16)(0x8000u | (f->mode << 14));
    default: return 0x8000u;
    }
}

hd_u64 hd_table_entry(hd_u32 len, hd_u16 extra)
{
    return (hd_u64)len | ((hd_u64)extra << 48);
}

/* ---- the local sample file ---- */
static hd_u32 rd32le(const hd_u8 *p)
{
    return (hd_u32)p[0] | (hd_u32)p[1] << 8 | (hd_u32)p[2] << 16 | (hd_u32)p[3] << 24;
}

int hd_samples_parse(const hd_u8 *file, hd_u32 len, struct hd_sample *out, unsigned max, unsigned *n)
{
    hd_u32 count, i, k, off;
    hd_u64 end;
    static const char magic[8] = HD_FILE_MAGIC;

    *n = 0;
    if (len < HD_FILE_HEAD)
        return HD_SE_SHORT;
    for (i = 0; i < 8; i++)
        if (file[i] != (hd_u8)magic[i])
            return HD_SE_MAGIC;
    count = rd32le(file + 8);
    if (count == 0 || count > max || count > HD_MAX_SAMPLES || rd32le(file + 12) != 0)
        return HD_SE_COUNT;
    off = HD_FILE_HEAD + count * HD_FILE_ENTRY;
    if (len < off)
        return HD_SE_BOUNDS;
    end = off;
    for (i = 0; i < count; i++) {
        const hd_u8 *e = file + HD_FILE_HEAD + i * HD_FILE_ENTRY;
        const hd_u32 blen = rd32le(e), dlen = rd32le(e + 4);

        if (blen == 0 || blen > HD_CHUNK_MAX || dlen == 0 || dlen > HD_CHUNK_MAX)
            return HD_SE_SIZE;
        out[i].block = file + end;
        out[i].block_len = blen;
        out[i].dec_len = dlen;
        out[i].index = rd32le(e + 8);
        out[i].mode = rd32le(e + 12);
        for (k = 0; k < 32; k++)
            out[i].sha[k] = e[16 + k];
        end += blen;
        if (end > len)
            return HD_SE_BOUNDS;
    }
    if (end != len)
        return HD_SE_TRAILING;
    *n = count;
    return HD_SE_OK;
}

/* ---- the driver ---- */
#define SRC_SLOT  0x20000u                                  /* a chunk, or a whole PC block, with room */
#define DST_SLOT  (HD_CHUNK_MAX + HD_ALIGN)                  /* 128 KiB of output (the engine's chunk) and a guard page after it */
#define TBL_AREA  HD_ALIGN
#define REGION    (HD_ALIGN + HD_Q * (SRC_SLOT + DST_SLOT) + TBL_AREA)
#define POISON    0x5a
#define GUARD     0xa5

struct hd_run {
    const struct hd_ops *ops;
    hd_u8 *src[HD_Q], *dst[HD_Q];
    hd_u64 *tbl[HD_Q];
    hd_u64 t0;
};

static int same(const hd_u8 *a, const hd_u8 *b, hd_u32 n)
{
    hd_u32 i;

    for (i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int guard_ok(const hd_u8 *g, hd_u32 n)
{
    hd_u32 i;

    for (i = 0; i < n; i++)
        if (g[i] != GUARD)
            return 0;
    return 1;
}

/* Stage sample `s` in slot q as framing (api, src, var).  Returns the source byte count, 0 when the sample cannot be framed. */
static hd_u32 stage(struct hd_run *R, unsigned q, const struct hd_sample *s, unsigned api, unsigned kind, unsigned var)
{
    struct hd_frame f;
    const hd_u8 *from;
    hd_u32 len;

    if (hd_frame_parse(s->block, s->block_len, s->dec_len, &f) != HD_FE_OK)
        return 0;
    if (kind == HD_SRC_FULL) {
        from = s->block;
        len = s->block_len;
    } else if (kind == HD_SRC_CHUNK) {
        from = s->block + 5;
        len = f.body_len + 3;
    } else {
        from = s->block + f.body_off;
        len = f.body_len;
    }
    lkl_mem_cpy(R->src[q], from, len);
    lkl_mem_set(R->dst[q], POISON, s->dec_len);
    lkl_mem_set(R->dst[q] + HD_CHUNK_MAX, GUARD, HD_ALIGN);
    if (api == HD_API_K)
        R->tbl[q][0] = hd_table_entry(len, hd_extra_bits(&f, var));
    return len;
}

static int submit(struct hd_run *R, unsigned q, const struct hd_sample *s, unsigned api, hd_u32 len, hd_u32 *id)
{
    if (api == HD_API_K)
        return R->ops->submit_k(R->ops->ctx, R->dst[q], s->dec_len, R->src[q], R->tbl[q], id);
    return R->ops->submit_b(R->ops->ctx, R->dst[q], s->dec_len, R->src[q], len, id);
}

static unsigned verify(struct hd_run *R, unsigned q, const struct hd_sample *s)
{
    hd_u8 sha[32];

    if (!guard_ok(R->dst[q] + HD_CHUNK_MAX, 256))
        return HD_OUT_GUARD;
    hd_sha256(R->dst[q], s->dec_len, sha);
    return same(sha, s->sha, 32) ? HD_OUT_MATCH : HD_OUT_DIFF;
}

/* One decode in slot 0: stage, submit, wait, compare.  `a` receives what happened. */
static unsigned attempt(struct hd_run *R, const struct hd_sample *s, unsigned api, unsigned kind, unsigned var, struct hd_attempt_res *a)
{
    hd_u32 len, id = 0;
    hd_u16 st = 0;
    hd_u32 res = 0;
    int rc;

    a->api = (hd_u8)api; a->src = (hd_u8)kind; a->var = (hd_u8)var; a->rc = 0; a->status = 0; a->result = 0;
    len = stage(R, 0, s, api, kind, var);
    if (!len)
        return a->outcome = HD_OUT_SKIP;
    rc = submit(R, 0, s, api, len, &id);
    if (rc) {
        a->rc = rc;
        return a->outcome = HD_OUT_SUBMIT;
    }
    rc = R->ops->wait(R->ops->ctx, id, &st, &res, HD_WAIT_MS);
    a->rc = rc; a->status = st; a->result = res;
    if (rc == HD_ETIMEDOUT)
        return a->outcome = HD_OUT_TIMEOUT;
    if (rc)
        return a->outcome = HD_OUT_WAIT;
    if (st)
        return a->outcome = HD_OUT_STATUS;
    return a->outcome = (hd_u8)verify(R, 0, s);
}

static int over_budget(const struct hd_run *R)
{
    return R->ops->now_ns(R->ops->ctx) - R->t0 > HD_BUDGET_NS;
}

static void sort_u32(hd_u32 *v, hd_u32 n)
{
    hd_u32 gap, i, j, t;

    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            t = v[i];
            for (j = i; j >= gap && v[j - gap] > t; j -= gap)
                v[j] = v[j - gap];
            v[j] = t;
        }
}

static hd_u32 mibps(hd_u64 bytes, hd_u64 ns)
{
    /* bytes / 2^20 / (ns / 1e9), in integers that do not overflow for 1000 x 64 KiB */
    if (!ns)
        return 0;
    return (hd_u32)((bytes * 1000000000ull / ns) >> 20);
}

void hd_experiment(const struct hd_ops *ops, const struct hd_sample *s, unsigned n, hd_u32 *lat, struct hd_result *r)
{
    struct hd_run R;
    hd_u8 *base;
    unsigned i, q, v, pick[HD_MAX_SAMPLES], npick = 0, first1 = n;
    static const hd_u8 plan[][3] = {        /* api, src, var: the order is the likelihood (docs/PS5_HWDECOMP.md) */
        { HD_API_K, HD_SRC_BODY, 0 }, { HD_API_K, HD_SRC_CHUNK, 0 }, { HD_API_B, HD_SRC_BODY, 0 },
        { HD_API_B, HD_SRC_CHUNK, 0 }, { HD_API_B, HD_SRC_FULL, 0 }, { HD_API_K, HD_SRC_FULL, 0 },
    };

    lkl_mem_set(r, 0, sizeof(*r));
    r->win_var1 = 0xff;
    r->nsamples = n;
    if (n == 0 || n > HD_MAX_SAMPLES) {
        r->state = HD_ST_BAD_SAMPLE;
        return;
    }
    R.ops = ops;
    R.t0 = ops->now_ns(ops->ctx);
    base = (hd_u8 *)ops->alloc(ops->ctx, REGION);
    if (!base) {
        r->state = HD_ST_NO_MEMORY;
        return;
    }
    base = (hd_u8 *)(((hd_u64)base + HD_ALIGN - 1) & ~(hd_u64)(HD_ALIGN - 1));
    for (q = 0; q < HD_Q; q++) {
        R.src[q] = base + q * SRC_SLOT;
        R.dst[q] = base + HD_Q * SRC_SLOT + q * DST_SLOT;
        R.tbl[q] = (hd_u64 *)(base + HD_Q * (SRC_SLOT + DST_SLOT) + q * 64);
    }
    for (i = 0; i < n; i++) {
        struct hd_frame f;

        if (hd_frame_parse(s[i].block, s[i].block_len, s[i].dec_len, &f) != HD_FE_OK) {
            r->state = HD_ST_BAD_SAMPLE;
            return;
        }
        if (f.mode != 0 && first1 == n)
            first1 = i;
    }

    /* A: which call and framing decode the first sample (the experiment orders the samples so that it is a mode 0 one) */
    for (i = 0; i < sizeof(plan) / sizeof(plan[0]) && r->nattempts < HD_MAX_ATTEMPTS; i++) {
        struct hd_attempt_res *a = &r->att[r->nattempts++];
        const unsigned out = attempt(&R, &s[0], plan[i][0], plan[i][1], plan[i][2], a);

        if (out == HD_OUT_TIMEOUT) {
            r->state = HD_ST_TIMEOUT;
            r->leaked = 1;
            return;
        }
        if (out == HD_OUT_MATCH) {
            r->have_winner = 1;
            r->win_api = plan[i][0];
            r->win_src = plan[i][1];
            break;
        }
        if (over_budget(&R)) {
            r->state = HD_ST_BUDGET;
            return;
        }
    }
    if (!r->have_winner) {
        r->state = HD_ST_NO_FRAMING;
        return;
    }

    /* B: which encoding of the mode a mode-1 sample needs (only the table form has extra bits) */
    if (r->win_api == HD_API_K && first1 < n) {
        hd_u16 tried[HD_NVARIANTS];
        unsigned nt = 0;
        struct hd_frame f;

        (void)hd_frame_parse(s[first1].block, s[first1].block_len, s[first1].dec_len, &f);
        for (v = 0; v < HD_NVARIANTS && r->nattempts < HD_MAX_ATTEMPTS; v++) {
            struct hd_attempt_res *a;
            const hd_u16 e = hd_extra_bits(&f, v);
            unsigned out, k, dup = 0;

            for (k = 0; k < nt; k++)
                dup |= tried[k] == e;
            if (dup)
                continue;                       /* the same entry as an attempt that already ran */
            tried[nt++] = e;
            a = &r->att[r->nattempts++];
            out = attempt(&R, &s[first1], r->win_api, r->win_src, v, a);
            if (out == HD_OUT_TIMEOUT) {
                r->state = HD_ST_TIMEOUT;
                r->leaked = 1;
                return;
            }
            if (out == HD_OUT_MATCH) {
                r->win_var1 = (hd_u8)v;
                break;
            }
            if (over_budget(&R)) {
                r->state = HD_ST_BUDGET;
                return;
            }
        }
    }

    /* C: every sample with the winning framing */
    for (i = 0; i < n; i++) {
        struct hd_attempt_res a;
        struct hd_frame f;
        unsigned out;

        (void)hd_frame_parse(s[i].block, s[i].block_len, s[i].dec_len, &f);
        out = attempt(&R, &s[i], r->win_api, r->win_src, f.mode && r->win_var1 != 0xff ? r->win_var1 : 0, &a);
        r->sample_out[i] = (hd_u8)out;
        if (out == HD_OUT_TIMEOUT) {
            r->state = HD_ST_TIMEOUT;
            r->leaked = 1;
            return;
        }
        if (out == HD_OUT_MATCH)
            pick[npick++] = i;
        if (over_budget(&R)) {
            r->state = HD_ST_BUDGET;
            return;
        }
    }
    r->matched = npick;
    if (!npick) {
        r->state = HD_ST_NO_FRAMING;
        return;
    }

    /* D1: serial, HD_LOOP_ITERS decodes cycling the matched samples; the latency is submit to wait return, the compare is outside it */
    {
        hd_u64 total_ns = 0, bytes = 0;
        hd_u32 it;

        for (it = 0; it < HD_LOOP_ITERS; it++) {
            const struct hd_sample *sm = &s[pick[it % npick]];
            struct hd_frame f;
            hd_u32 len, id = 0, res = 0;
            hd_u16 st = 0;
            hd_u64 t1, t2;
            unsigned out;
            int rc, srcrc;

            (void)hd_frame_parse(sm->block, sm->block_len, sm->dec_len, &f);
            len = stage(&R, 0, sm, r->win_api, r->win_src, f.mode && r->win_var1 != 0xff ? r->win_var1 : 0);
            t1 = ops->now_ns(ops->ctx);
            rc = submit(&R, 0, sm, r->win_api, len, &id);
            srcrc = rc;
            if (!rc) {
                st = 0;
                rc = ops->wait(ops->ctx, id, &st, &res, HD_WAIT_MS);
            }
            t2 = ops->now_ns(ops->ctx);
            if (!srcrc && rc == HD_ETIMEDOUT) {
                r->state = HD_ST_TIMEOUT;
                r->leaked = 1;
                r->fail_iter = it;
                r->fail_out = HD_OUT_TIMEOUT;
                return;
            }
            out = srcrc ? HD_OUT_SUBMIT : rc ? HD_OUT_WAIT : st ? HD_OUT_STATUS : verify(&R, 0, sm);
            if (out != HD_OUT_MATCH) {
                r->state = HD_ST_LOOP_FAIL;
                r->fail_iter = it;
                r->fail_out = out;
                break;
            }
            lat[it] = (hd_u32)(t2 - t1);
            total_ns += t2 - t1;
            bytes += sm->dec_len;
            r->iters = it + 1;
            if (over_budget(&R)) {
                r->state = HD_ST_BUDGET;
                break;
            }
        }
        if (r->iters) {
            sort_u32(lat, r->iters);
            r->min_us = lat[0] / 1000;
            r->max_us = lat[r->iters - 1] / 1000;
            r->p50_us = lat[(r->iters - 1) / 2] / 1000;
            r->p99_us = lat[(r->iters * 99 + 99) / 100 - 1] / 1000;
            r->mibps = mibps(bytes, total_ns);
        }
        if (r->state != HD_ST_OK)
            return;
    }

    /* D2: HD_Q deep: submit HD_Q, then wait for them in order; the wall time of the batches only */
    {
        hd_u64 total_ns = 0, bytes = 0;
        hd_u32 done;

        for (done = 0; done + HD_Q <= HD_LOOP_ITERS; done += HD_Q) {
            const struct hd_sample *sm[HD_Q];
            hd_u32 id[HD_Q], res = 0, len;
            hd_u16 st = 0;
            hd_u64 t1, t2;
            unsigned out = HD_OUT_MATCH, nsub;
            int rc = 0;

            for (q = 0; q < HD_Q; q++) {
                struct hd_frame f;

                sm[q] = &s[pick[(done + q) % npick]];
                (void)hd_frame_parse(sm[q]->block, sm[q]->block_len, sm[q]->dec_len, &f);
                if (!stage(&R, q, sm[q], r->win_api, r->win_src, f.mode && r->win_var1 != 0xff ? r->win_var1 : 0)) {
                    out = HD_OUT_SKIP;
                    break;
                }
            }
            if (out != HD_OUT_MATCH) {
                r->state = HD_ST_LOOP_FAIL;
                r->fail_iter = done;
                r->fail_out = out;
                return;
            }
            t1 = ops->now_ns(ops->ctx);
            for (nsub = 0; nsub < HD_Q && !rc; nsub++) {
                struct hd_frame f;

                (void)hd_frame_parse(sm[nsub]->block, sm[nsub]->block_len, sm[nsub]->dec_len, &f);
                len = r->win_src == HD_SRC_FULL ? sm[nsub]->block_len : r->win_src == HD_SRC_CHUNK ? f.body_len + 3 : f.body_len;
                rc = submit(&R, nsub, sm[nsub], r->win_api, len, &id[nsub]);
                if (rc) {
                    out = HD_OUT_SUBMIT;
                    break;                      /* nsub = the number that were submitted */
                }
            }
            /* wait for every one that was submitted, also after an error: their buffers stay the A53's until they finish */
            for (v = 0; v < nsub; v++) {
                int w;

                st = 0;
                w = ops->wait(ops->ctx, id[v], &st, &res, HD_WAIT_MS);
                if (w == HD_ETIMEDOUT) {
                    r->state = HD_ST_TIMEOUT;
                    r->leaked = 1;
                    r->fail_iter = done + v;
                    r->fail_out = HD_OUT_TIMEOUT;
                    return;
                }
                if (w && out == HD_OUT_MATCH)
                    out = HD_OUT_WAIT;
                else if (st && out == HD_OUT_MATCH)
                    out = HD_OUT_STATUS;
            }
            t2 = ops->now_ns(ops->ctx);
            for (q = 0; q < HD_Q && out == HD_OUT_MATCH; q++)
                out = verify(&R, q, sm[q]);
            if (out != HD_OUT_MATCH) {
                r->state = HD_ST_LOOP_FAIL;
                r->fail_iter = done;
                r->fail_out = out;
                return;
            }
            total_ns += t2 - t1;
            for (q = 0; q < HD_Q; q++)
                bytes += sm[q]->dec_len;
            r->q_iters = done + HD_Q;
            if (over_budget(&R)) {
                r->state = HD_ST_BUDGET;
                break;
            }
        }
        r->mibps_q = mibps(bytes, total_ns);
    }
}
