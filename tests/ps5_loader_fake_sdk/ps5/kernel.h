#ifndef PS5_LOADER_FAKE_KERNEL_H
#define PS5_LOADER_FAKE_KERNEL_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
extern const intptr_t KERNEL_ADDRESS_TEXT_BASE;
extern const intptr_t KERNEL_ADDRESS_DATA_BASE;
extern const off_t KERNEL_OFFSET_PROC_P_VMSPACE;
extern const off_t KERNEL_OFFSET_VMSPACE_VM_PMAP;
uint32_t kernel_get_fw_version(void);
intptr_t kernel_get_proc(pid_t pid);
int32_t kernel_copyout(intptr_t source, void *destination, size_t count);
#endif
