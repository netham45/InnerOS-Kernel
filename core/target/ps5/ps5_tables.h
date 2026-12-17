/*
 * ps5_tables.h - build lkl_kimports / lkl_kabi from the validated,
 * already-bound firmware table and the loader's kernel text base.
 * No kernel call; optional stathz and i386 probes read kernel data.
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
/* Scan the live native sopoll() body before publishing the ABI to the core.
 * A disagreement marks the readiness layout absent (native poll fallback). */
int ps5_tables_verify_ready_layout(struct lkl_kabi *abi, const ps5_u8 *sopoll,
                                    ps5_u64 mapped_length);
/* Compare the live bytes of Sony's BFS bitmap sync (ps5.func.bfs_fbc_sync) with the masked signature the recipe was written against (identical on 10.60 and 13.60).  A mismatch,
 * or code == NULL, clears imp->bfs_fbc_sync (the stage then refuses to start: batched writes need the sync).  Returns 1 when the import stays bound. */
int ps5_tables_verify_bfs_sync(struct lkl_kimports *imp, const ps5_u8 *code, ps5_u64 mapped_length);
/* Names of the required imports that are bound to a refusal thunk; returns the count, copies up to `max` names. */
ps5_u32 ps5_tables_refused(const struct lkl_kimports *imp, const char **names, ps5_u32 max);
/* Count of calls a refusal thunk has swallowed (diagnostics; stays 0 in stages <= 2). */
ps5_u32 ps5_tables_refusal_calls(void);

#endif
