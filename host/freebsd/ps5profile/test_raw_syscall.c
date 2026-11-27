#include "raw_syscall.h"

#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

int
main(void)
{
    assert(ps5profile_raw_syscall6(SYS_mmap, 0, 4096,
        PROT_NONE, MAP_PRIVATE | MAP_ANON, (uint64_t)-1, 0) == -EINVAL);
    assert(ps5profile_raw_syscall6(532, 0, 0, 0, 0, 0, 0) == -ENOSYS);
    assert(ps5profile_raw_syscall6(SYS_mmap, UINT64_C(0x200000000), 16384,
        PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, (uint64_t)-1, 0) ==
        -EEXIST);
    assert(ps5profile_raw_syscall6(SYS_mmap, UINT64_C(0xff00000000), 16384,
        PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, (uint64_t)-1, 0) ==
        -ENOMEM);
    int64_t mapping = ps5profile_raw_syscall6(SYS_mmap, 0, 16384,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, (uint64_t)-1, 0);
    assert(mapping > 0 && ((uint64_t)mapping & 16383) == 0 &&
        (uint64_t)mapping < UINT64_C(0xff00000000) &&
        ((uint64_t)mapping < UINT64_C(0x200000000) ||
        (uint64_t)mapping >= UINT64_C(0xa00000000)));
    assert(ps5profile_raw_syscall6(SYS_mprotect, (uint64_t)mapping, 16384,
        PROT_READ, 0, 0, 0) == 0);
    assert(ps5profile_raw_syscall6(SYS_munmap, (uint64_t)mapping, 16384,
        0, 0, 0, 0) == 0);

    uint64_t sparse_size = UINT64_C(3) * 1024 * 1024 * 1024;
    mapping = ps5profile_raw_syscall6(SYS_mmap, 0, sparse_size, PROT_NONE,
        MAP_PRIVATE | MAP_ANON, (uint64_t)-1, 0);
    assert(mapping > 0 &&
        (uint64_t)mapping + sparse_size <= UINT64_C(0xff00000000));
    assert(ps5profile_raw_syscall6(SYS_munmap, (uint64_t)mapping, sparse_size,
        0, 0, 0, 0) == 0);

    int64_t result = ps5profile_raw_syscall6(SYS_fork, 0, 0, 0, 0, 0, 0);
    assert(result >= 0);
    if (result == 0)
        _exit(37);
    int status = 0;
    assert(waitpid((pid_t)result, &status, 0) == (pid_t)result);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 37);
    puts("PS5_PROFILE_RAW_SYSCALL_PASS");
    return 0;
}
