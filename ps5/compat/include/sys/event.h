#ifndef PS5COMPAT_SYS_EVENT_H
#define PS5COMPAT_SYS_EVENT_H

#include <sys/types.h>
#include_next <sys/event.h>

#ifdef __cplusplus
extern "C" {
#endif
int kqueue1(int);
#ifdef __cplusplus
}
#endif

#endif
