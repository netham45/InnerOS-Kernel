#ifndef PS5_FW_H
#define PS5_FW_H

#include "ps5_abi.h"
#include "ps5_fw_ids.h"

struct ps5_cfi_route_spec;

/* Generated maximum pool plus 64 bytes of wire-format growth headroom. */
#define PS5_FW_TABLE_MAX (PS5_FW_TABLE_BYTES_MAX + 64u)

int ps5_fw_validate(const void *table, ps5_u64 size);
int ps5_fw_bind(const void *table, ps5_u64 size);
#if defined(LKL_TARGET_PS5) && !defined(PS5_HOST_TEST)
/* The bound table's scalars (0 for the other kinds): one load in place, because every guest syscall reads dozens of them. */
extern ps5_u64 ps5_fw_scalars[PS5_FW_COUNT];
static inline ps5_u64 ps5_fw(enum ps5_fw_id id)
{
    return ps5_fw_scalars[id];
}
#else
ps5_u64 ps5_fw(enum ps5_fw_id id);
#endif
/* For an optional ID (PS5_FW_OPTIONAL_IDS): did it resolve on this firmware?  ps5_fw() of one that did not is PS5_FW_ABSENT. */
int ps5_fw_has(enum ps5_fw_id id);
/* The registry name of an optional ID, for the log line of a feature that stays off. */
const char *ps5_fw_name(enum ps5_fw_id id);
ps5_u64 ps5_fw_text(enum ps5_fw_id id, const struct ps5_bases *bases);
const ps5_u8 *ps5_fw_bytes(enum ps5_fw_id id, ps5_u32 *len);
void ps5_fw_route(enum ps5_fw_id id, struct ps5_cfi_route_spec *out);
/* 10.60 is a scalar mask; 13.60 tags selector/table raw offsets in bit 63. */
ps5_u64 ps5_fw_cpumode_pair_mask(ps5_u64 text_base);

#endif
