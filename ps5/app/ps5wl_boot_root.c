/*
 * ps5wl_boot_root.c - P3 in-app BOOT of a REAL root disk image (docs/ps5_p3/rootfs.md: an ext4 image with a static /sbin/init), same contract as ps5wl_boot_bare.c: runs in the foreground
 * app after stage 5 CONTROL|ATTACH on a core the plain payload INIT'd and PREPAREd; ps5wl_core_ctl(op, args) = syscall(210, ...) -> 0 or -errno; nothing here creates a process or thread
 * (BOOT creates kthreads inside the payload's kproc; Linux processes are forked by the kproc's spawn kthread).
 *
 *   ps5wl_probe_boot_root(path, mib, mode)        fstat the image (size must be a multiple of 512), LKL_CTL_BOOT with one disk (the open descriptor; BOOT finstalls its own reference), then
 *                                                 STATE, expects RUNNING.  mode = the ladder rung of docs/ps5_p3/blk_readiness.md:
 *                                                   PS5WL_ROOT_DISK_ONLY (0)  L1a: disk added READ-ONLY, no root mount, no init (the guest only probes the device)
 *                                                   PS5WL_ROOT_MOUNT_RO  (1)  L1b: read-only ext4 root mount, no init (no process)
 *                                                   PS5WL_ROOT_MOUNT_RW  (2)  L1c-i: read-write root mount of a SCRATCH COPY, no init
 *                                                   PS5WL_ROOT_INIT      (3)  L2: read-write root + init_path "/sbin/init": PID 1 = the static ELF, the first Linux user process
 *                                                 EARLY_MOUNTS is set whenever the root is mounted; rw modes open O_RDWR, ro modes O_RDONLY.
 *   ps5wl_probe_log(out, cap)                     reads the kernel log ring (LKL_CTL_LOG_READ, from the start) into `out` (NUL terminated, at most cap-1 bytes); returns the byte count
 *                                                 or -errno.  The caller prints it (the app's body.log): the lines `P3: ... ok` of /sbin/init and the kernel's mount messages are in it.
 *   ps5wl_probe_wait_stopped(ms)                  polls STATE every 100 ms until the core is not RUNNING or `ms` elapsed; returns the last state (LKL_STATE_*) or -errno.  NOTE (FreeBSD-tier
 *                                                 reference run): after PID 1's reboot(POWER_OFF) the core stays RUNNING; wait for the `P3: DONE` line in the log (ps5wl_probe_log)
 *                                                 with a deadline instead, then HALT.
 *   HALT/DETACH: ps5wl_probe_halt() of ps5wl_boot_bare.c.
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "lkl_core_abi.h"

extern int ps5wl_core_ctl(unsigned op, void *args);

#define PS5WL_ROOT_DISK_ONLY 0
#define PS5WL_ROOT_MOUNT_RO  1
#define PS5WL_ROOT_MOUNT_RW  2
#define PS5WL_ROOT_INIT      3

static struct lkl_ctl_boot_args root_args;

int ps5wl_probe_boot_root(const char *path, unsigned ram_mib, int mode)
{
    struct lkl_ctl_state_args st;
    struct stat sb;
    int fd, e, read_only;

    if (ram_mib == 0)
        ram_mib = 64;
    if (ram_mib < 32)
        ram_mib = 32;
    if (mode < PS5WL_ROOT_DISK_ONLY || mode > PS5WL_ROOT_INIT)
        return -EINVAL;
    read_only = mode <= PS5WL_ROOT_MOUNT_RO;
    fd = open(path, read_only ? O_RDONLY : O_RDWR);
    if (fd < 0)
        return -errno;
    if (fstat(fd, &sb) != 0) {
        e = -errno;
        goto out;
    }
    if (sb.st_size <= 0 || (sb.st_size & 511) != 0) {
        e = -EINVAL;
        goto out;
    }
    memset(&root_args, 0, sizeof(root_args));
    root_args.size = sizeof(root_args);
    root_args.flags = mode == PS5WL_ROOT_DISK_ONLY ? 0 : (LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS);
    root_args.ram_bytes = (lkl_u64)ram_mib << 20;
    root_args.cmdline = "loglevel=7 printk.devkmsg=on";    /* devkmsg=on: the default ratelimit drops most of the P3 /dev/kmsg lines from the log ring (FreeBSD-tier reference run: docs/ps5_p3/reference_freebsd.md) */
    root_args.init_path = mode == PS5WL_ROOT_INIT ? "/sbin/init" : NULL;
    root_args.ndisks = 1;
    root_args.disks[0].fd = fd;
    root_args.disks[0].size = (lkl_u64)sb.st_size;
    root_args.disks[0].flags = read_only ? LKL_BOOT_F_DISK_RO : 0;
    root_args.root_disk = 0;
    root_args.root_fstype = "ext4";
    e = ps5wl_core_ctl(LKL_CTL_BOOT, &root_args);
    if (e != 0)
        goto out;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    e = ps5wl_core_ctl(LKL_CTL_STATE, &st);
    if (e == 0 && st.state != LKL_STATE_RUNNING)
        e = -EIO;
out:
    close(fd);
    return e;
}

int ps5wl_probe_log(char *out, unsigned cap)
{
    struct lkl_ctl_log_read_args la;
    unsigned have = 0;
    lkl_u64 cursor = 0;

    if (cap < 2)
        return -EINVAL;
    for (;;) {
        int e;

        memset(&la, 0, sizeof(la));
        la.size = sizeof(la);
        la.buf = out + have;
        la.buf_len = cap - 1 - have;
        la.cursor = cursor;
        if (la.buf_len == 0)
            break;
        e = ps5wl_core_ctl(LKL_CTL_LOG_READ, &la);
        if (e != 0)
            return e;
        cursor = la.cursor;
        if (la.out_len == 0)
            break;
        have += la.out_len;
    }
    out[have] = 0;
    return (int)have;
}

int ps5wl_probe_wait_stopped(unsigned ms)
{
    struct lkl_ctl_state_args st;
    unsigned waited;

    for (waited = 0;; waited += 100) {
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        int e;

        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        e = ps5wl_core_ctl(LKL_CTL_STATE, &st);
        if (e != 0)
            return e;
        if (st.state != LKL_STATE_RUNNING || waited >= ms)
            return (int)st.state;
        nanosleep(&ts, NULL);
    }
}
