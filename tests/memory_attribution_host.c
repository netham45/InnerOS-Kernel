/* Synthetic vmmap regression: split entries at authoritative source ranges. */
#include "memory_attribution.h"

#include <inttypes.h>
#include <stdio.h>

struct vmmap_entry {
    uint64_t start, end;
    int protection;
    bool native_image_vnode;
};

static bool
budget_test(void)
{
    static const struct native_memory_range ranges[] = {
        { 0x2000, 0x3000, NATIVE_MEMORY_ISLAND_RW_ALIAS },
        { 0x4000, 0x5000, NATIVE_MEMORY_HEAP_REGION },
        { 0x5000, 0x6000, NATIVE_MEMORY_DISPATCH_TABLE },
        { 0x6000, 0x7000, NATIVE_MEMORY_ISLAND_LINK_SLOTS },
        { 0x8000, 0x9000, NATIVE_MEMORY_SHARED_CONTROL },
        { 0xc000, 0xd000, NATIVE_MEMORY_PROT_NONE_RESERVE },
        { 0x13000, 0x14000, NATIVE_MEMORY_GUEST_RAM }
    };
    static const struct {
        uint64_t start, end;
        bool anonymous, cow;
        int references;
    } entries[] = {
        { 0x2800, 0x3800, true, false, 1 }, /* shared alias + private */
        { 0x4000, 0x5000, true, false, 3 }, /* attributed private */
        { 0x5000, 0x6000, true, false, 3 }, /* private dispatch table */
        { 0x6000, 0x7000, true, false, 3 }, /* private link slots */
        { 0x8000, 0x9000, true, false, 1 }, /* shared control */
        { 0xc000, 0xd000, true, false, 2 }, /* private PROT_NONE */
        { 0xe000, 0xf000, true, false, 3 }, /* ambiguous shared */
        { 0xf000, 0x10000, true, true, 3 }, /* private COW hint */
        { 0x11000, 0x12000, false, false, 1 }, /* file-backed */
        { 0x12000, 0x13000, true, false, 0 }, /* untouched anon */
        { 0x13000, 0x14000, true, false, 1 } /* shared RAM view */
    };
    uint64_t private_anon = 0, unclassified_anon = 0;
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        uint64_t sources[NATIVE_MEMORY_SOURCE_COUNT] = {0};
        native_memory_attribute(entries[i].start, entries[i].end,
            PROT_READ | PROT_WRITE, false, 0, 0, ranges,
            sizeof(ranges) / sizeof(ranges[0]), sources);
        native_memory_budget_anon(entries[i].end - entries[i].start,
            entries[i].anonymous, entries[i].cow, entries[i].references,
            sources, &private_anon, &unclassified_anon);
    }
    if (private_anon != 0x6800 || unclassified_anon != 0x1000) {
        fprintf(stderr, "private_anon=%" PRIu64
            " unclassified_anon=%" PRIu64 "\n",
            private_anon, unclassified_anon);
        return false;
    }
    return true;
}

int
main(void)
{
    /* Acceptance F's first supervisor entry spans the entire physical RAM
     * view even when no guest worker has registered yet. */
    const uint64_t ram_start = UINT64_C(1342177280);
    const uint64_t ram_end = UINT64_C(3489660928);
    const struct native_memory_range ram = {
        ram_start, ram_end, NATIVE_MEMORY_GUEST_RAM
    };
    uint64_t early_sources[NATIVE_MEMORY_SOURCE_COUNT] = {0};
    native_memory_attribute(ram_start, ram_end, PROT_READ | PROT_WRITE,
        false, 0, 0, &ram, 1, early_sources);
    if (early_sources[NATIVE_MEMORY_GUEST_RAM] != UINT64_C(2147483648) ||
        early_sources[NATIVE_MEMORY_UNKNOWN] != 0)
        return 1;

    static const struct native_memory_range known[] = {
        { 0x1000, 0x2000, NATIVE_MEMORY_ISLAND_RX },
        { 0x2000, 0x3000, NATIVE_MEMORY_ISLAND_RW_ALIAS },
        { 0x3000, 0x3800, NATIVE_MEMORY_ISLAND_LINK_SLOTS },
        { 0x4000, 0x5000, NATIVE_MEMORY_HEAP_REGION },
        { 0x5000, 0x6000, NATIVE_MEMORY_DISPATCH_RELOCATION },
        { 0x6000, 0x7000, NATIVE_MEMORY_DISPATCH_TABLE },
        { 0x8000, 0x9000, NATIVE_MEMORY_CONTROL_SLOT_STACKS },
        { 0xb000, 0xc000, NATIVE_MEMORY_GUEST_PROJECTION },
        { 0xd000, 0xe000, NATIVE_MEMORY_JIT_OBJECT },
        { 0x11000, 0x12000, NATIVE_MEMORY_GUEST_RAM },
        { 0x12000, 0x13000, NATIVE_MEMORY_HEAP_REGION }, /* not mapped */
        { 0x13000, 0x15000, NATIVE_MEMORY_CRASH_DUMP } /* half mapped */
    };
    static const struct vmmap_entry vmmap[] = {
        { 0x0800, 0x1000, PROT_READ | PROT_EXEC, false }, /* unknown */
        { 0x1000, 0x1400, PROT_READ | PROT_WRITE, false }, /* island stack */
        { 0x1400, 0x1800, PROT_READ | PROT_EXEC, false }, /* island RX */
        { 0x1800, 0x2000, PROT_NONE, false }, /* island hole */
        { 0x2000, 0x2800, PROT_READ | PROT_WRITE, false }, /* RW alias */
        { 0x2800, 0x3800, PROT_READ | PROT_WRITE, false }, /* alias + unknown */
        { 0x4000, 0x6000, PROT_READ | PROT_WRITE, false }, /* heap + JIT table */
        { 0x6000, 0x7000, PROT_READ | PROT_WRITE, false }, /* private table */
        { 0x7000, 0x7800, PROT_NONE, false }, /* image reserve */
        { 0x7800, 0x8000, PROT_READ | PROT_WRITE, false }, /* image */
        { 0x8000, 0xb000, PROT_READ | PROT_WRITE, false }, /* slot + image */
        { 0xb000, 0xc000, PROT_READ | PROT_WRITE, false }, /* guest backing */
        { 0xc000, 0xd000, PROT_NONE, false }, /* reserve */
        { 0xd000, 0xe000, PROT_READ | PROT_WRITE, false }, /* JIT object */
        { 0xe000, 0xf000, PROT_READ, true }, /* native library vnode */
        { 0x11000, 0x12000, PROT_READ | PROT_WRITE, false }, /* supervisor RAM */
        { 0x13000, 0x14000, PROT_READ | PROT_WRITE, false } /* dump workspace */
    };
    static const uint64_t expected[NATIVE_MEMORY_SOURCE_COUNT] = {
        [NATIVE_MEMORY_ISLAND_RX] = 0x400,
        [NATIVE_MEMORY_ISLAND_RW_ALIAS] = 0x1000,
        [NATIVE_MEMORY_ISLAND_LINK_SLOTS] = 0x800,
        [NATIVE_MEMORY_HEAP_REGION] = 0x1000,
        [NATIVE_MEMORY_DISPATCH_RELOCATION] = 0x1000,
        [NATIVE_MEMORY_DISPATCH_TABLE] = 0x1000,
        [NATIVE_MEMORY_CONTROL_SLOT_STACKS] = 0x1400,
        [NATIVE_MEMORY_INHERITED_IMAGE] = 0x3800,
        [NATIVE_MEMORY_PROT_NONE_RESERVE] = 0x2000,
        [NATIVE_MEMORY_GUEST_PROJECTION] = 0x1000,
        [NATIVE_MEMORY_GUEST_RAM] = 0x1000,
        [NATIVE_MEMORY_JIT_OBJECT] = 0x1000,
        [NATIVE_MEMORY_CRASH_DUMP] = 0x1000,
        [NATIVE_MEMORY_UNKNOWN] = 0x800
    };
    uint64_t totals[NATIVE_MEMORY_SOURCE_COUNT] = {0};
    uint64_t census_bytes = 0, attributed_bytes = 0;

    for (size_t index = 0; index < sizeof(vmmap) / sizeof(vmmap[0]);
        ++index) {
        const struct vmmap_entry *entry = &vmmap[index];
        uint64_t per_entry[NATIVE_MEMORY_SOURCE_COUNT] = {0};
        uint64_t entry_sum = 0;

        native_memory_attribute(entry->start, entry->end,
            entry->protection, entry->native_image_vnode, 0x7000, 0xb000,
            known, sizeof(known) / sizeof(known[0]), per_entry);
        for (size_t source = 0; source < NATIVE_MEMORY_SOURCE_COUNT;
            ++source) {
            entry_sum += per_entry[source];
            totals[source] += per_entry[source];
        }
        if (entry_sum != entry->end - entry->start) {
            fprintf(stderr, "vmmap[%zu]: attributed=%" PRIu64
                " census=%" PRIu64 "\n", index, entry_sum,
                entry->end - entry->start);
            return 1;
        }
        census_bytes += entry->end - entry->start;
    }
    for (size_t source = 0; source < NATIVE_MEMORY_SOURCE_COUNT; ++source) {
        attributed_bytes += totals[source];
        if (totals[source] != expected[source]) {
            fprintf(stderr, "%s: actual=%" PRIu64 " expected=%" PRIu64
                "\n", native_memory_source_name(
                    (enum native_memory_source)source), totals[source],
                expected[source]);
            return 1;
        }
    }
    if (attributed_bytes != census_bytes) {
        fprintf(stderr, "attributed=%" PRIu64 " census=%" PRIu64 "\n",
            attributed_bytes, census_bytes);
        return 1;
    }
    if (!budget_test())
        return 1;
    printf("vmmap attribution: %zu entries, %" PRIu64 " bytes\n",
        sizeof(vmmap) / sizeof(vmmap[0]), census_bytes);
    return 0;
}
