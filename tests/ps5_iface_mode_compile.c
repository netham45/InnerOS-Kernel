/* Syntax-only host check; actual PS5 runtime is never executed here. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#define PHASE3_HELLO_SYSCALL 504u
#define PHASE3_OPERATION_HELLO 2u
#define KERNEL_ADDRESS_TEXT_BASE 0xffffffff9bc50000ULL
#define KERNEL_ADDRESS_DATA_BASE 0xffffffffa0710000ULL
struct phase3_module_state { uint64_t hello_calls; uint32_t inflight; };
typedef struct phase3_module_state phase3_module_state_t;
int kernel_copyout(uint64_t, void *, size_t);
#include "../ps5/iface_runtime_mode.h"
