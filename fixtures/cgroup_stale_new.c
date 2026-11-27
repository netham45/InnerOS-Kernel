#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/sched.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Deterministic reproducer of the v13 K6 DEAD (CoreSkeleton's deferred-child review, candidate #1): a guest fork child stays TASK_NEW (cloned
 * in Linux, its endpoint thread not yet bound) for as long as the single lkl-spawn kthread needs to start the endpoints queued before it.  If it is
 * MOVED to another cgroup in that window, UP wake_up_new_task() does not re-derive se->cfs_rq/parent, and when the old group is then rmdir'ed and
 * freed after an RCU grace the first bind enqueues the child on a freed cfs_rq.
 * One round: mkdir A; W forker processes (in the root cgroup) wait on a start pipe, then each clone3(CLONE_INTO_CGROUP, A) one child that blocks on a
 * release pipe; the parent moves every pid it sees in A to B until A is empty, rmdirs A, sleeps GRACE_MS (RCU), then releases everything.
 * Needs "+cpu" in the root's cgroup.subtree_control (done here): without a cpu controller the groups have no task_group and nothing moves.
 * In a LKL_CORE_TEST=1 blob the forkers' comm "slowbind" (set below unless NOSLOW is in the environment) makes every guest fork child start
 * 300 ms late (core/proc/proc_start.c), which makes the window deterministic; without it the window is a few microseconds and is almost never hit.
 * Extra mover processes (MOVERS, default 6) also migrate every visible pid.  Without the scheduler fix (wake_up_new_task UP re-derive) the core goes
 * DEAD in round 1 (enqueue_task_fair on a freed cfs_rq, trap=c err=0 cr2=0); with it every round completes and LKL_CORE_TEST blobs count the
 * repaired children (`lklctl snapshot core`: sched_stale_new).
 * usage: cgroup_stale_new [ROUNDS] [WORKERS] [GRACE_MS]   prints one JSON line per round and a summary (fixture name cg_burst). */
#define ROOT "/sys/fs/cgroup"

static long cg_clone3(int cgfd)
{
    struct clone_args a;

    memset(&a, 0, sizeof(a));
    a.flags = CLONE_INTO_CGROUP;
    a.exit_signal = SIGCHLD;
    a.cgroup = (unsigned long long)cgfd;
    return syscall(SYS_clone3, &a, sizeof(a));
}

static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), n;

    if (fd < 0) return -1;
    n = (int)write(fd, text, strlen(text));
    close(fd);
    return n < 0 ? -1 : 0;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 20, workers = argc > 2 ? atoi(argv[2]) : 100, grace_ms = argc > 3 ? atoi(argv[3]) : 300;
    long moved_total = 0, rmdir_ok = 0, rmdir_busy = 0, clone_fail = 0;
    int r;

    mkdir("/sys", 0755); mount("sysfs", "/sys", "sysfs", 0, NULL);
    mkdir(ROOT, 0755); mount("cgroup2", ROOT, "cgroup2", 0, NULL);
    put(ROOT "/cgroup.subtree_control", "+cpu");               /* without the cpu controller the groups have no task_group and nothing moves between runqueue groups */
    mkdir(ROOT "/cgB", 0755);
    if (access(ROOT "/cgB/cgroup.procs", W_OK) != 0) { printf("{\"fixture\":\"cg_burst\",\"error\":\"no cgroup2 (errno %d)\"}\n", errno); return 2; }
    for (r = 0; r < rounds; r++) {
        char a[96], procs[128];
        int start[2], release[2], cgfd, i, n_moved = 0, spins = 0, rm = -1;
        pid_t f[512], movers[16];
        int stopfd = -1, nmovers = 0;
        struct timespec ts = { 0, 200 * 1000 };

        if (workers > 512) workers = 512;
        snprintf(a, sizeof(a), ROOT "/cgA%d", r);
        if (mkdir(a, 0755) != 0) { printf("{\"fixture\":\"cg_burst\",\"error\":\"mkdir\",\"errno\":%d}\n", errno); return 2; }
        cgfd = open(a, O_RDONLY | O_DIRECTORY);
        if (pipe(start) || pipe(release)) return 2;
        for (i = 0; i < workers; i++) {
            f[i] = fork();
            if (f[i] == 0) {
                char b;
                pid_t c;

                close(start[1]); close(release[1]);
                if (getenv("NOSLOW") == NULL) prctl(PR_SET_NAME, "slowbind", 0, 0, 0);   /* test blobs: this comm starts the child 300 ms late (TASK_NEW window) */
                if (read(start[0], &b, 1) != 1) _exit(3);                  /* the burst starts together */
                c = (pid_t)cg_clone3(cgfd);
                if (c == 0) { if (read(release[0], &b, 1) < 0) _exit(4); _exit(0); }
                if (c < 0) _exit(5);
                waitpid(c, NULL, 0);
                _exit(0);
            }
        }
        close(start[0]); close(release[0]);
        snprintf(procs, sizeof(procs), "%s/cgroup.procs", a);
        {   /* extra movers: more chances to hit a child before its endpoint is bound */
            int stop[2];
            int nmov = getenv("MOVERS") ? atoi(getenv("MOVERS")) : 6;

            if (pipe(stop)) return 2;
            fcntl(stop[0], F_SETFL, O_NONBLOCK);
            for (i = 0; i < nmov && i < 16; i++) {
                movers[i] = fork();
                if (movers[i] == 0) {
                    char b;

                    close(stop[1]);
                    while (read(stop[0], &b, 1) < 0 && errno == EAGAIN) {
                        FILE *fp = fopen(procs, "r");
                        char line[32];

                        if (fp) {
                            while (fgets(line, sizeof(line), fp)) put(ROOT "/cgB/cgroup.procs", line);
                            fclose(fp);
                        }
                    }
                    _exit(0);
                }
            }
            close(stop[0]);
            stopfd = stop[1];
            nmovers = nmov < 16 ? nmov : 16;
        }
        for (i = 0; i < workers; i++) if (write(start[1], "x", 1) != 1) break;
        while (spins < 60000) {                                             /* move everything out of A as it appears, then remove A */
            FILE *fp = fopen(procs, "r");
            char line[32];
            int seen = 0;

            if (fp) {
                while (fgets(line, sizeof(line), fp)) {
                    seen++;
                    if (put(ROOT "/cgB/cgroup.procs", line) == 0) n_moved++;
                }
                fclose(fp);
            }
            if (seen == 0 && spins > 100) {                            /* ~20 ms: all children created and moved out (extra movers move some too) */
                rm = rmdir(a);
                if (rm == 0) break;
                rmdir_busy++;
            }
            nanosleep(&ts, NULL);
            spins++;
        }
        if (rm == 0) rmdir_ok++;
        if (stopfd >= 0) { close(stopfd); for (i = 0; i < nmovers; i++) waitpid(movers[i], NULL, 0); }
        close(cgfd);
        ts.tv_sec = grace_ms / 1000; ts.tv_nsec = (long)(grace_ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);                                               /* RCU grace(s) for the freed group */
        close(release[1]);                                                  /* the children (if any bound by now) go; the rest wake on release too */
        for (i = 0; i < workers; i++) {
            int st = 0;
            if (waitpid(f[i], &st, 0) > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 5) clone_fail++;
        }
        close(start[1]);
        moved_total += n_moved;
        printf("{\"round\":%d,\"moved\":%d,\"spins\":%d,\"rmdir\":%d}\n", r, n_moved, spins, rm);
        fflush(stdout);
    }
    printf("{\"fixture\":\"cg_burst\",\"rounds\":%d,\"workers\":%d,\"moved\":%ld,\"rmdir_ok\":%ld,\"rmdir_busy\":%ld,\"clone3_failed\":%ld}\n",
        rounds, workers, moved_total, rmdir_ok, rmdir_busy, clone_fail);
    return 0;
}
