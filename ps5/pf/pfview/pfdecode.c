/* pfview native helpers: packed pfb decode, clock stages, sort, identity map.
 * Compiled at runtime by native.py with `cc -O2 -shared -fPIC`.
 * Every routine has a pure-Python twin in native.py; tests/pfview_decode.py
 * holds the two (and pf_analyze.decode_packed) bit-identical. */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef __int128 i128;
typedef unsigned __int128 u128;

/* Chunk status codes. Any non-zero status means pf_analyze.decode_packed would
 * have raised ValueError for the same chunk. */
enum {
    PF_OK = 0, PF_E_B64 = 1, PF_E_COUNT = 2, PF_E_TRUNC = 3, PF_E_VARINT = 4,
    PF_E_RANGE = 5, PF_E_TRAIL = 6
};

static int8_t b64tab[256];
static int b64ready;

static void b64init(void)
{
    const char *al = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    memset(b64tab, -1, sizeof b64tab);
    for (int i = 0; i < 64; i++)
        b64tab[(uint8_t)al[i]] = (int8_t)i;
    b64ready = 1;
}

static __thread uint8_t *scratch;
static __thread size_t scratch_cap;

/* binascii.a2b_base64(strict_mode=True), which b64decode(validate=True) uses:
 * alphabet only; no leading '='; a '=' at a quad boundary is skipped; padding
 * that completes a quad must be the last data; no data after any '='; the
 * data characters must end on a quad boundary or in completed padding.
 * Returns the decoded size or -1. */
static int64_t b64decode(const uint8_t *s, size_t n, uint8_t *out)
{
    if (n && s[0] == '=')
        return -1;
    uint8_t *o = out;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        int a = b64tab[s[i]], b = b64tab[s[i + 1]], c = b64tab[s[i + 2]], d = b64tab[s[i + 3]];
        if ((a | b | c | d) < 0)
            break;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        *o++ = (uint8_t)(v >> 16);
        *o++ = (uint8_t)(v >> 8);
        *o++ = (uint8_t)v;
    }
    unsigned quad = 0, pads = 0, started = 0;
    uint32_t left = 0;
    for (; i < n; i++) {
        uint8_t ch = s[i];
        if (ch == '=') {
            started = 1;
            if (quad >= 2 && quad + ++pads >= 4)
                return i + 1 < n ? -1 : (int64_t)(o - out);
            continue;
        }
        int v = b64tab[ch];
        if (v < 0 || started)
            return -1;
        pads = 0;
        switch (quad) {
        case 0: left = (uint32_t)v; break;
        case 1: *o++ = (uint8_t)((left << 2) | ((uint32_t)v >> 4)); left = (uint32_t)v & 0xf; break;
        case 2: *o++ = (uint8_t)((left << 4) | ((uint32_t)v >> 2)); left = (uint32_t)v & 3; break;
        default: *o++ = (uint8_t)((left << 6) | (uint32_t)v); break;
        }
        quad = (quad + 1) & 3;
    }
    return quad ? -1 : (int64_t)(o - out);
}

/* ULEB128 exactly as pf_analyze.unpack_varint: max 10 bytes, value <= U64. */
static inline int rd(const uint8_t *d, size_t len, size_t *pos, uint64_t *out)
{
    size_t p = *pos;
    if (p >= len)
        return PF_E_TRUNC;
    uint64_t byte = d[p++];
    if (byte < 128) {
        *out = byte;
        *pos = p;
        return 0;
    }
    uint64_t v = byte & 0x7f;
    for (unsigned shift = 7; shift < 70; shift += 7) {
        if (p >= len)
            return PF_E_TRUNC;
        byte = d[p++];
        if (shift == 63) {
            if (byte > 1)
                return PF_E_VARINT; /* overflow or unterminated */
            v |= byte << 63;
            *out = v;
            *pos = p;
            return 0;
        }
        v |= (byte & 0x7f) << shift;
        if (byte < 128) {
            *out = v;
            *pos = p;
            return 0;
        }
    }
    return PF_E_VARINT;
}

/* meta: 5 u64 per chunk {payload offset, payload length, n, absolute, base}.
 * Rows of good chunks are written contiguously from row 0; a bad chunk leaves
 * no rows. status[i] per chunk. Returns total rows. */
int64_t pf_decode(const uint8_t *buf, const uint64_t *meta, size_t nchunks,
                  uint64_t *t, uint64_t *end, uint32_t *kind, uint32_t *tid,
                  uint64_t *a, uint64_t *b, uint64_t *c, int32_t *status)
{
    if (!b64ready)
        b64init();
    int64_t row = 0;
    for (size_t ci = 0; ci < nchunks; ci++) {
        const uint64_t *m = meta + ci * 5;
        size_t off = m[0], len = m[1];
        uint64_t n = m[2], absolute = m[3], last = m[4];
        status[ci] = PF_OK;
        size_t need = len / 4 * 3 + 3;
        if (need > scratch_cap) {
            size_t cap = need * 2;
            uint8_t *p = realloc(scratch, cap);
            if (!p) {
                status[ci] = PF_E_B64;
                continue;
            }
            scratch = p;
            scratch_cap = cap;
        }
        int64_t dl = b64decode(buf + off, len, scratch);
        if (dl < 0) {
            status[ci] = PF_E_B64;
            continue;
        }
        if (n == 0 || (uint64_t)dl < 7 * n) {
            status[ci] = PF_E_COUNT;
            continue;
        }
        const uint8_t *d = scratch;
        size_t pos = 0, dsz = (size_t)dl;
        int64_t r0 = row;
        int err = 0;
        for (uint64_t i = 0; i < n && !err; i++) {
            uint64_t v[7];
            for (int k = 0; k < 7; k++) {
                err = rd(d, dsz, &pos, &v[k]);
                if (err)
                    break;
            }
            if (err)
                break;
            u128 l = absolute ? (u128)v[0] : (u128)last + v[0];
            if (v[2] > 0xffffffffu || v[3] > 0xffffffffu ||
                l > UINT64_MAX || l + v[1] > UINT64_MAX) {
                err = PF_E_RANGE;
                break;
            }
            last = (uint64_t)l;
            t[row] = last;
            end[row] = last + v[1];
            kind[row] = (uint32_t)v[2];
            tid[row] = (uint32_t)v[3];
            a[row] = v[4];
            b[row] = v[5];
            c[row] = v[6];
            row++;
        }
        if (!err && pos != dsz)
            err = PF_E_TRAIL;
        if (err) {
            row = r0;
            status[ci] = err;
        }
    }
    return row;
}

/* ---- clock stages -------------------------------------------------------- */

typedef struct {
    const int64_t *src, *dst;
    int64_t m, num, den;
} pf_stage;

static inline int64_t floordiv128(i128 x, int64_t y)
{
    i128 q = x / y;
    if ((x % y != 0) && ((x < 0) != (y < 0)))
        q--;
    return (int64_t)q;
}

/* clock_transform.convert: bisect_right over sources, anchors[max(0, i-1)],
 * extrapolate at num/den outside the anchors, interpolate between them.
 * `hint` caches the last segment: record streams are nearly time ordered. */
static inline int64_t conv(const pf_stage *s, int64_t v, int64_t *hint)
{
    int64_t m = s->m, i = *hint;
    if (!(i > 0 && i < m && v >= s->src[i - 1] && v < s->src[i])) {
        int64_t lo = 0, hi = m;
        while (lo < hi) {
            int64_t mid = (lo + hi) >> 1;
            if (v < s->src[mid])
                hi = mid;
            else
                lo = mid + 1;
        }
        i = lo;
        *hint = i;
    }
    int64_t ai = i > 0 ? i - 1 : 0;
    int64_t a = s->src[ai], b = s->dst[ai];
    int64_t dv = v - a, mul, div;
    if (i == 0 || i == m) {
        mul = s->num;
        div = s->den;
    } else {
        mul = s->dst[i] - b;
        div = s->src[i] - a;
    }
    if (dv >= 0 && mul >= 0 && div > 0) {
        uint64_t p;
        if (!__builtin_mul_overflow((uint64_t)dv, (uint64_t)mul, &p))
            return b + (int64_t)(p / (uint64_t)div);
    }
    return b + floordiv128((i128)dv * mul, div);
}

/* In place: v[i] = chain(v[i]) through nst stages. Stage list must have m>0. */
void pf_convert(int64_t *v, size_t n, const pf_stage *st, int nst)
{
    for (int s = 0; s < nst; s++) {
        int64_t hint = -1;
        for (size_t i = 0; i < n; i++)
            v[i] = conv(&st[s], v[i], &hint);
    }
}

static int64_t chain1(const pf_stage *st, int nst, int64_t v)
{
    for (int s = 0; s < nst; s++) {
        int64_t hint = -1;
        v = conv(&st[s], v, &hint);
    }
    return v;
}

/* pf_analyze.normalize_record payload conversion, applied to *unconverted*
 * t (original times in t0[], converted starts in t[]).
 * flags[kind]: bit0/1/2 convert a/b/c unless 0 or U64; bit3 HCPU_TICKS. */
void pf_payload(const uint32_t *kind, const int64_t *t0, const int64_t *t,
                uint64_t *a, uint64_t *b, uint64_t *c, size_t n,
                const uint8_t *flags, size_t nflags, const pf_stage *st, int nst)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t k = kind[i];
        uint8_t f = k < nflags ? flags[k] : 0;
        if (!f)
            continue;
        if (f & 8) {
            uint64_t *w3[3] = {&a[i], &b[i], &c[i]};
            for (int j = 0; j < 3; j++) {
                uint64_t word = *w3[j];
                uint64_t lo = word & 0xffffffffu, hi = word >> 32;
                int64_t clo = lo ? chain1(st, nst, t0[i] + (int64_t)lo) - t[i] : 0;
                int64_t chi = hi ? chain1(st, nst, t0[i] + (int64_t)hi) - t[i] : 0;
                *w3[j] = ((uint64_t)clo & 0xffffffffu) | (((uint64_t)chi & 0xffffffffu) << 32);
            }
        }
        uint64_t *w3[3] = {&a[i], &b[i], &c[i]};
        for (int j = 0; j < 3; j++)
            if ((f & (1 << j)) && w3[j][0] != 0 && w3[j][0] != UINT64_MAX)
                w3[j][0] = (uint64_t)chain1(st, nst, (int64_t)w3[j][0]);
    }
}

/* ---- stable argsort by (t, end) ----------------------------------------- */

static inline int le(const int64_t *t, const int64_t *e, uint32_t x, uint32_t y)
{
    return t[x] < t[y] || (t[x] == t[y] && e[x] <= e[y]);
}

static void msort(const int64_t *t, const int64_t *e, uint32_t *idx, uint32_t *tmp, size_t n)
{
    if (n < 2)
        return;
    if (n <= 12) {
        for (size_t i = 1; i < n; i++) {
            uint32_t x = idx[i];
            size_t j = i;
            while (j > 0 && !le(t, e, idx[j - 1], x)) {
                idx[j] = idx[j - 1];
                j--;
            }
            idx[j] = x;
        }
        return;
    }
    size_t h = n / 2;
    msort(t, e, idx, tmp, h);
    msort(t, e, idx + h, tmp, n - h);
    if (le(t, e, idx[h - 1], idx[h]))
        return;
    memcpy(tmp, idx, h * sizeof *idx);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n)
        idx[k++] = le(t, e, tmp[i], idx[j]) ? tmp[i++] : idx[j++];
    while (i < h)
        idx[k++] = tmp[i++];
}

/* idx must be preset to 0..n-1; returns 1 if it was already sorted. */
int pf_argsort(const int64_t *t, const int64_t *e, size_t n, uint32_t *idx, uint32_t *tmp)
{
    size_t i = 1;
    for (; i < n; i++)
        if (!le(t, e, (uint32_t)(i - 1), (uint32_t)i))
            break;
    if (i >= n)
        return 1;
    msort(t, e, idx, tmp, n);
    return 0;
}

void pf_gather(const void *src, void *dst, const uint32_t *idx, size_t n, size_t width)
{
    switch (width) {
    case 1: for (size_t i = 0; i < n; i++) ((uint8_t *)dst)[i] = ((const uint8_t *)src)[idx[i]]; break;
    case 2: for (size_t i = 0; i < n; i++) ((uint16_t *)dst)[i] = ((const uint16_t *)src)[idx[i]]; break;
    case 4: for (size_t i = 0; i < n; i++) ((uint32_t *)dst)[i] = ((const uint32_t *)src)[idx[i]]; break;
    default: for (size_t i = 0; i < n; i++) ((uint64_t *)dst)[i] = ((const uint64_t *)src)[idx[i]]; break;
    }
}

/* ---- identity ------------------------------------------------------------ */

/* Per-kind tid space (kmode[kind]):
 *   0 guest TID   1 native BSD TID   2 guest TGID   3 not thread-attributable
 *   4 guest-or-BSD (WAKE_STUCK)
 * maps: sorted ascending keys with parallel tgid/comm/ident (ident 0 exact,
 * 1 inferred, 2 ambiguous). Unresolved: ident 4 (tid != 0) or 3 (tid == 0). */
typedef struct {
    const uint32_t *key, *tgid, *comm;
    const uint8_t *ident;
    int64_t n;
} pf_idmap;

static inline int64_t idfind(const pf_idmap *m, uint32_t k)
{
    int64_t lo = 0, hi = m->n;
    while (lo < hi) {
        int64_t mid = (lo + hi) >> 1;
        if (m->key[mid] < k)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < m->n && m->key[lo] == k ? lo : -1;
}

void pf_ident(const uint32_t *tid, const uint32_t *kind, size_t n,
              const uint8_t *kmode, size_t nkmode,
              const pf_idmap *gmap, const pf_idmap *bmap,
              uint32_t *tgid, uint32_t *comm, uint8_t *ident)
{
    int64_t lg = -1, lb = -1;
    uint32_t pg = 0, pb = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t k = kind[i], id = tid[i];
        uint8_t mode = k < nkmode ? kmode[k] : 0;
        tgid[i] = 0;
        comm[i] = 0;
        if (mode == 3) {
            ident[i] = 3;
            continue;
        }
        if (id == 0) {
            ident[i] = 3;
            continue;
        }
        int64_t g = -1, b = -1;
        if (mode == 0 || mode == 2 || mode == 4) {
            if (lg >= 0 && pg == id)
                g = lg;
            else {
                g = idfind(gmap, id);
                lg = g;
                pg = id;
            }
        }
        if (mode == 1 || mode == 4) {
            if (lb >= 0 && pb == id)
                b = lb;
            else {
                b = idfind(bmap, id);
                lb = b;
                pb = id;
            }
        }
        if (mode == 2) {
            tgid[i] = id;
            if (g >= 0)
                comm[i] = gmap->comm[g];
            ident[i] = 0;
        } else if (mode == 4 && g >= 0 && b >= 0) {
            tgid[i] = gmap->tgid[g];
            comm[i] = gmap->comm[g];
            ident[i] = 2;
        } else if (g >= 0) {
            tgid[i] = gmap->tgid[g];
            comm[i] = gmap->comm[g];
            ident[i] = gmap->ident[g];
        } else if (b >= 0) {
            tgid[i] = bmap->tgid[b];
            comm[i] = bmap->comm[b];
            ident[i] = bmap->ident[b];
        } else {
            ident[i] = 4;
        }
    }
}

/* ---- small column helpers ------------------------------------------------ */

/* Indices of rows whose kind has tab[kind] != 0; returns the count. */
size_t pf_select(const uint32_t *kind, size_t n, const uint8_t *tab, size_t ntab, uint32_t *out)
{
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (kind[i] < ntab && tab[kind[i]])
            out[k++] = (uint32_t)i;
    return k;
}

void pf_sub(const int64_t *x, const int64_t *y, int64_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++)
        out[i] = x[i] - y[i];
}

/* u32 -> u16 clamping at 0xffff (the store keeps kind.u16). Returns #clamped. */
size_t pf_kind16(const uint32_t *kind, uint16_t *out, size_t n)
{
    size_t clamped = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t k = kind[i];
        if (k > 0xffff) {
            k = 0xffff;
            clamped++;
        }
        out[i] = (uint16_t)k;
    }
    return clamped;
}
