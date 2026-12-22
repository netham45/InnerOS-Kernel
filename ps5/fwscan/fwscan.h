#ifndef PS5_FWSCAN_H
#define PS5_FWSCAN_H
#include <stddef.h>
#include <stdint.h>

/* The caller owns image memory throughout the scan. All offsets are raw. */
typedef struct fwscan fwscan;
fwscan *fwscan_init(const unsigned char *image, size_t size, uint64_t base,
                    size_t text_end, size_t data_start);
/* Optional capture bitmap: one byte per page, zero denotes absent. */
int fwscan_pages(fwscan *, const unsigned char *pages, size_t count, size_t page_size);
/* Identity supplied by the caller; accepted keys: firmware and soc_id. */
int fwscan_env(fwscan *, const char *key, uint64_t value);
int fwscan_load(fwscan *, const char *json, size_t length);
int fwscan_registry(fwscan *, const char *json, size_t length);
int fwscan_resolve(fwscan *);
/* Returned JSON is allocated; caller frees it. sha256 is lowercase hexadecimal. */
char *fwscan_emit(const fwscan *, const char sha256[65]);
void fwscan_free(fwscan *);
const char *fwscan_error(const fwscan *);
void fwscan_sha256(const unsigned char *, size_t, char out[65]);
/* Rewrites, in the caller's image copy only, every exactly recognised resident
 * InnerOS CFI route landing stub back to its original int3 bytes; returns how
 * many. Unrecognised bytes are left unchanged. */
size_t fwscan_restore_landings(unsigned char *image, size_t size, size_t text_end, uint64_t base,
                               const unsigned char *pages, size_t page_size);
#endif
