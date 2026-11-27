#ifndef LKL_NATIVE_LOADER_H
#define LKL_NATIVE_LOADER_H

#include <sys/malloc.h>
#include "lkl_core_abi.h"
#include "lkl_kimports.h"
#include "lkl_kabi.h"

/* FreeBSD 11's kernel heap is executable without an allocation flag. */
#ifndef M_EXEC
#define M_EXEC 0
#endif

MALLOC_DECLARE(M_LKL);
void lkl_native_tables(struct lkl_kimports *, struct lkl_kabi *);
void *lkl_native_malloc(size_t, struct malloc_type *, int);

#endif
