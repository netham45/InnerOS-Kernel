#ifndef PS5_LOADER_FAKE_SYSCTL_H
#define PS5_LOADER_FAKE_SYSCTL_H
#include <stddef.h>
int sysctlbyname(const char *name, void *old, size_t *oldlen, const void *newval, size_t newlen);
#endif
