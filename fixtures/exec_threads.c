#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* execve from a multi-threaded process, the way Go programs (snap-exec) do it: the exec'ing thread is NOT the thread-group leader, other threads are
 * running or asleep, a signal (SIGURG: Go's async-preemption signal) may be pending, a seccomp filter may be installed.  The parent forks the test child
 * and checks that the exec'd image really runs (prints a token) and exits 0.
 *   usage: exec_threads MODE [NTHREADS] [TMPDIR]    MODE bitmask: 1 exec from a non-leader thread, 2 queue SIGURG to the exec'ing thread just before,
 *   4 install a seccomp allow-all filter first, 8 other threads spin (default: asleep), 16 exec a #! script instead of a binary,
 *   32 SIGURG HAMMER: the exec'ing thread installs a SIGURG handler and the PARENT tgkill()s it with SIGURG in a tight loop for the child's life, so a
 *   SIGURG lands while execve runs (handler still installed -> queued, not dropped) and stays PENDING across the exec, exactly what a Go runtime's
 *   async-preemption signal does to snap-exec.  Pending-signal state is what the native attach of the exec'd image must survive.  Mode 33 = 1|32.
 * prints one JSON line per run; exit 0 = the exec'd image ran. */
#include <linux/filter.h>
#include <linux/seccomp.h>

static int g_mode, g_nthreads = 4;
static const char *g_script;
static atomic_int g_go;

static void *sleeper(void *p)
{
    (void)p;
    for (;;) {
        if (g_mode & 8) { for (volatile int i = 0; i < 1000000; i++) ; }
        else pause();
    }
    return NULL;
}

static int g_pipe[2];
static void urg(int sig) { (void)sig; }

static void do_exec(void)
{
    if (g_mode & 32) {
        struct sigaction sa;
        long tid = syscall(SYS_gettid);

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = urg;
        sigaction(SIGURG, &sa, NULL);
        if (write(g_pipe[1], &tid, sizeof(tid)) != sizeof(tid))
            _exit(5);
        usleep(20000);                                  /* the parent is hammering by now */
    }
    char *const argv_bin[] = { "sh", "-c", "echo EXEC_THREADS_OK", NULL };
    char *const argv_scr[] = { (char *)g_script, NULL };

    if (g_mode & 4) {
        struct sock_filter f[] = { BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };
        struct sock_fprog prog = { .len = 1, .filter = f };
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
            printf("{\"fixture\":\"exec_threads\",\"error\":\"seccomp\",\"errno\":%d}\n", errno);
            _exit(3);
        }
    }
    if (g_mode & 2)
        syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGURG);
    if (g_mode & 16)
        execv(g_script, argv_scr);
    else
        execv("/bin/sh", argv_bin);
    printf("{\"fixture\":\"exec_threads\",\"error\":\"execve\",\"errno\":%d}\n", errno);
    _exit(4);
}

static void *exec_thread(void *p)
{
    (void)p;
    while (!atomic_load(&g_go)) usleep(1000);
    do_exec();
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t th;
    int status;
    pid_t pid;
    const char *tmp = argc > 3 ? argv[3] : "/tmp";
    char path[300];

    g_mode = argc > 1 ? atoi(argv[1]) : 1;
    g_nthreads = argc > 2 ? atoi(argv[2]) : 4;
    if (g_mode & 16) {
        FILE *f;
        snprintf(path, sizeof(path), "%s/exec_threads_script.sh", tmp);
        f = fopen(path, "w");
        if (!f) { printf("{\"fixture\":\"exec_threads\",\"error\":\"script\"}\n"); return 2; }
        fputs("#!/bin/sh\necho EXEC_THREADS_OK\n", f);
        fclose(f);
        chmod(path, 0755);
        g_script = path;
    }
    if (g_mode & 32 && pipe(g_pipe) != 0)
        return 2;
    pid = fork();
    if (pid == 0) {
        signal(SIGURG, SIG_DFL);
        for (int i = 0; i < g_nthreads; i++) pthread_create(&th, NULL, sleeper, NULL);
        if (g_mode & 1) {
            pthread_create(&th, NULL, exec_thread, NULL);
            atomic_store(&g_go, 1);
            for (;;) pause();
        }
        do_exec();
    }
    if (g_mode & 32) {
        long tid = 0;

        if (read(g_pipe[0], &tid, sizeof(tid)) != sizeof(tid))
            return 2;
        for (;;) {                                      /* hammer until the child is gone */
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) goto done;
            if (r < 0) break;
            for (int i = 0; i < 2000; i++)
                syscall(SYS_tgkill, pid, tid, SIGURG);
        }
    }
    for (int waited = 0;; waited++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (waited > 200) { kill(pid, SIGKILL); waitpid(pid, &status, 0); printf("{\"fixture\":\"exec_threads\",\"mode\":%d,\"result\":\"TIMEOUT\"}\n", g_mode); return 1; }
        usleep(50000);
    }
done:
    printf("{\"fixture\":\"exec_threads\",\"mode\":%d,\"threads\":%d,\"exited\":%d,\"status\":%d}\n", g_mode, g_nthreads, WIFEXITED(status), WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1;
}
