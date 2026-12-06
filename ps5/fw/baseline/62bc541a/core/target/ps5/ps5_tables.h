/*
 * ps5_tables.h - building struct lkl_kimports / struct lkl_kabi inside the blob from the loader-provided bases.
 * Pure over (bases): no kernel call, no kernel read.  Host-tested (tests/ps5_shim_host.c).
 */
#ifndef PS5_TABLES_H
#define PS5_TABLES_H

#include "lkl_keep.h"
#include "ps5_abi.h"

struct ps5_table_stats {
    ps5_u32 raw;            /* bound to base + raw offset: survey one_to_one without adapter, or reviewed (ps5_tables.c) */
    ps5_u32 adapted;        /* bound to an in-blob thunk over the raw entry */
    ps5_u32 refused;        /* required but not yet adapted: bound to a logging refusal thunk (boot blockers) */
    ps5_u32 optional_bound; /* optional imports bound */
    ps5_u32 optional_null;  /* optional imports left NULL (core degrades, never crashes) */
};

void ps5_tables_build(const struct ps5_bases *bases, struct lkl_kimports *imp, struct lkl_kabi *abi,
                      struct ps5_table_stats *stats);
/* Names of the required imports that are bound to a refusal thunk; returns the count, copies up to `max` names. */
ps5_u32 ps5_tables_refused(const struct lkl_kimports *imp, const char **names, ps5_u32 max);
/* Count of calls a refusal thunk has swallowed (diagnostics; stays 0 in stages <= 2). */
ps5_u32 ps5_tables_refusal_calls(void);

#endif
