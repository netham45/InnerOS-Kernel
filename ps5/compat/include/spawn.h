#ifndef PS5COMPAT_SPAWN_H
#define PS5COMPAT_SPAWN_H

#include_next <spawn.h>

#ifdef __cplusplus
extern "C" {
#endif
int posix_spawn_file_actions_addclosefrom_np(posix_spawn_file_actions_t *, int);
#ifdef __cplusplus
}
#endif

#endif
