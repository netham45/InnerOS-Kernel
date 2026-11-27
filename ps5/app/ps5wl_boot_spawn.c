/* P3 SPAWN recipe; ps5wl_core_ctl(op,args) is the attached app's syscall 210 shim.
 * See docs/ps5_p3/spawn.md for PREPARE -> ATTACH|BIND -> BOOT -> SPAWN -> HALT order.
 */
#include <errno.h>
#include <string.h>
#include <time.h>

#include "lkl_core_abi.h"

extern int ps5wl_core_ctl(unsigned op, void *args);

/* The core imports two adjacent NUL-terminated argv strings, not char **. */
int ps5wl_probe_spawn(const char *path, const char *arg, unsigned *out_pid, int *out_errno)
{
    struct lkl_ctl_spawn_args a = {0};
    char argv[8192];
    size_t plen, alen;
    int e;

    if (out_pid != NULL)
        *out_pid = 0;
    if (out_errno != NULL)
        *out_errno = 0;
    if (path == NULL || arg == NULL || out_pid == NULL || out_errno == NULL)
        return -EINVAL;
    plen = strlen(path) + 1;
    alen = strlen(arg) + 1;
    if (plen > sizeof(argv) || alen > sizeof(argv) - plen)
        return -EINVAL;
    memcpy(argv, path, plen);
    memcpy(argv + plen, arg, alen);
    a.size = sizeof(a);
    a.flags = LKL_SPAWN_F_CONSOLE;
    a.path = path;
    a.argv_buf = argv;
    a.argv_len = (lkl_u32)(plen + alen);
    a.argc = 2;
    e = ps5wl_core_ctl(LKL_CTL_SPAWN, &a);
    if (e != 0)
        return e;
    *out_errno = a.out_linux_errno;
    if (a.out_linux_errno != 0)
        return -a.out_linux_errno;
    if (a.out_pid <= 0)
        return -EIO;
    *out_pid = (unsigned)a.out_pid;
    return 0;
}

/* WAIT has NO timeout field. WNOHANG probes plus host monotonic sleep bound it. */
int ps5wl_probe_wait(unsigned pid, int *out_status, unsigned timeout_ms)
{
    const struct timespec nap = {0, 10000000};
    struct timespec now;
    unsigned long long deadline;

    if (pid == 0 || pid > 0x7fffffffU || out_status == NULL)
        return -EINVAL;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -errno;
    deadline = (unsigned long long)now.tv_sec * 1000 + (unsigned long long)now.tv_nsec / 1000000 + timeout_ms;
    for (;;) {
        struct lkl_ctl_wait_args a = {0};
        int e;

        a.size = sizeof(a);
        a.pid = (lkl_s32)pid;
        a.options = 1;                    /* Linux WNOHANG */
        e = ps5wl_core_ctl(LKL_CTL_WAIT, &a);
        if (e != 0)
            return e;
        if (a.out_linux_errno != 0)
            return -a.out_linux_errno;
        if (a.out_pid == (lkl_s32)pid) {
            *out_status = a.out_status;
            return 0;
        }
        if (a.out_pid != 0)
            return -EIO;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return -errno;
        if ((unsigned long long)now.tv_sec * 1000 + (unsigned long long)now.tv_nsec / 1000000 >= deadline)
            return -ETIMEDOUT;
        if (nanosleep(&nap, NULL) != 0 && errno != EINTR)
            return -errno;
    }
}

/* Read both independently polled rings; NUL terminate and reject truncation. */
int ps5wl_probe_console(char *out, unsigned cap)
{
    unsigned used = 0, which;

    if (out == NULL || cap < 2)
        return -EINVAL;
    out[0] = '\0';
    for (which = LKL_CONSOLE_READ_OUT; which <= LKL_CONSOLE_READ_ERR; which <<= 1) {
        for (;;) {
            struct lkl_ctl_console_args a = {0};
            int e;

            a.size = sizeof(a);
            a.flags = which;
            a.buf = out + used;
            a.buf_len = cap - used - 1;
            a.timeout_ms = 0;
            if (a.buf_len == 0)
                return -ENOSPC;
            e = ps5wl_core_ctl(LKL_CTL_CONSOLE, &a);
            if (e != 0)
                return e;
            if (a.out_len > a.buf_len)
                return -EIO;
            used += a.out_len;
            out[used] = '\0';
            if (a.out_len == 0)
                break;
        }
    }
    return (int)used;
}

/* out_status receives the raw Linux wait status (expected 7 << 8). */
int ps5wl_probe_spawn_sequence(const char *path, const char *arg, unsigned *out_pid,
                               int *out_errno, int *out_status, char *out, unsigned cap,
                               unsigned timeout_ms)
{
    unsigned pid;
    int status, e;

    if (out_pid == NULL || out_errno == NULL || out_status == NULL || out == NULL)
        return -EINVAL;
    *out_pid = 0;
    *out_status = 0;
    e = ps5wl_probe_spawn(path, arg, &pid, out_errno);
    if (e != 0)
        return e;
    *out_pid = pid;
    e = ps5wl_probe_wait(pid, &status, timeout_ms);
    if (e != 0)
        return e;
    *out_status = status;
    e = ps5wl_probe_console(out, cap);
    if (e < 0)
        return e;
    if ((status & 0x7f) != 0 || ((status >> 8) & 0xff) != 7 || strstr(out, "P3S: hello") == NULL)
        return -EIO;
    return 0;
}
