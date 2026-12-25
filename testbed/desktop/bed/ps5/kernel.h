/* The payload SDK's kernel access, for the test bed: there is none. */
#pragma once
#include <stdint.h>
static inline intptr_t kernel_dynlib_mapbase_addr(int pid, uint32_t handle) { (void)pid; (void)handle; return 0; }
