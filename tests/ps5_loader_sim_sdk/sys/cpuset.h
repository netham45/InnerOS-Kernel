#ifndef PS5_LOADER_SIM_CPUSET_H
#define PS5_LOADER_SIM_CPUSET_H
#include <sched.h>
#include <sys/types.h>
typedef cpu_set_t cpuset_t;
typedef int cpusetid_t;
#define CPU_LEVEL_WHICH 3
#define CPU_WHICH_TID 1
int cpuset(cpusetid_t *id);
int cpuset_getaffinity(int level, int which, id_t id, size_t size, cpuset_t *mask);
int cpuset_setaffinity(int level, int which, id_t id, size_t size, const cpuset_t *mask);
#endif
