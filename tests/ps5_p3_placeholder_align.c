/*
 * ps5_p3_placeholder_align.c - host reproducer of audit finding F2 (docs/ps5_p3/endpoint_readiness.md): the exec placeholder entry that
 * core/proc/proc_start.c:108 inserts into every endpoint vmspace has bounds that are not multiples of the Sony pmap's 16 KiB group, and the kernel's own
 * vmspace teardown hands exactly those bounds to pmap_remove, whose leaf loop only stops on cursor == end.
 *
 * Evidence (all raw image offsets of kernel_1060.bin; own disassembly with build/ps5core-work/kdis.py, 2026-11-20):
 *   proc_start.c:92,108   end = min(LKL_VEC_TASK_SIZE 0x7ffffffff000, sv_maxuser 0x800000000000); vm_map_insert(map, NULL, 0, 0x1000, end, NONE, NONE, 0)
 *   vmspace_free 0x313180 (last reference): vm_map_remove(vm, [vm+0x20], [vm+0x28]) at 0x3131bf = 0x31d7f0 -> vm_map_delete engine 0x3162d0
 *   vm_map_delete, object-less entry path: 0x316550 -> 0x3166c0 -> 0x316745-0x316754: pmap_remove(map->pmap [map+0x1d8], [rbp-0x60], [rbp-0x58]) with the
 *       ENTRY's start/end loaded at 0x3169cc-0x3169d8 from [entry+0x20]/[entry+0x28]  (0x8f33e0 is `jmp pmap_remove`)
 *   pmap_remove 0x8e47e0: walks PML4/PDP/PD, skipping empty levels (0x8e4a70-0x8e4bb0, `jae` loop exit at 0x8e4a97), and for a present PDE sets
 *       rbx = min(next 2 MiB boundary, eva) (0x8e4c2d-0x8e4c38) and loops 4 PTEs per 16 KiB group: `add r13, 0x4000; cmp rbx, r13; je done` (0x8e4c70-0x8e4c81)
 *       - NO `jae`, NO `jb`: a cursor that steps over rbx keeps going through the page-table page and the memory behind it (docs/PS5_RESEARCH_ANSWERS.md 2).
 *   Sony's pmap_remove DOES free emptied page-table pages (leaf 0x8e5910 tail 0x8e5b3e-0x8e5bb6: `dec [ptpage+0x28]`, on zero 0x8f4600 = unwire/free onto the
 *       caller's list, released by the loop at 0x8e4e10-0x8e4e5c), so after the projector's aligned pmap_remove(0, 2^47) in mm_release (mm_proj_target.inc
 *       granule_remove_all) the hierarchy is normally empty and the later unaligned call skips every level (0x8e4a70-0x8e4bb0).  The overrun therefore needs a
 *       page-table page that is still present at the final vmspace_free: an unbalanced page-table wire count, a vmspace destroyed without mm_release having run
 *       (a failed start after the first MAP), or a future caller of vm_map_remove.  Severity: latent, catastrophic when triggered (docs/ps5_p3/endpoint_readiness.md F2).
 *
 * This test models only that leaf loop (the arithmetic above), reads the placeholder bounds out of proc_start.c, and prints which chunks overrun.
 *
 *   default            exits 0 when the bug is PRESENT (the documented state), 1 when the bounds are already 16 KiB aligned, 2 when the source changed shape
 *   --expect-fixed     exits 0 only when both bounds are 16 KiB aligned (every chunk terminates)
 *
 * Build and run (repository root):
 *   nice -n 19 gcc -O1 -std=gnu11 -Wall -Wextra -Werror tests/ps5_p3_placeholder_align.c -o build/ps5core-p3/placeholder_align && build/ps5core-p3/placeholder_align
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GROUP   ((uint64_t)0x4000)
#define CHUNK   ((uint64_t)0x200000)                 /* one page-table page = 2 MiB */
#define SV_MAXUSER ((uint64_t)0x800000000000)        /* sysentvec +0x70 of the stock vectors (data raw 0x1a7a850+0x70 etc., console ledger kabi.offset.sysentvec.sv_maxuser good) */

/* the leaf loop 0x8e4c70-0x8e4c81: returns the number of 16 KiB steps until cursor == end, or -1 if it would run on (overrun) */
static long leaf_steps(uint64_t cursor, uint64_t end)
{
    long n = 0;

    if (cursor == end)
        return 0;
    for (;;) {
        cursor += GROUP;
        n++;
        if (cursor == end)
            return n;
        if (n > (long)(2 * CHUNK / GROUP) + 8)      /* a PT page holds 128 groups: anything beyond leaves the page */
            return -1;
    }
}

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *b;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    if (b)
        b[n] = 0;
    fclose(f);
    return b;
}

static int hex_after(const char *text, const char *key, uint64_t *out)
{
    const char *p = strstr(text, key);

    if (!p)
        return 0;
    p += strlen(key);
    *out = strtoull(p, NULL, 16);
    return 1;
}

int main(int argc, char **argv)
{
    int expect_fixed = argc > 1 && strcmp(argv[1], "--expect-fixed") == 0;
    char *start = slurp("core/proc/proc_start.c"), *vec = slurp("core/vec/lkl_vec.h");
    uint64_t task_size = 0, sva, eva, first_chunk_end, last_base;
    long first, last;
    int end_is_min_form, aligned, bug;

    if (!start || !vec) {
        printf("run from the repository root\n");
        return 2;
    }
    if (!hex_after(vec, "#define LKL_VEC_TASK_SIZE      0x", &task_size)) {
        printf("LKL_VEC_TASK_SIZE not found in core/vec/lkl_vec.h\n");
        return 2;
    }
    /* proc_start.c, two shapes:
     *   audited (unfixed): `u64 end = LKL_VEC_TASK_SIZE < maxuser ? LKL_VEC_TASK_SIZE : maxuser;` and `vm_map_insert(map, NULL, 0, 0x1000, end, ...`
     *   suggested fix:     `start = LKL_TARGET_PMAP_GRANULE`, `end` = TASK_SIZE rounded up to the granule and clamped to maxuser (evaluated here for the PS5 granule 0x4000) */
    end_is_min_form = strstr(start, "u64 end = LKL_VEC_TASK_SIZE < maxuser ? LKL_VEC_TASK_SIZE : maxuser;") != NULL;
    if (end_is_min_form) {
        const char *call = strstr(start, "VI->vm_map_insert(map, NULL, 0, ");

        if (!call) {
            printf("proc_start.c no longer has the audited shape: review by hand\n");
            return expect_fixed ? 1 : 2;
        }
        sva = strtoull(call + strlen("VI->vm_map_insert(map, NULL, 0, "), NULL, 16);
        eva = task_size < SV_MAXUSER ? task_size : SV_MAXUSER;
    } else if (strstr(start, "LKL_TARGET_PMAP_GRANULE - 1) & ~((u64)LKL_TARGET_PMAP_GRANULE - 1)") && strstr(start, "VI->vm_map_insert(map, NULL, 0, ph_start, end,")) {
        const uint64_t gran = 0x4000;                                   /* LKL_TARGET_PMAP_GRANULE of the PS5 */

        sva = gran;
        eva = (task_size + gran - 1) & ~(gran - 1);
        if (eva > SV_MAXUSER)
            eva = SV_MAXUSER & ~(gran - 1);
    } else {
        printf("proc_start.c has neither the audited nor the suggested shape: review by hand\n");
        return expect_fixed ? 1 : 2;
    }
    printf("placeholder entry [%#" PRIx64 ", %#" PRIx64 ")  start %% 16K = %#" PRIx64 "  end %% 16K = %#" PRIx64 "\n", sva, eva, sva & (GROUP - 1), eva & (GROUP - 1));

    /* teardown's pmap_remove(sva, eva): the first chunk starts at sva (cursor sva, end min(next 2 MiB boundary, eva)); interior chunks are 2 MiB aligned (128 steps);
     * the last chunk runs from its 2 MiB base to eva */
    first_chunk_end = (sva & ~(CHUNK - 1)) + CHUNK;
    if (first_chunk_end > eva)
        first_chunk_end = eva;
    first = leaf_steps(sva, first_chunk_end);
    last_base = (eva - 1) & ~(CHUNK - 1);                  /* the 2 MiB chunk that contains the last byte below eva */
    if (last_base < sva)
        last_base = sva;
    last = leaf_steps(last_base, eva);
    printf("first chunk [%#" PRIx64 ", %#" PRIx64 "): %s\n", sva, first_chunk_end, first < 0 ? "OVERRUN (cursor never equals the end)" : "terminates");
    printf("last  chunk [%#" PRIx64 ", %#" PRIx64 "): %s  (the Linux stack lives here: its page-table page exists while the mm is mapped)\n", last_base, eva,
           last < 0 ? "OVERRUN (cursor never equals the end)" : "terminates");

    aligned = (sva & (GROUP - 1)) == 0 && (eva & (GROUP - 1)) == 0;
    bug = last < 0;
    if (!expect_fixed) {
        if (bug && !aligned) {
            printf("BUG CONFIRMED (F2): the placeholder's end is not a multiple of 16 KiB; the kernel's final vmspace_free -> vm_map_remove -> pmap_remove(%#" PRIx64 ", %#" PRIx64
                   ") overruns the first/last page-table page whenever one is still present at teardown.\n", sva, eva);
            return 0;
        }
        printf("not reproduced: the bounds are already aligned\n");
        return 1;
    }
    if (aligned && first >= 0 && last >= 0) {
        printf("FIXED: both bounds are 16 KiB aligned, every chunk terminates\n");
        return 0;
    }
    printf("FIX MISSING\n");
    return 1;
}
