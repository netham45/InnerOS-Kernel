#ifndef LKLCTL_ISO_BOOT_H
#define LKLCTL_ISO_BOOT_H
#include <stddef.h>

#include "lkl_core_abi.h"

/* Allocates the original initramfs, creates <iso>.target.img exclusively, and
 * fills BOOT's disk and initrd descriptors. On failure no target is left. */
int iso_boot_prepare(const char *iso, struct lkl_ctl_boot_args *args,
                     void **initrd, char *cmdline, size_t cmdline_size);

#endif
