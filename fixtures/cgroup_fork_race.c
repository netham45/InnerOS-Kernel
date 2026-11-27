#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Reproducer for the v13 K6 DEAD (NULL deref in enqueue_task_fair via wake_up_new_task of a fresh fork child at its first bind): a guest
 * that, like systemd, moves freshly forked processes between cgroups while they are still TASK_NEW (forked in Linux, not yet run: the
 * native endpoint thread has not bound them), and removes cgroups.  FORKERS processes inside cgroup A fork short-lived children as fast as they
 * can; one MOVER walks A/cgroup.procs and moves every pid it sees to B, then B to C, then back to A, and creates/removes extra cgroups.
 * usage: cgroup_fork_race [SECONDS] [FORKERS]   prints one JSON line; exit 0 when it ran to the end. */
#define ROOT "/sys/fs/cgroup"

static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), n;

    if (fd < 0) return -1;
    n = (int)write(fd, text, strlen(text));
    close(fd);
    return n < 0 ? -1 : 0;
}

static void move_all(const char *from, const char *to, long *moved, long *failed)
{
    char p[128], line[64];
    FILE *f;

    snprintf(p, sizeof(p), "%s/%s/cgroup.procs", ROOT, from);
    if (!(f = fopen(p, "r"))) return;
    while (fgets(line, sizeof(line), f)) {
        char dst[128];

        snprintf(dst, sizeof(dst), "%s/%s/cgroup.procs", ROOT, to);
        if (put(dst, line) == 0) (*moved)++; else (*failed)++;
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 30, forkers = argc > 2 ? atoi(argv[2]) : 3, i;
    long moved = 0, failed = 0, rounds = 0, forks = 0, mk = 0;
    time_t end;
    char p[128], me[32];
    pid_t kids[16];

    mkdir("/sys", 0755); mount("sysfs", "/sys", "sysfs", 0, NULL);                  /* ignore EBUSY: already mounted */
    mkdir(ROOT, 0755); mount("cgroup2", ROOT, "cgroup2", 0, NULL);
    put(ROOT "/cgroup.subtree_control", "+cpu");                                    /* without the cpu controller the groups have no task_group: moves exercise nothing in the scheduler */
    mkdir(ROOT "/rA", 0755); mkdir(ROOT "/rB", 0755); mkdir(ROOT "/rC", 0755);
    if (access(ROOT "/rA/cgroup.procs", W_OK) != 0) { printf("{\"fixture\":\"cgroup_fork_race\",\"error\":\"no cgroup2 (errno %d)\"}\n", errno); return 2; }
    for (i = 0; i < forkers && i < 16; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            snprintf(me, sizeof(me), "%d\n", getpid());
            put(ROOT "/rA/cgroup.procs", me);
            end = time(NULL) + secs;
            while (time(NULL) < end) {
                pid_t c = fork();

                if (c == 0) { volatile int x = 0; for (int k = 0; k < 100; k++) x += k; _exit(0); }
                if (c > 0) waitpid(c, NULL, 0);
            }
            _exit(0);
        }
    }
    end = time(NULL) + secs;
    while (time(NULL) < end) {                    /* the mover */
        move_all("rA", "rB", &moved, &failed);
        move_all("rB", "rC", &moved, &failed);
        move_all("rC", "rA", &moved, &failed);
        snprintf(p, sizeof(p), ROOT "/rX%ld", rounds);
        if (mkdir(p, 0755) == 0) { mk++; rmdir(p); }
        rounds++;
    }
    for (i = 0; i < forkers && i < 16; i++) { int st; if (kids[i] > 0) waitpid(kids[i], &st, 0); forks++; }
    rmdir(ROOT "/rA"); rmdir(ROOT "/rB"); rmdir(ROOT "/rC");
    printf("{\"fixture\":\"cgroup_fork_race\",\"seconds\":%d,\"forkers\":%d,\"rounds\":%ld,\"moved\":%ld,\"move_failed\":%ld,\"mkdirs\":%ld}\n",
        secs, forkers, rounds, moved, failed, mk);
    return 0;
}
