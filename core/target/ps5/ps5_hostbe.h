/* ps5_hostbe.h - the PS5's host backend (core/include/lkl_host_backend.h): processes, maps, memory counters, physical memory.  See ps5_hostbe.c and docs/HOST_VIEW.md. */
#ifndef PS5_HOSTBE_H
#define PS5_HOSTBE_H

#include "ps5_abi.h"
#include "lkl_host_backend.h"

extern const struct lkl_host_backend lkl_ps5_host_backend;
void ps5_hostbe_bind(const struct ps5_bases *b);       /* ps5_tables_build: remember the kernel bases */
unsigned long long lkl_target_host_free_bytes(void);   /* the host's free memory (every VM domain's free-page counter), 0 = unknown: core/host/host.c host_op_dirty_cap */

#endif
