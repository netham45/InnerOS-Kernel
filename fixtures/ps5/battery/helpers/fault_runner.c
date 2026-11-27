#define _GNU_SOURCE
#include <unistd.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <linux/capability.h>
#include <stdlib.h>
#include <string.h>
/* The fixture calls reboot(POWER_OFF). Remove CAP_SYS_BOOT from the
 * bounding set before exec, including the capabilities root gains on exec.
 * User namespaces map only UID 0, so setuid(nobody) is not host-portable. */
int main(void)
{
    if (prctl(PR_CAPBSET_DROP, CAP_SYS_BOOT, 0, 0, 0)) {
        perror("drop CAP_SYS_BOOT before p3_faults");
        return 1;
    }
    char path[1024];
    const char *root = getenv("BAT_ROOT");
    if (snprintf(path, sizeof(path), "%s/bat/bin/p3_faults", root ? root : "") >= (int)sizeof(path))
        return 1;
    char *const argv[] = { path, NULL };
    setenv("P3_HOST", "1", 1);
    setenv("P3_TMPDIR", "/tmp", 1);
    execv(path, argv);
    return 1;
}
