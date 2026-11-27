/* PID 1 for the P3 SPAWN probe: keep the launcher and its Linux namespace alive. */
typedef long s64;
typedef unsigned long u64;

#define AT_FDCWD (-100)
#define O_RDWR 2
#define O_WRONLY 1
#define ENOENT 2

static s64 sc(s64 n, s64 a, s64 b, s64 c, s64 d)
{
    register s64 r10 __asm__("r10") = d;
    s64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return ret;
}

struct timespec_raw { s64 sec, nsec; };

void _start(void)
{
    static const char msg[] = "P3S: init up\n";
    static const char kmsg[] = "<6>P3S: init up\n";
    const struct timespec_raw delay = { 60, 0 };
    s64 fd, console;

    /* A bare PID 1 has no stdio: the early devtmpfs supplies these devices. */
    console = sc(257, AT_FDCWD, (s64)"/dev/console", O_RDWR, 0);
    if (console == -ENOENT) {
        sc(259, AT_FDCWD, (s64)"/dev/console", 020600, (5 << 8) | 1);
        console = sc(257, AT_FDCWD, (s64)"/dev/console", O_RDWR, 0);
    }
    if (console >= 0) {
        sc(1, console, (s64)msg, sizeof(msg) - 1, 0);
        sc(3, console, 0, 0, 0);
    }
    fd = sc(257, AT_FDCWD, (s64)"/dev/kmsg", O_WRONLY, 0);
    if (fd == -ENOENT) {
        sc(259, AT_FDCWD, (s64)"/dev/kmsg", 020600, (1 << 8) | 11);
        fd = sc(257, AT_FDCWD, (s64)"/dev/kmsg", O_WRONLY, 0);
    }
    if (fd >= 0) {
        sc(1, fd, (s64)kmsg, sizeof(kmsg) - 1, 0);
        sc(3, fd, 0, 0, 0);
    }
    /* PID 1 must never exit or power off before the controller HALTs the core. */
    for (;;)
        sc(35, (s64)&delay, 0, 0, 0);
}
