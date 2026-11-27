#ifndef LKLFB_PS5_SHA256_H
#define LKLFB_PS5_SHA256_H

#include <stddef.h>
#include <stdint.h>

struct lklfb_sha256 {
    uint32_t state[8];
    uint64_t bytes;
    unsigned char block[64];
    size_t used;
};

void lklfb_sha256_init(struct lklfb_sha256 *context);
void lklfb_sha256_update(struct lklfb_sha256 *context, const void *data,
    size_t length);
void lklfb_sha256_final(struct lklfb_sha256 *context, unsigned char digest[32]);

#endif
