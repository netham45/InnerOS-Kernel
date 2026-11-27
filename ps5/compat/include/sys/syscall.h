#ifndef PS5COMPAT_SYS_SYSCALL_H
#define PS5COMPAT_SYS_SYSCALL_H

#include_next <sys/syscall.h>
#include <sys/types.h>

#if defined(__clang__) && defined(__FreeBSD__)
int syscall(int number, ...)
    __attribute__((diagnose_if(number >= 532,
        "PS5 syscall numbers 532 and above are firmware-private", "error")));
off_t __syscall(quad_t number, ...)
    __attribute__((diagnose_if(number >= 532,
        "PS5 syscall numbers 532 and above are firmware-private", "error")));
#elif defined(__clang__)
long syscall(long number, ...)
    __attribute__((diagnose_if(number >= 532,
        "PS5 syscall numbers 532 and above are firmware-private", "error")));
#endif

/*
 * Firmware 10.60 repurposes FreeBSD syscall slots beginning at 532.  Expanding
 * any SDK name in that range must fail at compile time instead of issuing a
 * modern-FreeBSD syscall against the PS5 kernel.
 */
#define PS5COMPAT_FORBIDDEN_SYSCALL(number) \
    ((void)sizeof(char[(number) < 532 ? 1 : -1]), (number))

#undef SYS_wait6
#define SYS_wait6 PS5COMPAT_FORBIDDEN_SYSCALL(532)
#undef SYS_cap_rights_limit
#define SYS_cap_rights_limit PS5COMPAT_FORBIDDEN_SYSCALL(533)
#undef SYS_cap_ioctls_limit
#define SYS_cap_ioctls_limit PS5COMPAT_FORBIDDEN_SYSCALL(534)
#undef SYS_cap_ioctls_get
#define SYS_cap_ioctls_get PS5COMPAT_FORBIDDEN_SYSCALL(535)
#undef SYS_cap_fcntls_limit
#define SYS_cap_fcntls_limit PS5COMPAT_FORBIDDEN_SYSCALL(536)
#undef SYS_cap_fcntls_get
#define SYS_cap_fcntls_get PS5COMPAT_FORBIDDEN_SYSCALL(537)
#undef SYS_bindat
#define SYS_bindat PS5COMPAT_FORBIDDEN_SYSCALL(538)
#undef SYS_connectat
#define SYS_connectat PS5COMPAT_FORBIDDEN_SYSCALL(539)
#undef SYS_chflagsat
#define SYS_chflagsat PS5COMPAT_FORBIDDEN_SYSCALL(540)
#undef SYS_accept4
#define SYS_accept4 PS5COMPAT_FORBIDDEN_SYSCALL(541)
#undef SYS_pipe2
#define SYS_pipe2 PS5COMPAT_FORBIDDEN_SYSCALL(542)
#undef SYS_aio_mlock
#define SYS_aio_mlock PS5COMPAT_FORBIDDEN_SYSCALL(543)
#undef SYS_procctl
#define SYS_procctl PS5COMPAT_FORBIDDEN_SYSCALL(544)
#undef SYS_ppoll
#define SYS_ppoll PS5COMPAT_FORBIDDEN_SYSCALL(545)
#undef SYS_futimens
#define SYS_futimens PS5COMPAT_FORBIDDEN_SYSCALL(546)
#undef SYS_utimensat
#define SYS_utimensat PS5COMPAT_FORBIDDEN_SYSCALL(547)
#undef SYS_numa_getaffinity
#define SYS_numa_getaffinity PS5COMPAT_FORBIDDEN_SYSCALL(548)
#undef SYS_numa_setaffinity
#define SYS_numa_setaffinity PS5COMPAT_FORBIDDEN_SYSCALL(549)
#undef SYS_fdatasync
#define SYS_fdatasync PS5COMPAT_FORBIDDEN_SYSCALL(550)
#undef SYS_MAXSYSCALL
#define SYS_MAXSYSCALL PS5COMPAT_FORBIDDEN_SYSCALL(551)

#endif
