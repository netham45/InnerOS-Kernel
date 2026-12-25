/* The payload SDK's kernel access, answered by the simulated kernel of tests/ps5_loader_launch_host.c. */
#ifndef PS5_LOADER_SIM_KERNEL_H
#define PS5_LOADER_SIM_KERNEL_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
extern const intptr_t KERNEL_ADDRESS_TEXT_BASE, KERNEL_ADDRESS_DATA_BASE, KERNEL_ADDRESS_ALLPROC;
extern int sim_pid;
uint32_t kernel_get_fw_version(void);
intptr_t kernel_get_proc(pid_t pid);
intptr_t kernel_get_proc_file(pid_t pid, int fd);
int32_t kernel_copyout(intptr_t source, void *destination, size_t count);
int32_t kernel_copyin(const void *source, intptr_t destination, size_t count);
#endif
