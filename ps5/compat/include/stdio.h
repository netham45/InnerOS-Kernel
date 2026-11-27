#ifndef PS5COMPAT_STDIO_H
#define PS5COMPAT_STDIO_H

#include <stdarg.h>
#include_next <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif
int dprintf(int, const char *restrict, ...)
    __attribute__((format(printf, 2, 3)));
int vdprintf(int, const char *restrict, va_list)
    __attribute__((format(printf, 2, 0)));
#ifdef __cplusplus
}
#endif

#endif
