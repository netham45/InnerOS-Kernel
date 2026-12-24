/* ps5_hostbe.h - the PS5's host backend (core/include/lkl_host_backend.h): processes, maps, memory counters, physical memory.  See ps5_hostbe.c and docs/HOST_VIEW.md. */
#ifndef PS5_HOSTBE_H
#define PS5_HOSTBE_H

#include "ps5_abi.h"
#include "lkl_host_backend.h"

extern const struct lkl_host_backend lkl_ps5_host_backend;
void ps5_hostbe_bind(const struct ps5_bases *b);       /* ps5_tables_build: remember the kernel bases */
void lkl_target_host_d0_wake(void);                    /* the lease sampler, every tick: wake threads asleep for a domain-0 page once the pool is above its reserve */
int lkl_target_host_d0(unsigned int v[4]);             /* VM domain 0's free, cached, reserve and system-class threshold page counts; 0 = unknown: core/host/host.c host_op_dirty_cap */

#endif
