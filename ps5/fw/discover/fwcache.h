#ifndef PS5_FWCACHE_H
#define PS5_FWCACHE_H
#include <stddef.h>
#include "reference.h"

/* The major phases have a fixed order; iface cases within their phase are
 * supplied in catalog order with their binding IDs and matched recipes. */
enum fwcache_phase {
    FWCACHE_READ_ONLY = 0, FWCACHE_LOADER_INSTALL,
    FWCACHE_IFACE_SAFE, FWCACHE_CORE_LADDER, FWCACHE_PHASE_COUNT
};
extern const char *const fwcache_phase_names[FWCACHE_PHASE_COUNT];

typedef struct fwcache fwcache;
/* tests_json is an array in execution order: each item has phase, name,
 * ids (including supporting bindings), and recipes (matched list per ID).
 * For discovery, resolution_json is the complete engine report. Existing
 * entries retain their own immutable test order and report on reopen.
 * Returns NULL on malformed/changed keys, I/O failure or allocation failure. */
fwcache *fwcache_open(const char *path, const char *key, const char *key_json,
                      const char *resolution_json, const char *tests_json);
/* A verifying entry interrupted during an active test becomes failed on open.
 * Begin writes a durable write-ahead marker before returning. Complete writes
 * a durable success/fail result before the next begin can succeed. */
int fwcache_resolution(fwcache *c, const char *resolution_json);
/* Set the immutable ordered catalog before any test starts. Every test
 * record names its phase, binding IDs (including supports), and matched
 * recipe lists. A reopened entry retains that catalog. */
int fwcache_order(fwcache *c, const char *tests_json);
int fwcache_discovered(fwcache *c, int go, const char *detail);
int fwcache_begin(fwcache *c, size_t test_index);
int fwcache_complete(fwcache *c, size_t test_index, int success, const char *detail);
/* Caller frees the generated order/report. Reference comparisons are
 * semantic (route field order and integer variant encoding do not matter). */
char *fwcache_reference_order(const fwcache *c, const struct fw_reference *ref);
int fwcache_reference_compare(const fwcache *c, const struct fw_reference *ref, char **report);
char *fwcache_discovery_report(const fwcache *c);
int fwcache_complete_reference(fwcache *c, size_t index, int success, const char *detail);
int fwcache_verified(fwcache *c);
const char *fwcache_state(const fwcache *c);
size_t fwcache_next_test(const fwcache *c);
void fwcache_close(fwcache *c);
#endif
