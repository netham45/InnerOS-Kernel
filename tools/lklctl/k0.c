/* Native FreeBSD controller only: never run on a console. */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <sys/linker.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "lkl_core_abi.h"

static int ctl_number;

static void
require(int ok, const char *step)
{
    int saved_errno = errno;
    printf("{\"step\":\"%s\",\"ok\":%s,\"errno\":%d}\n",
        step, ok ? "true" : "false", ok ? 0 : saved_errno);
    fflush(stdout);
    if (!ok) exit(1);
}

static int
ctl(unsigned int op, void *arg)
{
    return (int)syscall(ctl_number, op, arg);
}

static void
negative_init(int expected)
{
    static const int cases[] = {1, 2, 4, 5, 6};
    unsigned n;
    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        errno = 0;
        require(syscall(ctl_number, cases[n]) == -1 && errno == EINVAL,
            cases[n] == 6 ? "invalid-init-null-import-einval" : "invalid-init-einval");
        require(syscall(ctl_number, 3) == expected,
            cases[n] == 6 ? "invalid-init-null-import-state-unchanged" : "invalid-init-state-unchanged");
    }
}

/* libc syscall() already uses SYS_syscall. Exercise the raw architectural
 * entry here instead of accidentally asking for a double-indirect syscall. */
static long
raw_indirect_getpid(long number)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result)
        : "0"(number), "D"((long)SYS_getpid) : "rcx", "r11", "memory", "cc");
    return result;
}

int
lklctl_k0(void)
{
    size_t size = sizeof(ctl_number);
    struct lkl_ctl_state_args state = { .size = sizeof(state) };
    struct lkl_ctl_reset_args reset = { .size = sizeof(reset) };
    struct lkl_ctl_halt_args halt = { .size = sizeof(halt) };
    struct timespec now;
    struct stat st;
    int fd, pipefd[2];
    char byte = 0;
    pid_t pid = getpid();

    require(sysctlbyname("kern.lkl_loader.bootstrap", &ctl_number, &size, NULL, 0) == 0,
        "bootstrap-discovery");
    negative_init(LKL_STATE_NONE);
    require(syscall(ctl_number, 0) == ctl_number, "init-attach");
    require(ctl(LKL_CTL_STATE, &state) == 0 && state.state == LKL_STATE_BOOTING,
        "state-booting");
    /* 0 and 198 MUST retain FreeBSD's indirect-syscall interpretation. */
    require(syscall(SYS_getpid) == pid, "native-getpid");
    require(raw_indirect_getpid(0) == pid, "native-indirect-0");
    errno = 0;
    require(kldunload(kldfind("lkl_loader")) == -1 && errno == EBUSY,
        "unload-rejects-live-controller");
    require(raw_indirect_getpid(198) == pid, "native-indirect-198");
    require(syscall(SYS_getppid) == getppid(), "native-getppid");
    require((uid_t)syscall(SYS_getuid) == getuid(), "native-getuid");
    require(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &now) == 0,
        "native-clock-gettime");
    fd = open("/dev/null", O_RDWR);
    require(fd >= 0, "native-open");
    require(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode), "native-fstat");
    require(write(fd, "x", 1) == 1 && read(fd, &byte, 1) == 0, "native-read-write");
    require(close(fd) == 0, "native-close");
    require(pipe(pipefd) == 0, "native-pipe");
    require(write(pipefd[1], "k", 1) == 1 && read(pipefd[0], &byte, 1) == 1 && byte == 'k',
        "native-pipe-io");
    require(close(pipefd[0]) == 0 && close(pipefd[1]) == 0, "native-pipe-close");
    errno = 0;
    require(ctl(LKL_CTL_RESET, &reset) == -1 && errno == EBUSY,
        "reset-rejects-booting");
    require(ctl(LKL_CTL_HALT, &halt) == 0, "halt");
    require(ctl(LKL_CTL_STATE, &state) == 0 && state.state == LKL_STATE_HALTED,
        "state-halted");
    require(ctl(LKL_CTL_RESET, &reset) == 0, "reset");
    require(ctl(LKL_CTL_STATE, &state) == 0 && state.state == LKL_STATE_BOOTING,
        "state-reset-booting");
    require(ctl(LKL_CTL_HALT, &halt) == 0, "halt-before-exit");
    return 0;
}
