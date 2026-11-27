/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_VMALLOC_H
#define _ASM_LKL_VMALLOC_H

unsigned long lkl_host_page_size(void);
#define arch_vmalloc_guard_size() lkl_host_page_size()

#endif
