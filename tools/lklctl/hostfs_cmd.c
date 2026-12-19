/*
 * hostfs_cmd.c - `lklctl host-fs {info|root PATH}` and `lklctl host-exec {info|probe FILE|loader FAMILY}`: the controller side of the host file tree and host programs
 * (docs/HOST_FS.md).  One JSON row per call, errno 0 = ok; a refused call is data for the VM test, not a tool failure.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "lkl_core_abi.h"
#include "lkl_host_exec.h"
#include "lkl_host_fs.h"
#include "hostfs_cmd.h"

static int ctl(int number, unsigned op, void *a)
{
    return (int)syscall(number, op, a) == -1 ? errno : 0;
}

static int fs_cmd(int number, int argc, char **argv)
{
    if (argc >= 1 && !strcmp(argv[0], "info")) {
        struct lkl_ctl_host_fs_info_args a;
        int err;

        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        err = ctl(number, LKL_CTL_HOST_FS_INFO, &a);
        printf("{\"operation\":\"host-fs-info\",\"errno\":%d,\"present\":%u,\"caps\":%u,\"calls\":%llu,\"errors\":%llu,\"bytes_read\":%llu,\"bytes_written\":%llu,"
               "\"backend\":\"%.15s\",\"root\":\"%.255s\"}\n", err, a.present, a.caps, (unsigned long long)a.calls, (unsigned long long)a.errors,
               (unsigned long long)a.bytes_read, (unsigned long long)a.bytes_written, a.backend, a.root);
        return 0;
    }
    if (argc >= 1 && !strcmp(argv[0], "root")) {
        struct lkl_ctl_host_fs_root_args a;
        int err;

        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        if (argc >= 2) {
            if (strlen(argv[1]) >= sizeof(a.root)) {
                fprintf(stderr, "host-fs root: path too long\n");
                return 2;
            }
            strcpy(a.root, argv[1]);
        }
        err = ctl(number, LKL_CTL_HOST_FS_ROOT, &a);
        printf("{\"operation\":\"host-fs-root\",\"errno\":%d}\n", err);
        return 0;
    }
    fprintf(stderr, "usage: lklctl host-fs {info|root [PATH]}\n");
    return 2;
}

static int exec_cmd(int number, int argc, char **argv)
{
    if (argc >= 1 && !strcmp(argv[0], "info")) {
        struct lkl_ctl_host_exec_info_args a;
        int err;

        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        err = ctl(number, LKL_CTL_HOST_EXEC_INFO, &a);
        printf("{\"operation\":\"host-exec-info\",\"errno\":%d,\"present\":%u,\"caps\":%u,\"family\":%u,\"active_family\":%u,\"starts\":%llu,\"refused\":%llu,"
               "\"failed\":%llu,\"exits\":%llu}\n", err, a.present, a.caps, a.family, a.active_family, (unsigned long long)a.starts, (unsigned long long)a.refused,
               (unsigned long long)a.failed, (unsigned long long)a.exits);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[0], "probe")) {
        struct lkl_ctl_host_exec_probe_args a;
        int fd = open(argv[1], O_RDONLY), err;
        ssize_t n;

        if (fd < 0) {
            perror(argv[1]);
            return 1;
        }
        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        n = read(fd, a.hdr, sizeof(a.hdr));
        close(fd);
        a.len = n < 0 ? 0 : (unsigned)n;
        err = ctl(number, LKL_CTL_HOST_EXEC_PROBE, &a);
        printf("{\"operation\":\"host-exec-probe\",\"errno\":%d,\"result\":%u}\n", err, a.result);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[0], "loader")) {
        struct lkl_ctl_host_exec_loader_args a;
        int err;

        memset(&a, 0, sizeof(a));
        a.size = sizeof(a);
        a.family = (unsigned)strtoul(argv[1], NULL, 0);
        err = ctl(number, LKL_CTL_HOST_EXEC_LOADER, &a);
        printf("{\"operation\":\"host-exec-loader\",\"errno\":%d,\"prev\":%u}\n", err, a.prev);
        return 0;
    }
    fprintf(stderr, "usage: lklctl host-exec {info|probe FILE|loader FAMILY}\n");
    return 2;
}

int hostfs_cmd(int ctl_number, const char *which, int argc, char **argv)
{
    return !strcmp(which, "host-fs") ? fs_cmd(ctl_number, argc, argv) : exec_cmd(ctl_number, argc, argv);
}
