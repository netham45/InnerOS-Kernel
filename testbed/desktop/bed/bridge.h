/* One request of the test bed's compositor to the core, through vm/pads.c, and its answer. */
#pragma once
#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"

struct bed_bridge {
    int rc;                             /* 0 or -errno */
    struct lkl_ctl_bridge_args args;
};
