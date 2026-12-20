/* Host test of ps5/app/ps5wl_boot_core.c: the in-app BOOT recipe fills the core's BOOT and BRIDGE args the way the PS5 rules need (the file is included, ps5wl_core_ctl is a capture). */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int ops[4], nops, boot_rc, bridge_rc, fds_open_at_boot;
static int stripe_seen_fds[32];
static unsigned stripe_seen_count;
static struct lkl_ctl_boot_args boot_seen;
static struct lkl_ctl_bridge_args bridge_seen;
static char cmdline_seen[767], init_seen[32], boot_img_path_seen[300];
static const char *expected_gpu_dir, *expected_snd_dir, *expected_wl_dir;

static int same_directory(int fd, const char *path)
{
    struct stat actual, expected;
    int reference = open(path, O_RDONLY | O_DIRECTORY);
    assert(reference >= 0);
    assert(fstat(fd, &actual) == 0 && fstat(reference, &expected) == 0);
    close(reference);
    return actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino;
}

static int report_smp;

#define PS5WL_BOOT_RECIPE_TEST 1
static int direct_refused, disk_fl_seen[16];                /* LKL_BOOT_MAX_DISKS is declared by the included recipe */
void ps5wl_boot_disk_log(const char *fmt, ...)
{
    if (strstr(fmt, "O_DIRECT open refused"))
        direct_refused++;
}

#include "../ps5/app/ps5wl_boot_core.c"

int ps5wl_core_ctl(unsigned op, void *args)
{
    if (op == LKL_CTL_SNAPSHOT) {
        struct lkl_ctl_snapshot_args *snap = args;
        lkl_u32 *hdr = snap->buf;

        assert(snap->kind == LKL_SNAP_LEASE && snap->reserved[0] == LKL_SNAPF_LEASE_CPUS);
        snap->out_len = report_smp ? sizeof(struct lkl_snap_lease_with_bind) :
            __builtin_offsetof(struct lkl_snap_lease, cpu_acct);
        hdr[0] = snap->out_len;
        hdr[1] = LKL_SNAP_LEASE_VERSION;
        return 0;
    }
    ops[nops++] = (int)op;
    if (op == LKL_CTL_BOOT) {
        boot_seen = *(struct lkl_ctl_boot_args *)args;
        strcpy(cmdline_seen, boot_seen.cmdline);
        strcpy(init_seen, boot_seen.init_path);
        for (unsigned i = 0; i < boot_seen.ndisks; i++)
            assert(fcntl(boot_seen.disks[i].fd, F_GETFD) >= 0);
        for (unsigned i = 0; i < boot_seen.ndisks; i++)
            disk_fl_seen[i] = fcntl(boot_seen.disks[i].fd, F_GETFL);
        stripe_seen_count = 0;
        for (unsigned i = 0; i < boot_seen.ndisks; i++)
            if (boot_seen.disks[i].flags & LKL_BOOT_F_DISK_STRIPED)
                for (unsigned s = 0; s < boot_seen.disks[i].stripe_set_count; s++)
                    for (unsigned p = 0; p < boot_seen.disks[i].stripe_sets[s].part_count; p++) {
                        int fd = boot_seen.disks[i].stripe_sets[s].fds[p];
                        assert(stripe_seen_count < 32 && fcntl(fd, F_GETFD) >= 0);
                        stripe_seen_fds[stripe_seen_count++] = fd;
                    }
        assert(fcntl(boot_seen.gpu_dirfd, F_GETFD) >= 0 && fcntl(boot_seen.snd_dirfd, F_GETFD) >= 0 && fcntl(boot_seen.gpu_wl_dirfd, F_GETFD) >= 0);
        if (expected_gpu_dir) {
            assert(same_directory(boot_seen.gpu_dirfd, expected_gpu_dir));
            assert(same_directory(boot_seen.snd_dirfd, expected_snd_dir));
            assert(same_directory(boot_seen.gpu_wl_dirfd, expected_wl_dir));
        }
        char fd_path[64];
        assert(snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d",
                        boot_seen.disks[0].fd) > 0);
        ssize_t length = readlink(fd_path, boot_img_path_seen,
                                  sizeof(boot_img_path_seen) - 1);
        assert(length > 0);
        boot_img_path_seen[length] = '\0';
        fds_open_at_boot = boot_seen.disks[0].fd;
        return boot_rc;
    }
    assert(op == LKL_CTL_BRIDGE);
    bridge_seen = *(struct lkl_ctl_bridge_args *)args;
    assert(fcntl(bridge_seen.dirfd, F_GETFD) >= 0);
    if (expected_wl_dir)
        assert(same_directory(bridge_seen.dirfd, expected_wl_dir));
    return bridge_rc;
}

static void test_session_config(const char *dir, const char *img)
{
    char cfg[300], pulse[300], images[3][300];
    FILE *f;
    uint64_t ram_bytes;
    static const char compat_cmdline[] =
        "loglevel=7 printk.devkmsg=on vkms.disable=1 snd_aloop.enable=0 console=ttyLKL0 console=tty0";

    snprintf(cfg, sizeof(cfg), "%s/session.cfg", dir);
    snprintf(pulse, sizeof(pulse), "%s/pulse", dir);
    assert(mkdir(pulse, 0700) == 0);
    for (unsigned i = 0; i < 3; i++) {
        snprintf(images[i], sizeof(images[i]), "%s/disk%u.img", dir, i + 1);
        int fd = open(images[i], O_CREAT | O_RDWR, 0600);
        assert(fd >= 0 && ftruncate(fd, (i + 2) * 8192) == 0);
        close(fd);
    }
    assert(unsetenv("PS5WL_SOCK_DIR") == 0);
    assert(unsetenv("PS5WL_LKL_ROOT_OPTS") == 0);
    assert(unsetenv("PS5WL_LKL_PART") == 0);
    assert(unsetenv("PS5WL_LKL_RAM_MIB") == 0);
    assert(unsetenv("PS5WL_CPUS") == 0);

    /* Independent full wire baseline, ignoring only live FD and string addresses. */
    assert(setenv("PS5WL_RUNTIME_DIR", dir, 1) == 0);
    expected_gpu_dir = expected_wl_dir = dir;
    expected_snd_dir = pulse;
    nops = 0;
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(!strcmp(cmdline_seen, compat_cmdline) && !strcmp(init_seen, "/sbin/init"));
    struct lkl_ctl_boot_args legacy;
    memset(&legacy, 0, sizeof(legacy));
    legacy.size = sizeof(legacy);
    legacy.flags = 0x653;
    legacy.ram_bytes = (lkl_u64)PS5WL_BOOT_DEFAULT_RAM_MIB << 20;
    legacy.cmdline = boot_seen.cmdline;
    legacy.init_path = boot_seen.init_path;
    legacy.ndisks = 1;
    legacy.disks[0].fd = boot_seen.disks[0].fd;
    legacy.disks[0].size = 51200;
    legacy.netdev = 1;
    legacy.netdev_ipv4[0] = 10; legacy.netdev_ipv4[2] = 2; legacy.netdev_ipv4[3] = 15;
    legacy.gpu_region_mib = 4096;
    legacy.gpu_scanout_w = 1920; legacy.gpu_scanout_h = 1080; legacy.gpu_scanout_hz = 60;
    legacy.gpu_dirfd = boot_seen.gpu_dirfd;
    legacy.gpu_wl_dirfd = boot_seen.gpu_wl_dirfd;
    legacy.snd_dirfd = boot_seen.snd_dirfd;
    strcpy(legacy.gpu_name, "ps5wl-gpu-0");
    strcpy(legacy.gpu_wl_name, "wayland-0");
    strcpy(legacy.snd_name, "native");
    assert(memcmp(&legacy, &boot_seen, sizeof(legacy)) == 0);
    assert(unsetenv("PS5WL_RUNTIME_DIR") == 0);
    assert(unsetenv("PS5WL_LKL_ROOT_IMG") == 0);
    assert(setenv("PS5WL_SESSION_CONFIG", cfg, 1) == 0);

    f = fopen(cfg, "w"); assert(f);
    fprintf(f, "disk.0=%s:ro\ndisk.1=%s:ro\ndisk.2=%s\ndisk.3=%s\nroot.fstype=squashfs\n"
               "cmdline.extra=inneros.config_raw=/dev/vdb inneros.result_raw=/dev/vdd\n"
               "sock.dir=%s\ngpu.region_mib=2048\nram.mib=512\nram.boot_slack_mib=32\n",
            img, images[0], images[1], images[2], dir);
    assert(fclose(f) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(1024) == 0 && nops == 2);
    assert(boot_seen.ndisks == 4 && boot_seen.root_disk == 0 && boot_seen.root_part == 0);
    assert(!strcmp(boot_seen.root_fstype, "squashfs") && boot_seen.gpu_region_mib == 2048);
    assert(boot_seen.ram_bytes == (512ULL << 20));
    assert(boot_seen.disks[0].flags == LKL_BOOT_F_DISK_RO && boot_seen.disks[1].flags == LKL_BOOT_F_DISK_RO);
    assert(boot_seen.disks[2].flags == 0 && boot_seen.disks[3].flags == 0);
    assert(strstr(cmdline_seen, " inneros.config_raw=/dev/vdb inneros.result_raw=/dev/vdd"));
    for (unsigned i = 0; i < 4; i++) assert(fcntl(boot_seen.disks[i].fd, F_GETFD) < 0);

    f = fopen(cfg, "a"); assert(f);
    assert(fputs("boot.lease_watchdog_ms=2500\n", f) >= 0);
    assert(fclose(f) == 0);
    nops = 0;
    assert(setenv("PS5WL_CPUS", "4", 1) == 0);
    assert(ps5wl_session_boot_core(1024) == -EINVAL && nops == 0);
    assert(setenv("PS5WL_CPUS", "", 1) == 0);
    assert(ps5wl_session_boot_core(1024) == -EINVAL && nops == 0);
    assert(setenv("PS5WL_CPUS", "all", 1) == 0);
    report_smp = 1;
    assert(ps5wl_session_boot_core(1024) == 0 && nops == 2);
    assert(boot_seen.ncpus == 0 && boot_seen.lease_watchdog_ms == 2500);
    assert(boot_seen.flags & LKL_BOOT_F_PS5_CPUS_ALL);
    assert(!(boot_seen.flags & (LKL_BOOT_F_FASTIDENT | LKL_BOOT_F_FASTFUTEX)));
    nops = 0;
    assert(setenv("PS5WL_CPUS", "game", 1) == 0);
    assert(ps5wl_session_boot_core(1024) == 0 && nops == 2);
    assert(boot_seen.ncpus == 0 && !(boot_seen.flags & LKL_BOOT_F_PS5_CPUS_ALL));
    report_smp = 0;

    f = fopen(cfg, "w"); assert(f);
    fprintf(f, "disk.0=%s:swap\ndisk.1=%s:grow\nroot.disk=1\nroot.part=1\n"
               "root.opts=errors=remount-ro\nsock.dir=%s\nram.boot_slack_mib=64\n",
            images[0], img, dir);
    assert(fclose(f) == 0);
    assert(setenv("PS5WL_LKL_PART", "2", 1) == 0);
    nops = 0; direct_refused = 0;
    assert(ps5wl_session_boot_core(1024) == 0 && nops == 2);
    assert(boot_seen.root_disk == 1 && boot_seen.root_part == 2 && boot_seen.ndisks == 2);
    assert(boot_seen.disks[0].flags == LKL_BOOT_F_DISK_SWAP && boot_seen.disks[1].flags == LKL_BOOT_F_DISK_GROW);
    assert(!strcmp(boot_seen.root_opts, "errors=remount-ro") && boot_seen.root_fstype == NULL);
    assert(boot_seen.ram_bytes == (960ULL << 20));
    assert(ps5wl_session_guest_ram_bytes(1024, &ram_bytes) == 0 && ram_bytes == boot_seen.ram_bytes);
    assert(unsetenv("PS5WL_LKL_PART") == 0);

    /* Disk images open O_DIRECT (a filesystem that refuses it falls back to buffered and says so); `io.direct=0` and PS5WL_DISK_DIRECT=0 turn it off.  A swap disk adds zswap.enabled=0 (zswap is off by default) and sysctl.vm.page-cluster=5 (swap-in read-ahead) and virtio_blk.read_ahead_kb=128 (disk read-ahead) to the command line and nothing else. */
    assert(strstr(cmdline_seen, " zswap.enabled=0") && strstr(cmdline_seen, " sysctl.vm.page-cluster=5") && strstr(cmdline_seen, " virtio_blk.read_ahead_kb=128") && !strstr(cmdline_seen, "sysctl.vm.page-cluster=5 sysctl"));
    assert(((disk_fl_seen[0] & O_DIRECT) != 0 && ((disk_fl_seen[1] & O_DIRECT) != 0)) || direct_refused > 0);
    for (unsigned variant = 1; variant < 3; variant++) {
        f = fopen(cfg, "w"); assert(f);
        fprintf(f, "disk.0=%s:swap\ndisk.1=%s:grow\nroot.disk=1\nroot.part=1\nsock.dir=%s\n%s",
                images[0], img, dir, variant == 1 ? "io.direct=0\n" : "");
        assert(fclose(f) == 0);
        if (variant == 2) assert(setenv("PS5WL_DISK_DIRECT", "0", 1) == 0);
        nops = 0; direct_refused = 0;
        assert(ps5wl_session_boot_core(1024) == 0 && nops == 2);
        assert(!(disk_fl_seen[0] & O_DIRECT) && !(disk_fl_seen[1] & O_DIRECT) && direct_refused == 0);
        if (variant == 2) assert(unsetenv("PS5WL_DISK_DIRECT") == 0);
    }
    f = fopen(cfg, "w"); assert(f);
    fprintf(f, "disk.0=%s:swap\ndisk.1=%s:grow\nroot.disk=1\nroot.part=1\nsock.dir=%s\nio.direct=1\n", images[0], img, dir);
    assert(fclose(f) == 0);
    assert(setenv("PS5WL_DISK_DIRECT", "0", 1) == 0);        /* the environment wins over the config */
    nops = 0;
    assert(ps5wl_session_boot_core(1024) == 0 && !(disk_fl_seen[0] & O_DIRECT));
    assert(unsetenv("PS5WL_DISK_DIRECT") == 0);

    /* zswap: off by default (an explicit zswap.enabled=0 with a swap disk), on with `swap.zswap=1` in the session config or PS5WL_ZSWAP=1, the environment wins over the config,
     * nothing added without a swap disk, and never next to the operator's own zswap setting */
    for (unsigned variant = 0; variant < 6; variant++) {
        f = fopen(cfg, "w"); assert(f);
        if (variant == 3)
            fprintf(f, "disk.0=%s\nsock.dir=%s\n", img, dir);                       /* no swap disk */
        else
            fprintf(f, "disk.0=%s:swap\ndisk.1=%s:grow\nroot.disk=1\nroot.part=1\nsock.dir=%s\n%s%s", images[0], img, dir,
                    variant == 2 ? "cmdline.extra=zswap.max_pool_percent=35\n" : "", variant == 1 || variant == 5 ? "swap.zswap=1\n" : "");
        assert(fclose(f) == 0);
        if (variant == 4) assert(setenv("PS5WL_ZSWAP", "1", 1) == 0);
        if (variant == 5) assert(setenv("PS5WL_ZSWAP", "0", 1) == 0);
        nops = 0;
        assert(ps5wl_session_boot_core(variant == 3 ? 0 : 1024) == 0 && nops == 2);
        if (variant == 0 || variant == 5) assert(strstr(cmdline_seen, " zswap.enabled=0") && !strstr(cmdline_seen, "zswap.enabled=1"));
        else if (variant == 1 || variant == 4) assert(strstr(cmdline_seen, " zswap.enabled=1") && !strstr(cmdline_seen, "zswap.enabled=0"));
        else assert(!strstr(cmdline_seen, "zswap.enabled"));
        if (variant == 2) assert(strstr(cmdline_seen, "zswap.max_pool_percent=35"));
        if (variant == 3) assert(!strcmp(cmdline_seen, compat_cmdline));
        if (variant >= 4) assert(unsetenv("PS5WL_ZSWAP") == 0);
    }

    /* swap-in read-ahead: sysctl.vm.page-cluster=5 with a swap disk, PS5WL_PAGE_CLUSTER=N overrides it, the operator's own page-cluster setting wins, nothing without a swap disk */
    for (unsigned variant = 0; variant < 4; variant++) {
        f = fopen(cfg, "w"); assert(f);
        if (variant == 3)
            fprintf(f, "disk.0=%s\nsock.dir=%s\n", img, dir);
        else
            fprintf(f, "disk.0=%s:swap\ndisk.1=%s:grow\nroot.disk=1\nroot.part=1\nsock.dir=%s\n%s", images[0], img, dir,
                    variant == 2 ? "cmdline.extra=sysctl.vm.page-cluster=2\n" : "");
        assert(fclose(f) == 0);
        if (variant == 1) assert(setenv("PS5WL_PAGE_CLUSTER", "3", 1) == 0);
        nops = 0;
        assert(ps5wl_session_boot_core(variant == 3 ? 0 : 1024) == 0 && nops == 2);
        if (variant == 0) assert(strstr(cmdline_seen, " sysctl.vm.page-cluster=5") && !strstr(cmdline_seen, "page-cluster=3"));
        if (variant == 1) assert(strstr(cmdline_seen, " sysctl.vm.page-cluster=3") && !strstr(cmdline_seen, "page-cluster=5"));
        if (variant == 2) assert(strstr(cmdline_seen, "sysctl.vm.page-cluster=2") && !strstr(cmdline_seen, "page-cluster=5") && !strstr(cmdline_seen, "page-cluster=3"));
        if (variant == 3) assert(!strstr(cmdline_seen, "page-cluster"));
        if (variant == 1) assert(unsetenv("PS5WL_PAGE_CLUSTER") == 0);
    }

    /* disk read-ahead: virtio_blk.read_ahead_kb=128 with a swap disk, PS5WL_READ_AHEAD_KB=N overrides it, the operator's own read_ahead_kb wins, nothing without a swap disk */
    for (unsigned variant = 0; variant < 4; variant++) {
        f = fopen(cfg, "w"); assert(f);
        if (variant == 3)
            fprintf(f, "disk.0=%s\nsock.dir=%s\n", img, dir);
        else
            fprintf(f, "disk.0=%s:swap\ndisk.1=%s:grow\nroot.disk=1\nroot.part=1\nsock.dir=%s\n%s", images[0], img, dir,
                    variant == 2 ? "cmdline.extra=virtio_blk.read_ahead_kb=512\n" : "");
        assert(fclose(f) == 0);
        if (variant == 1) assert(setenv("PS5WL_READ_AHEAD_KB", "32", 1) == 0);
        nops = 0;
        assert(ps5wl_session_boot_core(variant == 3 ? 0 : 1024) == 0 && nops == 2);
        if (variant == 0) assert(strstr(cmdline_seen, " virtio_blk.read_ahead_kb=128") && !strstr(cmdline_seen, "read_ahead_kb=32"));
        if (variant == 1) assert(strstr(cmdline_seen, " virtio_blk.read_ahead_kb=32") && !strstr(cmdline_seen, "read_ahead_kb=128"));
        if (variant == 2) assert(strstr(cmdline_seen, "virtio_blk.read_ahead_kb=512") && !strstr(cmdline_seen, "read_ahead_kb=128") && !strstr(cmdline_seen, "read_ahead_kb=32"));
        if (variant == 3) assert(!strstr(cmdline_seen, "read_ahead_kb"));
        if (variant == 1) assert(unsetenv("PS5WL_READ_AHEAD_KB") == 0);
    }

    f = fopen(cfg, "w"); assert(f);
    fprintf(f, "disk.0=%s\nsock.dir=%s\nnewroot=/newroot\n"
               "xmount.0=0x401|0|/root/deploy/.ostree.cfs|erofs|/cfsroot-lower|\n"
               "xmount.1=0x401|0|overlay|overlay|/newroot|lowerdir=/cfsroot-lower::/root/ostree/repo/objects,redirect_dir=on,metacopy=on\n"
               "xmount.2=0256|0|/root/deploy/etc||/newroot/etc|\n"
               "xmount.3=0x100|0|/root/var||/newroot/var|\n"
               "xmount.4=0x100|0|/root||/newroot/sysroot|\ncmdline.extra=ostree=/ostree/boot.0\n",
            img, dir);
    assert(fclose(f) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(!strcmp(boot_seen.newroot, "/newroot") && boot_seen.nxmounts == 5);
    assert(!strcmp(boot_seen.xmounts[0].fstype, "erofs") && boot_seen.xmounts[0].flags == 0x401);
    assert(strstr(boot_seen.xmounts[1].options, "redirect_dir=on,metacopy=on"));
    assert(!strcmp(boot_seen.xmounts[2].source, "/root/deploy/etc") && !boot_seen.xmounts[2].fstype);
    assert(boot_seen.xmounts[2].flags == LKL_BOOT_XMOUNT_F_BIND);
    assert(!strcmp(boot_seen.xmounts[3].path, "/newroot/var"));
    assert(!strcmp(boot_seen.xmounts[4].path, "/newroot/sysroot"));

    for (unsigned excess = 0; excess < 2; excess++) {
        f = fopen(cfg, "w"); assert(f);
        fprintf(f, "disk.0=%s\nsock.dir=%s\ncmdline.extra=", img, dir);
        for (unsigned i = 0; i < 766 - sizeof(compat_cmdline) + excess; i++) assert(fputc('x', f) == 'x');
        assert(fclose(f) == 0);
        nops = 0;
        assert(ps5wl_session_boot_core(0) == (excess ? -E2BIG : 0));
        assert(excess ? nops == 0 : nops == 2 && strlen(cmdline_seen) == 766);
    }
    assert(unsetenv("PS5WL_SESSION_CONFIG") == 0);
    expected_gpu_dir = expected_snd_dir = expected_wl_dir = NULL;
    assert(unlink(cfg) == 0 && rmdir(pulse) == 0);
    for (unsigned i = 0; i < 3; i++) assert(unlink(images[i]) == 0);
}

static void test_striped_recipe(const char *dir)
{
    char cfg[300], paths[16][400];
    char *absolute = realpath(dir, NULL);
    FILE *f;

    assert(absolute);
    snprintf(cfg, sizeof(cfg), "%s/striped.cfg", dir);
    for (unsigned i = 0; i < 16; i++) {
        snprintf(paths[i], sizeof(paths[i]), "%s/stripe-%u.img", absolute, i);
        int fd = open(paths[i], O_CREAT | O_EXCL | O_RDWR, 0600);
        assert(fd >= 0 && ftruncate(fd, i < 8 ? 65536 : 262144) == 0);
        close(fd);
    }
    f = fopen(cfg, "w");
    assert(f);
    assert(fputs("disk.0=524288/65536@", f) >= 0);
    for (unsigned i = 0; i < 16; i++) {
        if (i == 8)
            assert(fputs("+2097152/262144@", f) >= 0);
        else if (i)
            assert(fputc('|', f) == '|');
        assert(fputs(paths[i], f) >= 0);
    }
    assert(fputs(":grow:stripe1\n", f) >= 0 && fclose(f) == 0);
    assert(setenv("PS5WL_SESSION_CONFIG", cfg, 1) == 0);
    assert(setenv("PS5WL_SOCK_DIR", dir, 1) == 0);
    assert(setenv("PS5WL_LKL_ROOT_IMG", "/nonexistent/legacy-override.img", 1) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(stripe_seen_count == 16);
    assert(boot_seen.disks[0].flags == (LKL_BOOT_F_DISK_GROW | LKL_BOOT_F_DISK_STRIPED));
    assert(boot_seen.disks[0].size == 524288 + 2097152);
    assert(boot_seen.disks[0].stripe_set_count == 2);
    assert(boot_seen.disks[0].stripe_sets[0].stripe_bytes == 65536);
    assert(boot_seen.disks[0].stripe_sets[1].stripe_bytes == 262144);
    for (unsigned i = 0; i < stripe_seen_count; i++)
        assert(fcntl(stripe_seen_fds[i], F_GETFD) < 0);
    assert(truncate(paths[9], 65536) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(0) == -EINVAL && nops == 0);
    assert(unsetenv("PS5WL_SESSION_CONFIG") == 0);
    assert(unsetenv("PS5WL_LKL_ROOT_IMG") == 0);
    assert(unlink(cfg) == 0);
    for (unsigned i = 0; i < 16; i++)
        assert(unlink(paths[i]) == 0);
    free(absolute);
}

/* A striped set takes a part count from that of the 8 GiB layout (8 parts for 17 GiB) to that of the 2 GiB layout (9 parts), no other: disk_stripe_v2. */
static void test_striped_part_layouts(const char *dir)
{
    static const struct { unsigned parts; int ok; } cases[] = { { 8, 1 }, { 9, 1 }, { 7, 0 }, { 10, 0 } };    /* 17 GiB: 8 parts (8 GiB layout) or 9 (2 GiB layout); a part count is refused outside that range */
    const unsigned long long size = 17ull << 30, unit = 1048576, stripes = size / unit;
    char cfg[300], paths[10][400];
    char *absolute = realpath(dir, NULL);
    FILE *f;

    assert(absolute);
    snprintf(cfg, sizeof(cfg), "%s/layouts.cfg", dir);
    for (unsigned c = 0; c < sizeof(cases) / sizeof(*cases); c++) {
        const unsigned parts = cases[c].parts;

        for (unsigned i = 0; i < parts; i++) {
            snprintf(paths[i], sizeof(paths[i]), "%s/layout-%u.img", absolute, i);
            int fd = open(paths[i], O_CREAT | O_TRUNC | O_RDWR, 0600);
            assert(fd >= 0 && ftruncate(fd, (off_t)((stripes / parts + (i < stripes % parts)) * unit)) == 0);      /* sparse */
            close(fd);
        }
        f = fopen(cfg, "w");
        assert(f);
        fprintf(f, "disk.0=%llu/%llu@", size, unit);
        for (unsigned i = 0; i < parts; i++)
            fprintf(f, "%s%s", i ? "|" : "", paths[i]);
        assert(fputs(":grow:stripe1\n", f) >= 0 && fclose(f) == 0);
        assert(setenv("PS5WL_SESSION_CONFIG", cfg, 1) == 0);
        assert(setenv("PS5WL_SOCK_DIR", dir, 1) == 0);
        assert(setenv("PS5WL_LKL_ROOT_IMG", "/nonexistent/legacy-override.img", 1) == 0);
        nops = 0;
        if (cases[c].ok) {
            assert(ps5wl_session_boot_core(0) == 0 && nops == 2 && stripe_seen_count == parts);
            assert(boot_seen.disks[0].stripe_sets[0].part_count == parts && boot_seen.disks[0].size == size);
        } else {
            assert(ps5wl_session_boot_core(0) == -EINVAL && nops == 0);
        }
        for (unsigned i = 0; i < parts; i++)
            assert(unlink(paths[i]) == 0);
    }
    /* More part files than the BFS map cache holds (LKL_BOOT_STRIPE_MAX_FILES): refused loudly at BOOT, before any file is opened, even though 121 is a valid count for 242 GiB. */
    f = fopen(cfg, "w");
    assert(f);
    fprintf(f, "disk.0=%llu/%llu@", 242ull << 30, unit);
    for (unsigned i = 0; i < 121; i++)
        fprintf(f, "%s/nonexistent/part-%u.img", i ? "|" : "", i);
    assert(fputs(":grow:stripe1\n", f) >= 0 && fclose(f) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(0) == -E2BIG && nops == 0);
    assert(unsetenv("PS5WL_SESSION_CONFIG") == 0);
    assert(unsetenv("PS5WL_LKL_ROOT_IMG") == 0);
    assert(unlink(cfg) == 0);
    free(absolute);
}

/* The BOOT reserve of a donation (ps5wl_boot_core.c guest_ram_bytes): the build's ceiling, or max(96 MiB, 1/64 of the donation) when that is less; none without a build reserve. */
static unsigned sized_reserve(unsigned donated_mib)
{
#if defined(PS5WL_BOOT_RESERVE_MIB)
    unsigned need = (donated_mib + 63) / 64;
    if (need < 96) need = 96;
    return need < PS5WL_BOOT_RESERVE_MIB ? need : PS5WL_BOOT_RESERVE_MIB;
#else
    (void)donated_mib;
    return 0;
#endif
}

int main(void)
{
    char dir[] = "build/ps5core-work/ps5bootXXXXXX";   /* scratch under the repo build tree (run from the repo root) */
    char img[300], alias_dir[300], alias_img[300], data_prefix[300], alias_prefix[300];
    char gpu_path[300], snd_path[300], wl_path[300];
    char *img_absolute, *alias_absolute;
    int fd;

    assert(mkdtemp(dir));
    snprintf(img, sizeof(img), "%s/root.img", dir);
    fd = open(img, O_CREAT | O_RDWR, 0600);
    assert(fd >= 0 && ftruncate(fd, 512 * 100) == 0);
    close(fd);
    img_absolute = realpath(img, NULL);
    assert(img_absolute);
    setenv("PS5WL_LKL_ROOT_IMG", img, 1);
    setenv("PS5WL_SOCK_DIR", dir, 1);
    setenv("PS5WL_LKL_RAM_MIB", "128", 1);
    setenv("PS5WL_LKL_ROOT_OPTS", "subvol=root,compress=zstd:1", 1);
    setenv("PS5WL_LKL_PART", "2", 1);

    assert(ps5wl_session_boot_core(0) == 0);
    assert(nops == 2 && ops[0] == LKL_CTL_BOOT && ops[1] == LKL_CTL_BRIDGE);           /* the bridge is added AFTER BOOT */
    assert(boot_seen.size == sizeof(boot_seen));
    assert(boot_seen.flags == (LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS |
                               LKL_BOOT_F_PAD_INPUT | LKL_BOOT_F_FASTIDENT |
                               LKL_BOOT_F_FASTCALL | LKL_BOOT_F_FASTFUTEX));
    assert(boot_seen.ram_bytes == (128ull << 20) && (boot_seen.ram_bytes % 16384) == 0);
    assert(boot_seen.ndisks == 1 && boot_seen.disks[0].size == 512 * 100 && boot_seen.root_disk == 0 && boot_seen.root_part == 2);
    assert(!strcmp(boot_seen.root_opts, "subvol=root,compress=zstd:1"));
    assert(!strcmp(init_seen, "/sbin/init") &&
           !strcmp(cmdline_seen, "loglevel=7 printk.devkmsg=on vkms.disable=1 "
                                 "snd_aloop.enable=0 console=ttyLKL0 console=tty0"));
    assert(boot_seen.netdev == 1 && boot_seen.netdev_ipv4[0] == 10 &&
           boot_seen.netdev_ipv4[1] == 0 && boot_seen.netdev_ipv4[2] == 2 &&
           boot_seen.netdev_ipv4[3] == 15 && boot_seen.reserved_net_count == 0);
    assert(!strcmp(boot_seen.gpu_name, "vtest") && boot_seen.gpu_scanout_w == 1920 && boot_seen.gpu_scanout_h == 1080 && boot_seen.gpu_scanout_hz == 60); /* the scanout brings the keyboard */
    assert(boot_seen.gpu_region_mib == 4096); /* sparse guest-visible GPU SHM range */
    assert(!strcmp(boot_seen.gpu_wl_name, "wayland-0") && !strcmp(boot_seen.snd_name, "pulse/native"));
    assert(boot_seen.gpu_flags == 0); /* Virgl hardware GL requires native opt-in. */
    assert(!(boot_seen.flags & (LKL_BOOT_F_ONE_HOST_CPU | LKL_BOOT_F_ALLOC_AUDIT)));      /* never on the PS5 */
    assert(bridge_seen.action == LKL_BRIDGE_A_ADD && bridge_seen.kind == LKL_BRIDGE_KIND_STREAM_ABI && bridge_seen.mode == 0666 && bridge_seen.max_conn == 16);
    assert(!strcmp(bridge_seen.host_name, "wayland-0") && !strcmp(bridge_seen.guest_path, "/run/lkl-bridge/wayland-0"));
    assert(fcntl(fds_open_at_boot, F_GETFD) < 0);                                        /* the app's descriptors were closed afterwards */
    assert(!strcmp(boot_img_path_seen, img_absolute)); /* Underlying route defaults off. */
    nops = 0;
    assert(setenv("PS5WL_GPU_VIRGL", "1", 1) == 0);
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(boot_seen.gpu_flags == LKL_BOOT_GPU_F_VIRGL);
    assert(unsetenv("PS5WL_GPU_VIRGL") == 0);
    /* No donation uses the compiled baseline; a donor uses what it accepted
     * and retains the compile-time core/PT reserve. */
    nops = 0;
    assert(unsetenv("PS5WL_LKL_RAM_MIB") == 0);
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(boot_seen.ram_bytes == ((lkl_u64)PS5WL_BOOT_DEFAULT_RAM_MIB << 20));
    nops = 0;
    assert(ps5wl_session_boot_core(PS5WL_BOOT_DEFAULT_RAM_MIB + 192) == 0 && nops == 2);
    /* The reserve is sized to the core's page-table need (96 MiB floor, 1/64 of the donation), never above the build's. */
    assert(boot_seen.ram_bytes == ((lkl_u64)(PS5WL_BOOT_DEFAULT_RAM_MIB + 192 - sized_reserve(PS5WL_BOOT_DEFAULT_RAM_MIB + 192)) << 20));
    nops = 0;
    assert(ps5wl_session_boot_core(sized_reserve(4096) + 16) == -ENOMEM && nops == 0);
    assert(setenv("PS5WL_LKL_RAM_MIB", "4097", 1) == 0);
    assert(ps5wl_session_boot_core(sized_reserve(4096) + 4096) == -EINVAL && nops == 0);
    assert(setenv("PS5WL_LKL_RAM_MIB", "128", 1) == 0);
    /* Production defaults use gpud's vtest endpoint, Pulse's native socket,
     * and ps5wl's Wayland socket in three distinct directories. The override
     * directories keep this test entirely inside the repo build tree. */
    snprintf(gpu_path, sizeof(gpu_path), "%s/gpu", dir);
    snprintf(snd_path, sizeof(snd_path), "%s/sound", dir);
    snprintf(wl_path, sizeof(wl_path), "%s/wayland", dir);
    assert(mkdir(gpu_path, 0700) == 0 && mkdir(snd_path, 0700) == 0 &&
           mkdir(wl_path, 0700) == 0);
    assert(unsetenv("PS5WL_SOCK_DIR") == 0);
    assert(setenv("PS5WL_GPU_DIR", gpu_path, 1) == 0);
    assert(setenv("PS5WL_SND_DIR", snd_path, 1) == 0);
    assert(setenv("PS5WL_WL_DIR", wl_path, 1) == 0);
    expected_gpu_dir = gpu_path;
    expected_snd_dir = snd_path;
    expected_wl_dir = wl_path;
    nops = 0;
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(!strcmp(boot_seen.gpu_name, "ps5wl-gpu-0"));
    assert(!strcmp(boot_seen.snd_name, "native"));
    assert(!strcmp(boot_seen.gpu_wl_name, "wayland-0"));
    assert(!strcmp(bridge_seen.host_name, "wayland-0"));
    nops = 0;
    assert(setenv("PS5WL_SND_DIR", "/nonexistent/ps5wl-sound", 1) == 0);
    assert(ps5wl_session_boot_core(0) == -ENOENT && nops == 0);
    assert(setenv("PS5WL_SND_DIR", snd_path, 1) == 0);
    expected_gpu_dir = expected_snd_dir = expected_wl_dir = NULL;
    assert(unsetenv("PS5WL_GPU_DIR") == 0);
    assert(unsetenv("PS5WL_SND_DIR") == 0);
    assert(unsetenv("PS5WL_WL_DIR") == 0);
    assert(setenv("PS5WL_SOCK_DIR", dir, 1) == 0);
    /* The underlying path is never selected without an explicit native-app
     * switch, nor for a cross-device view unless it is verified nullfs. */
    snprintf(alias_dir, sizeof(alias_dir), "%s/user-data", dir);
    snprintf(alias_img, sizeof(alias_img), "%s/user-data/root.img", dir);
    snprintf(data_prefix, sizeof(data_prefix), "%s/", dir);
    snprintf(alias_prefix, sizeof(alias_prefix), "%s/user-data/", dir);
    assert(mkdir(alias_dir, 0700) == 0 && link(img, alias_img) == 0);
    alias_absolute = realpath(alias_img, NULL);
    assert(alias_absolute);
    assert(setenv("PS5WL_TEST_DATA_PREFIX", data_prefix, 1) == 0);
    assert(setenv("PS5WL_TEST_UNDERLYING_PREFIX", alias_prefix, 1) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(!strcmp(boot_img_path_seen, img_absolute));
    assert(setenv("PS5WL_LKL_TRY_UNDERLYING", "1", 1) == 0);
    assert(setenv("PS5WL_TEST_FAKE_DEV_MISMATCH", "1", 1) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(!strcmp(boot_img_path_seen, img_absolute));
    assert(setenv("PS5WL_TEST_NULLFS", "1", 1) == 0);
    nops = 0;
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(!strcmp(boot_img_path_seen, alias_absolute));
    assert(unsetenv("PS5WL_LKL_TRY_UNDERLYING") == 0);
    assert(unsetenv("PS5WL_TEST_FAKE_DEV_MISMATCH") == 0);
    assert(unsetenv("PS5WL_TEST_NULLFS") == 0);
    assert(unsetenv("PS5WL_TEST_DATA_PREFIX") == 0);
    assert(unsetenv("PS5WL_TEST_UNDERLYING_PREFIX") == 0);
    free(alias_absolute);
    assert(unlink(alias_img) == 0 && rmdir(alias_dir) == 0);


    /* BOOT refused: the errno comes back, no bridge is added, nothing leaks */
    nops = 0; boot_rc = -12;
    assert(ps5wl_session_boot_core(0) == -12 && nops == 1);
    assert(fcntl(fds_open_at_boot, F_GETFD) < 0);
    boot_rc = 0;
    /* BRIDGE refused */
    nops = 0; bridge_rc = -17;
    assert(ps5wl_session_boot_core(0) == -17 && nops == 2);
    bridge_rc = 0;
    /* a missing image: -ENOENT before any ctl call; a size that is not a multiple of 512 is EINVAL */
    nops = 0;
    setenv("PS5WL_LKL_ROOT_IMG", "/nonexistent/root.img", 1);
    assert(ps5wl_session_boot_core(0) == -ENOENT && nops == 0);
    setenv("PS5WL_LKL_ROOT_IMG", img, 1);
    assert(truncate(img, 1000) == 0);
    assert(ps5wl_session_boot_core(0) == -EINVAL && nops == 0);
    assert(truncate(img, 512 * 100) == 0);
    setenv("PS5WL_SOCK_DIR", "/nonexistent/dir", 1);
    assert(ps5wl_session_boot_core(0) == -ENOENT && nops == 0);
    test_session_config(dir, img);
    test_striped_recipe(dir);
    test_striped_part_layouts(dir);
    rmdir(gpu_path);
    rmdir(snd_path);
    rmdir(wl_path);
    free(img_absolute);
    unlink(img);
    rmdir(dir);
    puts("ps5_boot_recipe_host: ok");
    return 0;
}
