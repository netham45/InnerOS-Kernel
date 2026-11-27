/*
 * Test-only stand-in for the gpud's limits/wedge hooks (ps5_wayland gpu-server/core/gpud_limits.h): the server patches 0001 (host memory through SHM and
 * VK_EXT_external_memory_host) and 0002 (safe teardown) call these.  The FreeBSD stand-in server (stock virglrenderer 1.2.0 + those two patches) has no quotas and
 * no supervisor, so they are inert.
 */
#ifndef GPUD_LIMITS_H
#define GPUD_LIMITS_H
#include <stdbool.h>
#include <stdint.h>
static inline bool gpud_memory_reserve(uint32_t ctx, bool host, uint64_t bytes) { (void)ctx; (void)host; (void)bytes; return true; }
static inline void gpud_memory_release(uint32_t ctx, bool host, uint64_t bytes) { (void)ctx; (void)host; (void)bytes; }
static inline void gpud_memory_free(uint32_t ctx, uint64_t blob, bool host, uint64_t bytes) { (void)ctx; (void)blob; (void)host; (void)bytes; }
static inline void gpud_record_fd_export(void) {}
static inline uint64_t gpud_fd_export_count(void) { return 0; }
static inline bool gpud_is_wedged(void) { return false; }
static inline void gpud_mark_wedged(uint32_t ctx, const char *reason) { (void)ctx; (void)reason; }
#endif
