/* Host test of ps5/app/ps5wl_boot_root.c (capture of the ctl calls). */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int ops[16], nops, boot_rc, polls_until_stopped, state_polls;
static struct lkl_ctl_boot_args boot_seen;
static int disk_fd_open_in_boot;
static const char *log_text = "line one\nline two\nP3: DONE\n";
static unsigned log_pos;

#include "../ps5/app/ps5wl_boot_root.c"

int ps5wl_core_ctl(unsigned op, void *args)
{
    ops[nops++] = (int)op;
    if (op == LKL_CTL_BOOT) {
        boot_seen = *(struct lkl_ctl_boot_args *)args;
        disk_fd_open_in_boot = fcntl(boot_seen.disks[0].fd, F_GETFD) >= 0;
        return boot_rc;
    }
    if (op == LKL_CTL_STATE) {
        struct lkl_ctl_state_args *st = args;

        st->state = (boot_rc == 0 && state_polls++ < polls_until_stopped) ? LKL_STATE_RUNNING : LKL_STATE_HALTED;
        return 0;
    }
    assert(op == LKL_CTL_LOG_READ);
    {
        struct lkl_ctl_log_read_args *la = args;
        unsigned n = (unsigned)strlen(log_text) - log_pos;

        if (n > la->buf_len)
            n = la->buf_len > 5 ? 5 : la->buf_len;                    /* small chunks: the reader must loop */
        memcpy(la->buf, log_text + log_pos, n);
        log_pos += n;
        la->cursor = log_pos;
        la->out_len = n;
        return 0;
    }
}

int main(void)
{
    char dir[] = "build/ps5core-work/ps5rootXXXXXX";
    char img[300], buf[256];
    int fd;

    assert(mkdtemp(dir));
    snprintf(img, sizeof(img), "%s/root.img", dir);
    fd = open(img, O_CREAT | O_RDWR, 0600);
    assert(fd >= 0 && ftruncate(fd, 512 * 64) == 0);
    close(fd);

    /* L2: rw root + PID 1 = /sbin/init, one disk, ext4 root, 64 MiB default */
    state_polls = 0; polls_until_stopped = 1000;
    assert(ps5wl_probe_boot_root(img, 0, PS5WL_ROOT_INIT) == 0);
    assert(nops == 2 && ops[0] == LKL_CTL_BOOT && ops[1] == LKL_CTL_STATE);
    assert(boot_seen.size == sizeof(boot_seen) && boot_seen.ram_bytes == (64ull << 20));
    assert(boot_seen.flags == (LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS));
    assert(boot_seen.ndisks == 1 && boot_seen.disks[0].size == 512 * 64 && boot_seen.disks[0].flags == 0 && boot_seen.root_disk == 0 && !strcmp(boot_seen.root_fstype, "ext4"));
    assert(boot_seen.init_path && !strcmp(boot_seen.init_path, "/sbin/init"));
    assert(boot_seen.netdev == 0 && boot_seen.gpu_name[0] == 0 && boot_seen.snd_name[0] == 0 && boot_seen.nmounts == 0);
    assert(disk_fd_open_in_boot && fcntl(boot_seen.disks[0].fd, F_GETFD) < 0);              /* open during BOOT, closed afterwards */
    /* L1c-i: rw root, no init; L1b: ro root, no init (disk flagged read-only); L1a: disk only, read-only, no mount */
    assert(ps5wl_probe_boot_root(img, 32, PS5WL_ROOT_MOUNT_RW) == 0 && boot_seen.init_path == NULL && boot_seen.ram_bytes == (32ull << 20) && boot_seen.disks[0].flags == 0 &&
           (boot_seen.flags & LKL_BOOT_F_MOUNT_ROOT));
    assert(ps5wl_probe_boot_root(img, 8, PS5WL_ROOT_MOUNT_RO) == 0 && boot_seen.ram_bytes == (32ull << 20) && boot_seen.init_path == NULL &&
           boot_seen.disks[0].flags == LKL_BOOT_F_DISK_RO && (boot_seen.flags & LKL_BOOT_F_MOUNT_ROOT));
    assert(ps5wl_probe_boot_root(img, 64, PS5WL_ROOT_DISK_ONLY) == 0 && boot_seen.flags == 0 && boot_seen.init_path == NULL && boot_seen.disks[0].flags == LKL_BOOT_F_DISK_RO &&
           boot_seen.ndisks == 1);                                                          /* no root mount, no PID 1 */
    assert(ps5wl_probe_boot_root(img, 64, 9) == -EINVAL);
    /* errors: missing image, size not a multiple of 512, BOOT refused */
    nops = 0;
    assert(ps5wl_probe_boot_root("build/ps5core-work/nonexistent.img", 64, PS5WL_ROOT_INIT) == -ENOENT && nops == 0);
    assert(truncate(img, 1000) == 0);
    assert(ps5wl_probe_boot_root(img, 64, PS5WL_ROOT_INIT) == -EINVAL && nops == 0);
    assert(truncate(img, 512 * 64) == 0);
    boot_rc = -12;
    assert(ps5wl_probe_boot_root(img, 64, PS5WL_ROOT_INIT) == -12);
    boot_rc = 0;
    /* the log reader loops over small chunks and NUL-terminates */
    log_pos = 0;
    assert(ps5wl_probe_log(buf, sizeof(buf)) == (int)strlen(log_text) && !strcmp(buf, log_text));
    log_pos = 0;
    assert(ps5wl_probe_log(buf, 8) == 7 && buf[7] == 0);                                      /* capacity bound */
    assert(ps5wl_probe_log(buf, 1) == -EINVAL);
    /* wait_stopped: returns the state when PID 1 powered the guest off, or RUNNING at the deadline */
    state_polls = 0; polls_until_stopped = 3;
    assert(ps5wl_probe_wait_stopped(5000) == LKL_STATE_HALTED);
    state_polls = 0; polls_until_stopped = 1000;
    assert(ps5wl_probe_wait_stopped(200) == LKL_STATE_RUNNING);
    unlink(img);
    rmdir(dir);
    puts("ps5_boot_root_host: ok");
    return 0;
}
