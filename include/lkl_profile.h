#ifndef LKL_PROFILE_H
#define LKL_PROFILE_H
#include <stdint.h>
#include <stdio.h>

/* Native controller phases only; Linux entry phases come from SNAPSHOT PERF. */
/* Controller durations are inclusive (nested LOG/PROFILE), not a partition. */
enum lkl_profile_phase {
    LKL_P_LOG, LKL_P_PROFILE, LKL_P_CONTROL, LKL_P_COUNT
};
struct lkl_profile_scope { uint64_t started; unsigned phase; };
uint64_t lkl_profile_now(void);
int lkl_profile_enabled(void);
/* Opt-in at runtime with LKL_PROFILE_LEDGER=1; requires BOOT --perf. */
int lkl_profile_start(int ctl_number, FILE *trace);
int lkl_profile_stop(void);
struct lkl_profile_scope lkl_profile_push(enum lkl_profile_phase, int held);
void lkl_profile_pop(struct lkl_profile_scope *);
#endif
