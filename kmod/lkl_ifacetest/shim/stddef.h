/* Freestanding <stddef.h> for the one test translation unit (iface_gpu_layout.c) that includes a core header written for hosted builds. */
#ifndef IFACE_SHIM_STDDEF_H
#define IFACE_SHIM_STDDEF_H
#include <sys/types.h>
#ifndef offsetof
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif
#endif
