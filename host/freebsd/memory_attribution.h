#ifndef FREEBSD_MEMORY_ATTRIBUTION_H
#define FREEBSD_MEMORY_ATTRIBUTION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/mman.h>

/* Source ranges are half-open, sorted by start, and disjoint. Uncovered bytes
 * remain explicit; neither vmmap's DEFAULT/SWAP type nor mapping size identifies
 * a backing object. */
enum native_memory_source {
    NATIVE_MEMORY_ISLAND_RX,
    NATIVE_MEMORY_ISLAND_RW_ALIAS,
    NATIVE_MEMORY_ISLAND_LINK_SLOTS,
    NATIVE_MEMORY_HEAP_REGION,
    NATIVE_MEMORY_DISPATCH_RELOCATION,
    NATIVE_MEMORY_DISPATCH_TABLE,
    NATIVE_MEMORY_CONTROL_SLOT_STACKS,
    NATIVE_MEMORY_SHARED_CONTROL,
    NATIVE_MEMORY_INHERITED_IMAGE,
    NATIVE_MEMORY_PROT_NONE_RESERVE,
    NATIVE_MEMORY_GUEST_PROJECTION,
    NATIVE_MEMORY_GUEST_RAM,
    NATIVE_MEMORY_JIT_OBJECT,
    NATIVE_MEMORY_CRASH_DUMP,
    NATIVE_MEMORY_UNKNOWN,
    NATIVE_MEMORY_SOURCE_COUNT
};

struct native_memory_range {
    uint64_t start, end;
    enum native_memory_source source;
};

static inline const char *
native_memory_source_name(enum native_memory_source source)
{
    static const char *const names[NATIVE_MEMORY_SOURCE_COUNT] = {
        "island_rx", "island_rw_alias", "island_link_slots",
        "heap_region", "dispatch_relocation", "dispatch_table",
        "control_slot_stacks", "shared_control",
        "inherited_image", "prot_none_reserve", "guest_projection",
        "guest_ram", "jit_object", "crash_dump", "unknown"
    };

    return names[source];
}


static inline void
native_memory_uncovered(uint64_t start, uint64_t end, bool prot_none,
    bool inherited_image, uint64_t image_start, uint64_t image_end,
    uint64_t totals[NATIVE_MEMORY_SOURCE_COUNT])
{
    enum native_memory_source fallback = NATIVE_MEMORY_UNKNOWN;

    if (end <= start)
        return;
    if (prot_none) {
        totals[NATIVE_MEMORY_PROT_NONE_RESERVE] += end - start;
        return;
    }
    if (inherited_image) {
        totals[NATIVE_MEMORY_INHERITED_IMAGE] += end - start;
        return;
    }
    if (image_end > image_start && start < image_end && end > image_start) {
        uint64_t first = start > image_start ? start : image_start;
        uint64_t last = end < image_end ? end : image_end;

        totals[fallback] += first - start + end - last;
        totals[NATIVE_MEMORY_INHERITED_IMAGE] += last - first;
    } else
        totals[fallback] += end - start;
}

/* Attribute every byte, including pieces of vmmap entries split by a known
 * source range. Entries and source ranges may have different boundaries. */
static inline void
native_memory_attribute(uint64_t start, uint64_t end, int protection,
    bool inherited_image, uint64_t image_start, uint64_t image_end,
    const struct native_memory_range *ranges, size_t count,
    uint64_t totals[NATIVE_MEMORY_SOURCE_COUNT])
{
    uint64_t cursor = start;
    size_t lo = 0, hi = count;

    if (end <= start)
        return;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ranges[mid].end <= start)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (size_t index = lo; index < count && ranges[index].start < end;
        ++index) {
        const struct native_memory_range *range = &ranges[index];
        uint64_t first = range->start > cursor ? range->start : cursor;
        uint64_t last = range->end < end ? range->end : end;

        if (first > cursor)
            native_memory_uncovered(cursor, first, protection == PROT_NONE,
                inherited_image, image_start, image_end, totals);
        if (last > first) {
            enum native_memory_source source = range->source;

            /* The first half contains RX JIT plus RW translator context and
             * stack. The second half contains the RW JIT alias; untouched
             * space in either half is merely a reservation. */
            if (protection == PROT_NONE &&
                (source == NATIVE_MEMORY_ISLAND_RX ||
                source == NATIVE_MEMORY_ISLAND_RW_ALIAS))
                source = NATIVE_MEMORY_PROT_NONE_RESERVE;
            else if (source == NATIVE_MEMORY_ISLAND_RX &&
                (protection & PROT_EXEC) == 0)
                source = (protection & PROT_WRITE) != 0 ?
                    NATIVE_MEMORY_CONTROL_SLOT_STACKS :
                    NATIVE_MEMORY_UNKNOWN;
            else if (source == NATIVE_MEMORY_ISLAND_RW_ALIAS &&
                (protection & PROT_WRITE) == 0)
                source = NATIVE_MEMORY_UNKNOWN;
            totals[source] += last - first;
        }
        if (last > cursor)
            cursor = last;
    }
    if (cursor < end)
        native_memory_uncovered(cursor, end, protection == PROT_NONE,
            inherited_image, image_start, image_end, totals);
}
/* vmmap does not expose MAP_SHARED. Remove known shared aliases/projections
 * first, then use object references or COW as hints for anonymous remainder.
 * Untouched anonymous PROT_NONE entries may have no object (ref_count == 0).
 * A multiply referenced anonymous mapping without COW or an authoritative
 * private source is unclassified rather than incorrectly claimed private. */
static inline void
native_memory_budget_anon(uint64_t bytes, bool anonymous, bool cow,
    int ref_count, const uint64_t sources[NATIVE_MEMORY_SOURCE_COUNT],
    uint64_t *private_anon, uint64_t *unclassified_anon)
{
    if (!anonymous)
        return;
    uint64_t excluded = sources[NATIVE_MEMORY_ISLAND_RX] +
        sources[NATIVE_MEMORY_ISLAND_RW_ALIAS] +
        sources[NATIVE_MEMORY_DISPATCH_RELOCATION] +
        sources[NATIVE_MEMORY_GUEST_PROJECTION] +
        sources[NATIVE_MEMORY_GUEST_RAM] +
        sources[NATIVE_MEMORY_JIT_OBJECT] +
        sources[NATIVE_MEMORY_SHARED_CONTROL];
    uint64_t remaining = excluded < bytes ? bytes - excluded : 0;
    uint64_t known_private = sources[NATIVE_MEMORY_HEAP_REGION] +
        sources[NATIVE_MEMORY_DISPATCH_TABLE] +
        sources[NATIVE_MEMORY_ISLAND_LINK_SLOTS] +
        sources[NATIVE_MEMORY_INHERITED_IMAGE] +
        sources[NATIVE_MEMORY_PROT_NONE_RESERVE];
    if (known_private > remaining)
        known_private = remaining;
    *private_anon += known_private;
    remaining -= known_private;
    if (ref_count <= 1 || cow)
        *private_anon += remaining;
    else
        *unclassified_anon += remaining;
}


#endif
