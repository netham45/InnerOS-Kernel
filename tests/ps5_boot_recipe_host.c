/* Host test of ps5/app/ps5wl_boot_core.c: the in-app BOOT recipe fills the core's BOOT and BRIDGE args the way the PS5 rules need (the file is included, ps5wl_core_ctl is a capture). */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int ops[4], nops, boot_rc, bridge_rc, fds_open_at_boot;
static struct lkl_ctl_boot_args boot_seen;
static struct lkl_ctl_bridge_args bridge_seen;
static char cmdline_seen[256], init_seen[32], boot_img_path_seen[300];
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

#define PS5WL_BOOT_RECIPE_TEST 1
void ps5wl_boot_disk_log(const char *fmt, ...)
{
    (void)fmt;
}

#include "../ps5/app/ps5wl_boot_core.c"

int ps5wl_core_ctl(unsigned op, void *args)
{
    ops[nops++] = (int)op;
    if (op == LKL_CTL_BOOT) {
        boot_seen = *(struct lkl_ctl_boot_args *)args;
        strcpy(cmdline_seen, boot_seen.cmdline);
        strcpy(init_seen, boot_seen.init_path);
        assert(fcntl(boot_seen.disks[0].fd, F_GETFD) >= 0);          /* the descriptors are open during the call */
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

int main(void)
{
    char dir[] = "build/ps5core-work/ps5bootXXXXXX";   /* scratch under the repo build tree (run from the repo root) */
    char img[300], alias_dir[300], alias_img[300], data_prefix[300], alias_prefix[300];
#if defined(PS5WL_BOOT_RESERVE_MIB)
    const unsigned reserve_mib = PS5WL_BOOT_RESERVE_MIB;
#else
    const unsigned reserve_mib = 0;
#endif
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
                                 "snd_aloop.enable=0 console=tty0 console=ttyLKL0"));
    assert(boot_seen.netdev == 1 && boot_seen.netdev_ipv4[0] == 10 &&
           boot_seen.netdev_ipv4[1] == 0 && boot_seen.netdev_ipv4[2] == 2 &&
           boot_seen.netdev_ipv4[3] == 15 && boot_seen.nfwd == 0);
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
    assert(setenv("PS5WL_SSH_FORWARD", "1", 1) == 0);
    assert(setenv("PS5WL_GPU_VIRGL", "1", 1) == 0);
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(boot_seen.nfwd == 1 && boot_seen.fwd[0].proto == 6 &&
           boot_seen.fwd[0].host_port == 2222 && boot_seen.fwd[0].guest_port == 22);
    assert(boot_seen.gpu_flags == LKL_BOOT_GPU_F_VIRGL);
    assert(unsetenv("PS5WL_SSH_FORWARD") == 0);
    assert(unsetenv("PS5WL_GPU_VIRGL") == 0);
    /* No donation uses the compiled baseline; a donor uses what it accepted
     * and retains the compile-time core/PT reserve. */
    nops = 0;
    assert(unsetenv("PS5WL_LKL_RAM_MIB") == 0);
    assert(ps5wl_session_boot_core(0) == 0 && nops == 2);
    assert(boot_seen.ram_bytes == ((lkl_u64)PS5WL_BOOT_DEFAULT_RAM_MIB << 20));
    nops = 0;
    assert(ps5wl_session_boot_core(PS5WL_BOOT_DEFAULT_RAM_MIB + 192) == 0 && nops == 2);
    assert(boot_seen.ram_bytes == ((lkl_u64)(PS5WL_BOOT_DEFAULT_RAM_MIB +
                                            192 - reserve_mib) << 20));
    nops = 0;
    assert(ps5wl_session_boot_core(reserve_mib + 16) == -ENOMEM && nops == 0);
    assert(setenv("PS5WL_LKL_RAM_MIB", "4097", 1) == 0);
    assert(ps5wl_session_boot_core(reserve_mib + 4096) == -EINVAL && nops == 0);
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
    rmdir(gpu_path);
    rmdir(snd_path);
    rmdir(wl_path);
    free(img_absolute);
    unlink(img);
    rmdir(dir);
    puts("ps5_boot_recipe_host: ok");
    return 0;
}
