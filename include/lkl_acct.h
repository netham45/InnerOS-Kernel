#ifndef LKL_ACCT_H
#define LKL_ACCT_H
#include <stdio.h>
#include "lkl_core_abi.h"

/* Reusable caller-owned buffer. Snapshot reads never expose kernel pointers. */
struct lkl_acct_buffer { void *data; lkl_u32 capacity; };
int lkl_acct_read(int ctl_number, unsigned kind, struct lkl_acct_buffer *,
    struct lkl_ctl_snapshot_args *);
void lkl_acct_release(struct lkl_acct_buffer *);
/* The CLI and periodic collector share the same typed JSON formatter. */
int lkl_acct_snapshot_json(FILE *, const struct lkl_ctl_snapshot_args *);
int lkl_acct_dump(int ctl_number, FILE *, struct lkl_acct_buffer *);
#endif
