/* Run against authenticated stock installer ISOs on a FreeBSD VM:
 * cc -Itools/lklctl -Icore/include tests/iso_boot_host.c tools/lklctl/iso_boot.c -o /tmp/iso_boot_host
 * /tmp/iso_boot_host /path/to/ubuntu.iso /path/to/debian.iso
 */
#include <sys/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "iso_boot.h"

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    for (int i = 1; i < argc; i++) {
        struct lkl_ctl_boot_args boot = { .size = sizeof(boot) };
        struct stat target_stat = { 0 }, media_stat = { 0 };
        char cmdline[768], *target;
        void *initrd;
        int ok;
        size_t len = strlen(argv[i]);
        target = malloc(len + sizeof(".target.img"));
        if (!target) return 1;
        sprintf(target, "%s.target.img", argv[i]);
        if (access(target, F_OK) == 0) {
            fprintf(stderr, "refusing to remove pre-existing target %s\n", target);
            free(target);
            return 1;
        }
        /* Invalid boot customization must be rejected before creating an image. */
        boot.envc = 1;
        if (!iso_boot_prepare(argv[i], &boot, &initrd, cmdline, sizeof(cmdline)) ||
            access(target, F_OK) == 0) {
            fprintf(stderr, "ISO accepted forbidden guest environment: %s\n", argv[i]);
            free(target);
            return 1;
        }
        boot.envc = 0;
        if (iso_boot_prepare(argv[i], &boot, &initrd, cmdline, sizeof(cmdline))) {
            free(target);
            return 1;
        }
        ok = boot.ndisks == 2 && boot.disks[0].size == (8ULL << 30) &&
            boot.disks[1].flags == LKL_BOOT_F_DISK_RO &&
            (boot.flags & LKL_BOOT_F_INITRD) && boot.initrd_data == initrd &&
            boot.initrd_size >= 6 && !strcmp(boot.init_path, "/init") &&
            boot.cmdline == cmdline && cmdline[0] &&
            !fstat(boot.disks[0].fd, &target_stat) &&
            !fstat(boot.disks[1].fd, &media_stat) &&
            target_stat.st_size == (8ULL << 30) &&
            (uint64_t)media_stat.st_size == boot.disks[1].size &&
            (!strncmp(initrd, "070701", 6) ||
             !memcmp(initrd, "\x1f\x8b", 2) ||
             !memcmp(initrd, "\x28\xb5\x2f\xfd", 4));
        printf("ISO_BOOT_TEST iso=%s entry_cmdline=%s initrd_bytes=%llu target_bytes=%lld result=%s\n",
               argv[i], cmdline, (unsigned long long)boot.initrd_size,
               (long long)target_stat.st_size, ok ? "PASS" : "FAIL");
        if (ok && pwrite(boot.disks[0].fd, "ISO!", 4, 0) != 4) ok = 0;
        close(boot.disks[0].fd);
        close(boot.disks[1].fd);
        free(initrd);
        if (ok) {
            char marker[4];
            boot = (struct lkl_ctl_boot_args){ .size = sizeof(boot) };
            ok = !iso_boot_prepare(argv[i], &boot, &initrd, cmdline, sizeof(cmdline));
            if (ok) {
                ok = pread(boot.disks[0].fd, marker, sizeof(marker), 0) == sizeof(marker) &&
                     !memcmp(marker, "ISO!", sizeof(marker)) &&
                     boot.disks[1].size == (uint64_t)media_stat.st_size;
                close(boot.disks[0].fd);
                close(boot.disks[1].fd);
                free(initrd);
            }
        }
        if (unlink(target)) { perror(target); ok = 0; }
        printf("ISO_BOOT_PERSISTENCE iso=%s result=%s\n", argv[i], ok ? "PASS" : "FAIL");
        free(target);
        if (!ok) return 1;
    }
    return 0;
}
