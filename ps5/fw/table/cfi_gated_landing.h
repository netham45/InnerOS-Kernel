#ifndef PS5_CFI_GATED_LANDING_H
#define PS5_CFI_GATED_LANDING_H

#include <stdint.h>

/* Two checked return PCs require 41 bytes; the remaining bytes stay int3. The
 * first byte remains int3 until the complete tail has been written. The gate
 * changes only caller-saved rax/rcx, preserving the callback argument ABI. */
#define PS5_CFI_GATED_BYTES 64u
#define PS5_CFI_GATED_CODE_BYTES 41u

static inline int ps5_cfi_gated_bytes(uint8_t out[PS5_CFI_GATED_BYTES], uint64_t landing,
                                      uint64_t handler, uint64_t return0, uint64_t return1)
{
    int64_t first = (int64_t)return0 - (int64_t)(landing + 11);
    int64_t second = (int64_t)return1 - (int64_t)(landing + 23);
    unsigned i;
    if (first < INT32_MIN || first > INT32_MAX ||
        second < INT32_MIN || second > INT32_MAX || !handler || !return0 || !return1 || return0 == return1)
        return -1;
    for (i = 0; i < PS5_CFI_GATED_BYTES; ++i)
        out[i] = 0xcc;
    out[0] = 0x48; out[1] = 0x8b; out[2] = 0x04; out[3] = 0x24; /* mov rax,[rsp] */
    out[4] = 0x48; out[5] = 0x8d; out[6] = 0x0d;           /* lea rcx,[rip+return0] */
    for (i = 0; i < 4; ++i)
        out[7 + i] = (uint8_t)((uint32_t)first >> (8 * i));
    out[11] = 0x48; out[12] = 0x39; out[13] = 0xc8;         /* cmp rax,rcx */
    out[14] = 0x74; out[15] = 0x0c;                       /* je handler */
    out[16] = 0x48; out[17] = 0x8d; out[18] = 0x0d;       /* lea rcx,[rip+return1] */
    for (i = 0; i < 4; ++i)
        out[19 + i] = (uint8_t)((uint32_t)second >> (8 * i));
    out[23] = 0x48; out[24] = 0x39; out[25] = 0xc8;       /* cmp rax,rcx */
    out[26] = 0x75; out[27] = 0x0c;                       /* jne trap */
    out[28] = 0x48; out[29] = 0xb8;                       /* movabs rax,handler */
    for (i = 0; i < 8; ++i)
        out[30 + i] = (uint8_t)(handler >> (8 * i));
    out[38] = 0xff; out[39] = 0xe0;                       /* jmp rax */
    return 0;
}

/* Reinit accepts only our exact gate for the same two dispatcher sites; the
 * previous module's handler address is deliberately ignored. */
static inline int ps5_cfi_gated_own(const uint8_t current[PS5_CFI_GATED_BYTES],
                                     const uint8_t want[PS5_CFI_GATED_BYTES])
{
    unsigned i;
    for (i = 0; i < PS5_CFI_GATED_BYTES; ++i)
        if ((i < 30 || i >= 38) && current[i] != want[i])
            return 0;
    return 1;
}

#endif
