/* Differential test + microbenchmark of mapping_registry_apply on overlapping
 * or unordered batches (host/freebsd/mapping_registry.h) against the
 * sequential flat-registry path it replaces (worker.c runtime_registry +
 * runtime_commit: per operation, slice the whole flat registry, place the
 * replacement, compact, rebuild every chunk). */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "mapping_registry.h"

static uint64_t rng = 88172645463325252ULL;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

#define SRC UINT64_MAX
#define WSRC (UINT64_MAX - 1)
#define SLOT 0x4000ULL

static int order(const void *a, const void *b)
{
    const struct runner_mapping *l = a, *r = b;
    return (l->start > r->start) - (l->start < r->start);
}

/* runtime_registry() of worker.c on a flat array (external_user compaction). */
static struct runner_mapping *ref_registry(const struct runner_mapping *in, uint32_t in_count,
    uint64_t start, uint64_t length, const struct runner_mapping *replacement, bool protect,
    unsigned permissions, uint32_t *count)
{
    struct runner_mapping *maps = malloc((in_count + 3) * sizeof(*maps));
    uint64_t end = start + length;
    *count = 0;
    for (uint32_t i = 0; i < in_count; i++) {
        struct runner_mapping m = in[i];
        uint64_t mend = m.start + m.length;
        if (mend <= start || m.start >= end) { maps[(*count)++] = m; continue; }
        if (m.start < start) maps[(*count)++] = runner_projection_registry_slice(m, m.start, start);
        if (protect) {
            struct runner_mapping middle = runner_projection_registry_slice(m,
                m.start > start ? m.start : start, mend < end ? mend : end);
            middle.permissions = permissions;
            maps[(*count)++] = middle;
        }
        if (mend > end) maps[(*count)++] = runner_projection_registry_slice(m, end, mend);
    }
    bool ordered = true;
    for (uint32_t i = 1; i < *count; i++) if (maps[i].start < maps[i - 1].start) { ordered = false; break; }
    if (ordered) {
        if (replacement != NULL) {
            uint32_t low = 0, high = *count;
            while (low < high) { uint32_t mid = low + (high - low) / 2;
                if (maps[mid].start <= replacement->start) low = mid + 1; else high = mid; }
            memmove(&maps[low + 1], &maps[low], (size_t)(*count - low) * sizeof(*maps));
            maps[low] = *replacement; (*count)++;
        }
    } else {
        if (replacement != NULL) maps[(*count)++] = *replacement;
        qsort(maps, *count, sizeof(*maps), order);
    }
    uint32_t compacted = 0;
    for (uint32_t index = 0, original = *count; index < original; ++index)
        runner_projection_registry_append(maps, &compacted, maps[index]);
    *count = compacted;
    return maps;
}

static struct mapping_registry *ref_apply(struct mapping_registry *dir,
    const struct guest_projection *ops, size_t count, uint64_t generation)
{
    uint32_t n = dir ? dir->total : 0;
    struct runner_mapping *flat = malloc((n + 1) * sizeof(*flat));
    for (uint32_t i = 0; i < n; ++i) flat[i] = *mapping_registry_at(dir, i);
    for (size_t i = 0; i < count; ++i) {
        const struct guest_projection *op = &ops[i];
        struct runner_mapping rep, *rp = NULL;
        uint32_t c;
        if (op->kind == GUEST_PROJECT_PARK) continue;
        if (op->kind == GUEST_PROJECT_MAP) {
            rep = (struct runner_mapping){ .start = op->address, .length = op->length,
                .permissions = op->permissions, .kind = RUNNER_MAPPING_PRIVATE,
                .source_id = (op->flags & GUEST_PROJECTION_FILE_WORLD_READABLE) ? WSRC : SRC,
                .file_offset = op->physical_offset, .file_bytes = op->length, .load_bias = generation };
            rp = &rep;
        }
        struct runner_mapping *out = ref_registry(flat, n, op->address, op->length, rp,
            op->kind == GUEST_PROJECT_PROTECT, op->permissions, &c);
        free(flat); flat = out; n = c;
    }
    struct mapping_registry *r = mapping_registry_from_flat(flat, n);
    free(flat);
    return r;
}

static int same(const struct mapping_registry *a, const struct mapping_registry *b)
{
    if (a->total != b->total) return 0;
    for (uint32_t i = 0; i < a->total; ++i)
        if (memcmp(mapping_registry_at(a, i), mapping_registry_at(b, i), sizeof(struct runner_mapping))) return 0;
    return 1;
}

static struct mapping_registry *random_registry(uint32_t target)
{
    struct runner_mapping *m = malloc((target + 1) * sizeof(*m));
    uint32_t n = 0; uint64_t addr = 0x400000;
    for (uint32_t i = 0; i < target; ++i) {
        addr += (rnd() % 3 == 0 ? 0 : rnd() % 4) * SLOT;
        struct runner_mapping x = { .start = addr, .length = (1 + rnd() % 5) * SLOT,
            .permissions = rnd() % 8, .kind = RUNNER_MAPPING_PRIVATE,
            .source_id = rnd() % 3 == 0 ? 0 : (rnd() % 2 ? SRC : WSRC),
            .file_offset = (rnd() % 64) * SLOT, .load_bias = rnd() % 5 };
        x.file_bytes = x.source_id ? x.length : 0;
        if (rnd() % 7 == 0) x.kind = RUNNER_MAPPING_SHARED;
        addr += x.length;
        runner_projection_registry_append(m, &n, x);
    }
    struct mapping_registry *r = mapping_registry_from_flat(m, n);
    free(m);
    return r;
}

int main(void)
{
    long unordered = 0, rounds = 3000;
    for (long round = 0; round < rounds; ++round) {
        uint32_t target = round % 7 == 0 ? 600 : 1 + rnd() % 200;
        struct mapping_registry *dir = random_registry(target);
        uint64_t span = (uint64_t)target * 6 * SLOT / 2 + 8 * SLOT;
        size_t count = 1 + rnd() % 6;
        struct guest_projection ops[8];
        uint64_t cursor = 0x400000 + (rnd() % (span / SLOT + 1)) * SLOT;
        for (size_t i = 0; i < count; ++i) {
            uint32_t kind = 1 + rnd() % 3;
            uint64_t address = rnd() % 3 == 0 ? 0x400000 + (rnd() % (span / SLOT + 1)) * SLOT
                : (rnd() % 2 ? cursor : cursor - (cursor > 0x400000 + SLOT ? SLOT : 0));
            uint64_t length = (1 + rnd() % 5) * SLOT;
            ops[i] = (struct guest_projection){ kind, rnd() % 8,
                (rnd() % 4 == 0) ? GUEST_PROJECTION_FILE_WORLD_READABLE : 0, 0,
                address, length, (rnd() % 64) * SLOT };
            cursor = address + (rnd() % 2 ? length : 0);
        }
        if (round % 5 == 0) { /* sorted disjoint: the existing single-pass path */
            uint64_t a = 0x400000 + (rnd() % (span / SLOT + 1)) * SLOT;
            for (size_t i = 0; i < count; ++i) { ops[i].address = a; a += ops[i].length + (rnd() % 3) * SLOT; }
        }
        for (size_t i = 1; i < count; ++i)
            if (ops[i].address < ops[i - 1].address || ops[i].address - ops[i - 1].address < ops[i - 1].length) { unordered++; break; }
        struct mapping_registry *want = ref_apply(dir, ops, count, 7);
        struct mapping_registry *got = NULL;
        uint64_t window = 0;
        int status = mapping_registry_apply(dir, ops, count, 7, SRC, WSRC, true, &got, &window);
        if (status != 0 || !same(want, got)) {
            printf("MISMATCH round %ld status %d target %u ops %zu want %u got %u\n", round, status, target, count,
                want->total, got ? got->total : 0);
            for (size_t i = 0; i < count; ++i)
                printf("  op kind %u addr %#" PRIx64 " len %#" PRIx64 " prot %u\n", ops[i].kind, ops[i].address, ops[i].length, ops[i].permissions);
            return 1;
        }
        /* install it as the commit would: retire the old directory, then free */
        mapping_registry_retire(dir, got);
        mapping_registry_free(got);
        mapping_registry_free(want);
    }
    printf("OK %ld rounds identical (%ld unordered/overlapping batches)\n", rounds, unordered);

    /* microbenchmark: 1100-mapping registry, COW break = UNMAP + MAP of one slot */
    struct mapping_registry *dir = random_registry(1100);
    struct guest_projection ops[2];
    uint64_t base = dir->total ? mapping_registry_at(dir, dir->total / 2)->start : 0x400000;
    ops[0] = (struct guest_projection){ GUEST_PROJECT_UNMAP, 0, 0, 0, base, SLOT, 0 };
    ops[1] = (struct guest_projection){ GUEST_PROJECT_MAP, 3, 0, 0, base, SLOT, 0x1000000 };
    enum { ITER = 20000 };
    double t0 = now();
    for (int i = 0; i < ITER; ++i) { struct mapping_registry *n = ref_apply(dir, ops, 2, 7); mapping_registry_free(n); }
    double t1 = now();
    for (int i = 0; i < ITER; ++i) {
        struct mapping_registry *n = NULL; uint64_t w;
        mapping_registry_apply(dir, ops, 2, 7, SRC, WSRC, true, &n, &w);
        mapping_registry_discard(n);
    }
    double t2 = now();
    printf("COW-break batch on %u mappings: flat sequential %.2f us, windowed %.2f us per call\n", dir->total,
        (t1 - t0) / ITER * 1e6, (t2 - t1) / ITER * 1e6);
    mapping_registry_free(dir);
    return 0;
}
