#ifndef FREEBSD_NATIVE_SIGNAL_H
#define FREEBSD_NATIVE_SIGNAL_H

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>

/*
 * FreeBSD's private __sys_sigaction entry avoids libthr state while guest
 * FS/GS are active. Prospero's public wrapper translates the SDK's older
 * sigaction layout, but installs a libc trampoline which is not usable while
 * guest TLS is active. Read that translated kernel action back, replace only
 * its first (handler) word with the direct handler, then install it raw.
 */
#ifdef __PROSPERO__
static inline int
prospero_raw_sigaction(int signal_number, const void *action, void *old_action)
{
    register long number __asm__("rax") = SYS_sigaction;
    register long argument1 __asm__("rdi") = signal_number;
    register long argument2 __asm__("rsi") = (long)action;
    register long argument3 __asm__("rdx") = (long)old_action;
    register long argument4 __asm__("r10") = 0;
    register long argument5 __asm__("r8") = 0;
    register long argument6 __asm__("r9") = 0;
    unsigned char failed;

    /* The PS5 kernel does not preserve the argument registers across `syscall`: all are in/out operands. */
    __asm__ volatile("syscall; setc %1"
        : "+a"(number), "=qm"(failed), "+D"(argument1), "+S"(argument2),
          "+d"(argument3), "+r"(argument4), "+r"(argument5), "+r"(argument6)
        :
        : "rcx", "r11", "memory");
    if (failed) {
        errno = (int)number;
        return (-1);
    }
    return ((int)number);
}

static inline int
prospero_direct_sigaction(int signal_number, const struct sigaction *action)
{
    _Alignas(16) unsigned char kernel_action[128];
    uintptr_t handler;

    if (action == NULL) {
        errno = EINVAL;
        return (-1);
    }
    memset(kernel_action, 0, sizeof(kernel_action));
    if (prospero_raw_sigaction(signal_number, NULL, kernel_action) == -1)
        return (-1);
    memcpy(&handler, action, sizeof(handler));
    memcpy(kernel_action, &handler, sizeof(handler));
    return (prospero_raw_sigaction(signal_number, kernel_action, NULL));
}
#endif

static inline int
freebsd_native_sigaction(int signal_number, const struct sigaction *action,
    struct sigaction *old_action)
{
#ifdef __PROSPERO__
    if (sigaction(signal_number, action, old_action) == -1 || action == NULL)
        return (action == NULL ? 0 : -1);
    return (prospero_direct_sigaction(signal_number, action));
#else
    extern int __sys_sigaction(int, const struct sigaction *,
        struct sigaction *);
    return (__sys_sigaction(signal_number, action, old_action));
#endif
}


#endif
