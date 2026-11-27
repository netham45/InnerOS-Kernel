/* Provide the exact core kernel's built-in module index to stock initramfses.
 * The kernel build generates these files from Kbuild and depmod. Mounting a
 * private tmpfs hides incompatible distro modules without writing to the ISO
 * or installed root filesystem. Run before PID 1, in the BOOT root worker. */
#include "lkl_keep.h"
#include "modules_builtin.h"

extern long lkl_syscall(long no, long *params);

#define NR_mkdirat 34
#define NR_mount   40
#define NR_openat  56
#define NR_close   57
#define NR_write   64
#define AT_FDCWD_ (-100L)
#define O_WRONLY_CREAT_EXCL_ (1L | 64L | 128L)
#define MS_NOSUID_NODEV_NOEXEC_ (2L | 4L | 8L)

static long call(long no, long a, long b, long c, long d, long e)
{
    long args[6] = { a, b, c, d, e, 0 };
    return lkl_syscall(no, args);
}

static int error(long r)
{
    long e = -r;
    return e <= 0 || e == 11 || e > 34 ? LKL_EIO : (int)e;
}

static int put_file(const char *path, const unsigned char *data, unsigned long size)
{
    unsigned long done = 0;
    long fd = call(NR_openat, AT_FDCWD_, (long)path, O_WRONLY_CREAT_EXCL_, 0644, 0);
    int result = 0;

    if (fd < 0)
        return error(fd);
    while (done < size) {
        long n = call(NR_write, fd, (long)(data + done), (long)(size - done), 0, 0);
        if (n <= 0) {
            result = error(n);
            break;
        }
        done += (unsigned long)n;
    }
    if (call(NR_close, fd, 0, 0, 0, 0) < 0 && !result)
        result = LKL_EIO;
    return result;
}

int lkl_module_meta_install(void *unused)
{
    static const char modules[] = "/lib/modules";
    static const char release[] = "/lib/modules/" LKL_BUILTIN_RELEASE;
    static const char text[] = "/lib/modules/" LKL_BUILTIN_RELEASE "/modules.builtin";
    static const char binary[] = "/lib/modules/" LKL_BUILTIN_RELEASE "/modules.builtin.bin";
    long r;
    int e;

    (void)unused;
    r = call(NR_mount, (long)"lkl-modules", (long)modules, (long)"tmpfs",
             MS_NOSUID_NODEV_NOEXEC_, (long)"mode=0755");
    if (r == -2) /* Bare test roots without /lib/modules have no modprobe users. */
        return 0;
    if (r < 0)
        return error(r);
    r = call(NR_mkdirat, AT_FDCWD_, (long)release, 0755, 0, 0);
    if (r < 0)
        return error(r);
    e = put_file(text, lkl_builtin_text, sizeof(lkl_builtin_text) - 1);
    if (e)
        return e;
    return put_file(binary, lkl_builtin_bin, sizeof(lkl_builtin_bin) - 1);
}
