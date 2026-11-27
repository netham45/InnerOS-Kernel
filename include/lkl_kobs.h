#ifndef LKL_KOBS_H
#define LKL_KOBS_H
#include <stdint.h>
#include <stddef.h>

/* Each observer owns its own LOG_READ cursor. The core exports bytes, not
 * pointers or the retired host-callback binary record transport. */
struct lkl_kobs { int ctl_number; uint64_t cursor, lost_bytes, read_bytes; };
int lkl_kobs_read(struct lkl_kobs *, void *buffer, size_t capacity,
    uint32_t *length, uint32_t *lost_bytes);
#endif
