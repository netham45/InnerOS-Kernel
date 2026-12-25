/*
 * ps5_cfi.h - the core's CFI routes (ps5_cfi_route.h has the mechanism and its provenance).
 *
 * Installed by the blob (stage code / ATTACH), removed by FINI before the image can be overwritten: a route left routed would send a kernel callback into overwritten memory.
 * A route is the THUNK address that stands in for a handler wherever the kernel range-checks its callee (sy_call slots, sv_fetch_syscall_args, sv_trap, sv_set_syscall_retval, sv_sendsig, the socket upcall of sowakeup).
 */
#ifndef PS5_CFI_H
#define PS5_CFI_H

#include "ps5_abi.h"

/* Route ids (same values as in ps5_cfi_route.h, which indexes its spec table by them). */
#ifndef PS5_ROUTE_COUNT
#define PS5_ROUTE_SYSCALL   0u
#define PS5_ROUTE_FETCH     1u
#define PS5_ROUTE_TRAP      2u
#define PS5_ROUTE_RETVAL    3u
#define PS5_ROUTE_SENDSIG   4u
#define PS5_ROUTE_DISPATCH  5u
#define PS5_ROUTE_UPCALL    6u
#define PS5_ROUTE_COUNT     7u
#endif

struct ps5_route_env;
/* Bind the seven route specifications from the already validated firmware table. */
void ps5_cfi_bind_specs(void);


/* Install route `id` (PS5_ROUTE_*) for `handler`.  0 = routed (ps5_cfi_thunk(id) is what the kernel gets), else the mechanism's refusal code (1..8, nothing changed).
 * An id that is routed already is refused (10): routes are removed newest first, as a stack. */
int ps5_cfi_route(const struct ps5_bases *b, unsigned id, ps5_u64 handler);
ps5_u64 ps5_cfi_thunk(unsigned id);                 /* 0 when `id` is not routed */
unsigned ps5_cfi_routed(void);                      /* bit mask of routed ids */
/* Remove every route, newest first (landings back to 32 x int3, mapping restored).  0 = all removed; else the number of routes still routed (the first one that could not be verified restored,
 * and everything installed before it). */
unsigned ps5_cfi_remove_all(const struct ps5_bases *b);
/* The same for a core that is not the newest: only a landing that still leads into [image, image + size) gets its stock bytes back, and the mappings stay open for the newer core's routes. */
unsigned ps5_cfi_remove_own(const struct ps5_bases *b, ps5_u64 image, ps5_u64 size);

/* Verification used by the ROUTE stage test: routed = 1: the landing holds `movabs rax, handler; jmp rax; int3...`; routed = 0: the thunk is still stock (the removed landing is not read here).
 * 0 = ok. */
int ps5_cfi_verify_landing(const struct ps5_bases *b, unsigned id, ps5_u64 handler, int routed);

/* Host tests replace the memory/sync environment (the default is the kernel's own: direct loads and stores, pmap_invalidate_all + all-core instruction sync). */
void ps5_cfi_set_env(const struct ps5_route_env *env);

#endif
