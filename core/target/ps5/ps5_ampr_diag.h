#ifndef PS5_AMPR_DIAG_H
#define PS5_AMPR_DIAG_H

#include "ps5_abi.h"

struct ps5_bases;

/* Bind once after the firmware table; only a successful user BOOT and
 * throttled later user control calls sample the calling BigApp process. */
void ps5_ampr_diag_bind(const struct ps5_bases *bases);
void ps5_ampr_diag_tick(void *td, int boot);

#endif
