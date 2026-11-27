#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int is_fs(const char *path, long magic)
{
    struct statfs st;
    return statfs(path, &st) == 0 && st.f_type == magic;
}

static void node(const char *path, unsigned major, unsigned minor)
{
    if (access(path, F_OK) && mknod(path, S_IFCHR | 0600, makedev(major, minor)) && errno != EEXIST)
        fprintf(stderr, "BAT: init node %s errno=%d\n", path, errno);
}

int main(void)
{
    pid_t child;
    int status = 0, done = 0;
    const char *host = getenv("BAT_HOST");
    if (!host) {
        mkdir("/dev", 0755); mkdir("/proc", 0555); mkdir("/sys", 0555); mkdir("/tmp", 01777);
        if (!is_fs("/dev", 0x01021994) &&
            mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) && errno != EBUSY)
            fprintf(stderr, "BAT: init devtmpfs errno=%d\n", errno);
        node("/dev/console", 5, 1); node("/dev/kmsg", 1, 11);
        node("/dev/null", 1, 3);
        mkdir("/dev/shm", 01777);
        if (mount("tmpfs", "/dev/shm", "tmpfs", 0, "size=8m,mode=1777") && errno != EBUSY)
            fprintf(stderr, "BAT: init /dev/shm errno=%d\n", errno);
        if (!is_fs("/proc", 0x9fa0) &&
            mount("proc", "/proc", "proc", 0, NULL) && errno != EBUSY)
            fprintf(stderr, "BAT: init proc errno=%d\n", errno);
        if (!is_fs("/sys", 0x62656572) &&
            mount("sysfs", "/sys", "sysfs", 0, NULL) && errno != EBUSY)
            fprintf(stderr, "BAT: init sysfs errno=%d\n", errno);
        if (!is_fs("/tmp", 0x01021994) &&
            mount("tmpfs", "/tmp", "tmpfs", 0, "size=12m,mode=1777") && errno != EBUSY)
            fprintf(stderr, "BAT: init tmpfs errno=%d\n", errno);
        if (fcntl(1, F_GETFD) == -1) {
            int fd = open("/dev/console", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
        }
    }
    child = fork();
    if (child == 0) {
        if (host) execl("/bin/sh", "sh", "fixtures/ps5/battery/run.sh", (char *)NULL);
        else execl("/bin/sh", "sh", "/bat/run.sh", (char *)NULL);
        _exit(127);
    }
    if (child < 0) fprintf(stderr, "BAT: init fork errno=%d\n", errno);
    for (int i = 0; i < 930 && child > 0; ++i) {
        pid_t reaped;
        int st;
        while ((reaped = waitpid(-1, &st, WNOHANG)) > 0) {
            if (reaped == child) { status = st; done = 1; }
            /* Orphans adopted by PID 1 are reaped here, too. */
        }
        if (done) break;
        sleep(1);
    }
    if (!done && child > 0) { kill(child, SIGKILL); waitpid(child, &status, 0); }
    if (!done || !WIFEXITED(status) || WEXITSTATUS(status)) {
        const char *sink = host ? getenv("BAT_KMSG") : "/dev/kmsg";
        int fd = sink ? open(sink, O_WRONLY | O_APPEND) : -1;
        const char *line = "BAT: init FAIL watchdog/runner\n";
        if (fd >= 0) { if (write(fd, line, strlen(line)) < 0) perror("kmsg write"); close(fd); }
        if (write(2, line, strlen(line)) < 0) perror("stderr write");
        if (host) return 1;
        for (;;) pause(); /* no DONE: do not power off a broken battery */
    }
    if (host) return 0;
    sync();
    reboot(RB_POWER_OFF);
    for (;;) pause();
}
