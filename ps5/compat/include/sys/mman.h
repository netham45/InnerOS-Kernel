#ifndef PS5COMPAT_SYS_MMAN_H
#define PS5COMPAT_SYS_MMAN_H

#include_next <sys/mman.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif

#ifdef __cplusplus
extern "C" {
#endif
int memfd_create(const char *, unsigned int);
#ifdef __cplusplus
}
#endif

#endif
