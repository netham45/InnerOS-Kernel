/*
 * gpu_proto.h - what fixtures/vtest_peer.c (a FreeBSD-side fake vtest-4 server), fixtures/vtest_client.c (the same protocol spoken natively, the control)
 * and fixtures/gpu_probe.c (the Linux guest, through the virtio-gpu DRM uAPI) agree on.  Header only, portable (static inline), no libc beyond <stdint.h>.
 *
 * TEST COMMANDS.  The peer never decodes Venus: the command bytes of a vtest SUBMIT_CMD2 (a guest EXECBUFFER) are opaque.  A submit whose first dword is GP_MAGIC
 * is a SCRIPT command for the peer's fence engine instead (guest fixtures send the bytes through the real driver, so the whole path is exercised):
 *     dword 0  GP_MAGIC        dword 1  op        dword 2  a        dword 3  b       (further dwords ignored, any size >= 16 bytes)
 *   GP_OP_HOLD      the sync points of THIS submit (and, in order, of later submits of the same ring) are not signalled until a GP_OP_RELEASE arrives on the connection
 *   GP_OP_DELAY     a = milliseconds: this submit's sync points are signalled that long after it arrived (rings still complete in submit order)
 *   GP_OP_RELEASE   every held submit of the connection becomes eligible (this submit's own sync points signal as usual)
 *   GP_OP_BLOBCHECK a/b = blob_id lo/hi: when the submit EXECUTES (reaches the head of its ring and is due, just before its sync points are signalled) the peer verifies
 *                   pattern B in its own mapping of that blob and then overwrites the blob with pattern C (pattern D when pattern B was not what it saw), proving
 *                   sharing in both directions without a copy
 *   GP_OP_DIE_RECV  the peer kills itself (SIGKILL) the moment it receives this submit: "peer died with a submit in flight"
 *   GP_OP_DIE_EXEC  the peer kills itself when this submit would execute (after earlier fences of its ring completed)
 *   GP_OP_MARK      no effect (shows in the peer log: a = tag)
 *
 * BLOB PATTERNS.  The peer fills a new blob with pattern A before it replies; the guest checks A, writes B, asks for BLOBCHECK and then sees C.  Only the covered
 * bytes are touched (all of the first 64 KiB, 16 bytes at the start of every page, the last 16 bytes) so a 64 MiB blob is cheap but every page is exercised.
 */
#ifndef GPU_PROTO_H
#define GPU_PROTO_H

#include <stdint.h>

#define GP_MAGIC        0x54534550u      /* "PEST" little endian */
#define GP_OP_HOLD      1u
#define GP_OP_DELAY     2u
#define GP_OP_RELEASE   3u
#define GP_OP_BLOBCHECK 4u
#define GP_OP_DIE_RECV  5u
#define GP_OP_DIE_EXEC  6u
#define GP_OP_MARK      7u

#define GP_CAPSET_ID    4u               /* Venus */
#define GP_CAPSET_BUILTIN_LEN 160u
#define GP_PAT_A 0u
#define GP_PAT_B 1u
#define GP_PAT_C 2u
#define GP_PAT_D 3u

static inline uint8_t gp_capset_byte(uint32_t i)
{
    return (uint8_t)(0x56u + i * 5u + (i >> 3) * 11u);
}

static inline uint8_t gp_pat(uint32_t kind, uint64_t blob_id, uint64_t i)
{
    static const uint8_t mask[4] = { 0x00, 0xa5, 0xff, 0x0f };

    return (uint8_t)((uint8_t)(blob_id * 7u + i * 13u + 1u) ^ mask[kind & 3u]);
}

static inline int gp_covered(uint64_t i, uint64_t size)
{
    return i < 65536u || (i & 4095u) < 16u || i + 16u >= size;
}

/* Next covered offset >= n (or `size` when there is none).  Iterate with GP_FOR_COVERED. */
static inline uint64_t gp_next(uint64_t n, uint64_t size)
{
    uint64_t p, t;

    if (n >= size)
        return size;
    if (gp_covered(n, size))
        return n;
    p = (n | 4095u) + 1u;                /* the start of the next page */
    t = size - 16u;                      /* the first byte of the final covered run (n < t here) */
    return p < t ? p : t;
}

#define GP_FOR_COVERED(i, size) for ((i) = gp_next(0, (size)); (i) < (size); (i) = gp_next((i) + 1u, (size)))

static inline void gp_fill(uint8_t *m, uint64_t size, uint32_t kind, uint64_t blob_id)
{
    uint64_t i;

    GP_FOR_COVERED(i, size)
        m[i] = gp_pat(kind, blob_id, i);
}

/* Number of covered bytes that differ from pattern `kind`; *first = first bad offset (untouched when none). */
static inline uint64_t gp_verify(const volatile uint8_t *m, uint64_t size, uint32_t kind, uint64_t blob_id, uint64_t *first)
{
    uint64_t i, bad = 0;

    GP_FOR_COVERED(i, size)
        if (m[i] != gp_pat(kind, blob_id, i)) {
            if (bad == 0 && first != 0)
                *first = i;
            bad++;
        }
    return bad;
}

static inline uint64_t gp_fnv(const void *p, uint64_t n)
{
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull, i;

    for (i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

#endif
