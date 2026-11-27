#include "sha256.h"

#include <string.h>

static const uint32_t round_constants[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
    0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
    0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
    0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
    0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
    0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

static uint32_t
rotate_right(uint32_t value, unsigned int bits)
{
    return ((value >> bits) | (value << (32U - bits)));
}

static uint32_t
load_be32(const unsigned char *source)
{
    return ((uint32_t)source[0] << 24 | (uint32_t)source[1] << 16 |
        (uint32_t)source[2] << 8 | source[3]);
}

static void
store_be32(unsigned char *destination, uint32_t value)
{
    destination[0] = (unsigned char)(value >> 24);
    destination[1] = (unsigned char)(value >> 16);
    destination[2] = (unsigned char)(value >> 8);
    destination[3] = (unsigned char)value;
}

static void
compress(struct lklfb_sha256 *context, const unsigned char block[64])
{
    uint32_t schedule[64];
    uint32_t a, b, c, d, e, f, g, h;

    for (size_t index = 0; index < 16; ++index)
        schedule[index] = load_be32(block + index * 4);
    for (size_t index = 16; index < 64; ++index) {
        uint32_t s0 = rotate_right(schedule[index - 15], 7) ^
            rotate_right(schedule[index - 15], 18) ^
            (schedule[index - 15] >> 3);
        uint32_t s1 = rotate_right(schedule[index - 2], 17) ^
            rotate_right(schedule[index - 2], 19) ^
            (schedule[index - 2] >> 10);
        schedule[index] = schedule[index - 16] + s0 +
            schedule[index - 7] + s1;
    }
    a = context->state[0];
    b = context->state[1];
    c = context->state[2];
    d = context->state[3];
    e = context->state[4];
    f = context->state[5];
    g = context->state[6];
    h = context->state[7];
    for (size_t index = 0; index < 64; ++index) {
        uint32_t sum1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^
            rotate_right(e, 25);
        uint32_t choice = (e & f) ^ (~e & g);
        uint32_t temporary1 = h + sum1 + choice +
            round_constants[index] + schedule[index];
        uint32_t sum0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^
            rotate_right(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temporary2 = sum0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + temporary1;
        d = c;
        c = b;
        b = a;
        a = temporary1 + temporary2;
    }
    context->state[0] += a;
    context->state[1] += b;
    context->state[2] += c;
    context->state[3] += d;
    context->state[4] += e;
    context->state[5] += f;
    context->state[6] += g;
    context->state[7] += h;
}

void
lklfb_sha256_init(struct lklfb_sha256 *context)
{
    *context = (struct lklfb_sha256){
        .state = {
            0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
            0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
        },
    };
}

void
lklfb_sha256_update(struct lklfb_sha256 *context, const void *data,
    size_t length)
{
    const unsigned char *cursor = data;

    context->bytes += length;
    while (length != 0) {
        size_t amount = sizeof(context->block) - context->used;
        if (amount > length)
            amount = length;
        memcpy(context->block + context->used, cursor, amount);
        context->used += amount;
        cursor += amount;
        length -= amount;
        if (context->used == sizeof(context->block)) {
            compress(context, context->block);
            context->used = 0;
        }
    }
}

void
lklfb_sha256_final(struct lklfb_sha256 *context, unsigned char digest[32])
{
    uint64_t bits = context->bytes * 8;

    context->block[context->used++] = 0x80;
    if (context->used > 56) {
        memset(context->block + context->used, 0,
            sizeof(context->block) - context->used);
        compress(context, context->block);
        context->used = 0;
    }
    memset(context->block + context->used, 0, 56 - context->used);
    for (size_t index = 0; index < 8; ++index)
        context->block[63 - index] = (unsigned char)(bits >> (index * 8));
    compress(context, context->block);
    for (size_t index = 0; index < 8; ++index)
        store_be32(digest + index * 4, context->state[index]);
    memset(context, 0, sizeof(*context));
}
