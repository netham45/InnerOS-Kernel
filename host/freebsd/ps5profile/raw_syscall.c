#include "raw_syscall.h"

#include <sys/mman.h>
#include <sys/syscall.h>

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>

#define PS5_PAGE_SIZE UINT64_C(16384)
#define PS5_VA_CEILING UINT64_C(0xff00000000)
#define PS5_DECOY_START UINT64_C(0x200000000)
#define PS5_DECOY_END UINT64_C(0xa00000000)
#define PS5_THREAD_LIMIT 510U

static _Atomic unsigned int raw_live_threads;

static int
aligned_value(uint64_t value)
{
    return (value & (PS5_PAGE_SIZE - 1)) == 0;
}

static int
range_overlaps(uint64_t address, uint64_t length, uint64_t start, uint64_t end)
{
    return length > UINT64_MAX - address || (address < end && address + length > start);
}

static int64_t
profile_reject(uint64_t number, uint64_t address, uint64_t length,
    uint64_t offset)
{
    if (number >= 532)
        return -ENOSYS;
    if (number != SYS_mmap && number != SYS_mprotect &&
        number != SYS_munmap)
        return 0;
    if (length == 0 || !aligned_value(address) || !aligned_value(length) ||
        (number == SYS_mmap && !aligned_value(offset)))
        return -EINVAL;
    if (address >= PS5_VA_CEILING)
        return -ENOMEM;
    if (number == SYS_mmap && range_overlaps(address, length,
        PS5_DECOY_START, PS5_DECOY_END))
        return -EEXIST;
    return 0;
}

int64_t
ps5profile_raw_syscall6(uint64_t number, uint64_t argument1,
    uint64_t argument2, uint64_t argument3, uint64_t argument4,
    uint64_t argument5, uint64_t argument6)
{
    int64_t rejected = profile_reject(number, argument1, argument2,
        number == SYS_mmap ? argument6 : 0);
    if (rejected != 0)
        return rejected;
    if (number == SYS_mmap && (argument4 & MAP_FIXED) == 0) {
        argument4 = (argument4 & ~MAP_ALIGNMENT_MASK) | MAP_ALIGNED(14);
        /* Match the libc shim without FreeBSD's artificial 2 GiB cap. */
        if (argument1 == 0 && (argument4 & MAP_32BIT) == 0)
            argument1 = UINT64_C(0x1000000000);
    }
    if (number == SYS_thr_new) {
        unsigned int old = atomic_fetch_add_explicit(&raw_live_threads, 1,
            memory_order_relaxed);
        if (old >= PS5_THREAD_LIMIT) {
            atomic_fetch_sub_explicit(&raw_live_threads, 1,
                memory_order_relaxed);
            return -EAGAIN;
        }
    } else if (number == SYS_thr_exit) {
        unsigned int current = atomic_load_explicit(&raw_live_threads,
            memory_order_relaxed);
        if (current != 0)
            atomic_fetch_sub_explicit(&raw_live_threads, 1,
                memory_order_relaxed);
    }

    register uint64_t result __asm__("rax") = number;
    register uint64_t rdi_value __asm__("rdi") = argument1;
    register uint64_t rsi_value __asm__("rsi") = argument2;
    register uint64_t second_result __asm__("rdx") = argument3;
    register uint64_t r10 __asm__("r10") = argument4;
    register uint64_t r8 __asm__("r8") = argument5;
    register uint64_t r9 __asm__("r9") = argument6;
    unsigned char failed;
    /* The PS5 kernel does not preserve the argument registers across `syscall` (M247): every argument register is an in/out operand; rcx and r11 are the instruction's own clobbers. */
    __asm__ volatile("syscall; setc %1"
        : "+a"(result), "=qm"(failed), "+D"(rdi_value), "+S"(rsi_value),
          "+d"(second_result), "+r"(r10), "+r"(r8), "+r"(r9)
        :
        : "rcx", "r11", "memory");
    if (failed) {
        if (number == SYS_thr_new)
            atomic_fetch_sub_explicit(&raw_live_threads, 1,
                memory_order_relaxed);
        return -(int64_t)result;
    }
    if ((number == SYS_fork || number == SYS_rfork) && second_result != 0)
        return 0;
    return (int64_t)result;
}
