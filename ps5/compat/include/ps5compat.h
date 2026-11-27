#ifndef PS5COMPAT_H
#define PS5COMPAT_H

#include <errno.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <sys/types.h>

/*
 * PS5 follows FreeBSD's amd64 syscall ABI: failures set carry and return a
 * positive errno in rax.  fork/rfork additionally set rdx in the child.
 */
static __attribute__((always_inline)) inline long
ps5compat_raw_syscall6(long number, long argument1, long argument2,
    long argument3, long argument4, long argument5, long argument6)
{
    register long result __asm__("rax") = number;
    register long rdi_value __asm__("rdi") = argument1;
    register long rsi_value __asm__("rsi") = argument2;
    register long second_result __asm__("rdx") = argument3;
    register long r10 __asm__("r10") = argument4;
    register long r8 __asm__("r8") = argument5;
    register long r9 __asm__("r9") = argument6;
    unsigned char failed;

    /* The PS5 kernel does not preserve the argument registers across `syscall` (M247): every argument register is an in/out operand; rcx and r11 are the instruction's own clobbers. */
    __asm__ volatile("syscall; setc %1"
        : "+a"(result), "=qm"(failed), "+D"(rdi_value), "+S"(rsi_value),
          "+d"(second_result), "+r"(r10), "+r"(r8), "+r"(r9)
        :
        : "rcx", "r11", "memory");
    if (failed) {
        errno = (int)result;
        return -1;
    }
    if ((number == SYS_fork
#ifdef SYS_rfork
        || number == SYS_rfork
#endif
        ) && second_result != 0)
        return 0;
    return result;
}

#endif
