/* wakecount: how many voluntary context switches (= block + wake-up) each sleep/wake primitive costs, from the process's own rusage (ru_nvcsw / ru_nivcsw).
 * Build: gcc -O2 -static -pthread -o wakecount fixtures/wakecount.c.  Run unchanged on a reference Linux and on LKL; compare the vol/iter column per primitive:
 * a primitive that costs 1 on the reference and several on LKL is a wake-up multiplier (early timer expiry, spurious wakes, signal restarts).
 * Output (TSV): name  iters  us/iter  vol/iter  invol/iter.  "--exit" (internal) is the exec target of the fork+exec test.
 * `--only NAME [--iters N]` runs one primitive with N iterations (a PS5 profile blob built with LKL_SWTRACE=1 then prints the last 64 context switches of the process in the ring: use N = 4). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/futex.h>

static char *self;
static double now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void rus(long *v, long *i) { struct rusage r; getrusage(RUSAGE_SELF, &r); *v = r.ru_nvcsw; *i = r.ru_nivcsw; }

static const char *only; static int iters_override;
#define RUN(NAME, N, BODY) do { if (only && strcmp(only, NAME)) break; long v0, i0, v1, i1; int n_ = iters_override ? iters_override : (N); double t0; rus(&v0, &i0); t0 = now_us(); for (int k_ = 0; k_ < n_; k_++) { BODY; } \
    double t1 = now_us(); rus(&v1, &i1); printf("%s\t%d\t%.1f\t%.2f\t%.2f\n", NAME, n_, (t1 - t0) / n_, (double)(v1 - v0) / n_, (double)(i1 - i0) / n_); fflush(stdout); } while (0)

static int p1[2], p2[2];
static void *pong(void *a) { char c; (void)a; for (;;) { if (read(p1[0], &c, 1) != 1) return NULL; if (write(p2[1], &c, 1) != 1) return NULL; } }
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv1 = PTHREAD_COND_INITIALIZER, cv2 = PTHREAD_COND_INITIALIZER; static int turn;
static void *cvpong(void *a) { int *stop = a; pthread_mutex_lock(&mu); while (!*stop) { while (turn != 1 && !*stop) pthread_cond_wait(&cv2, &mu); if (*stop) break; turn = 0; pthread_cond_signal(&cv1); } pthread_mutex_unlock(&mu); return NULL; }

int main(int argc, char **argv)
{
    self = argv[0];
    if (argc > 1 && !strcmp(argv[1], "--exit")) return 0;
    for (int a = 1; a + 1 < argc; a += 2) { if (!strcmp(argv[a], "--only")) only = argv[a + 1]; else if (!strcmp(argv[a], "--iters")) iters_override = atoi(argv[a + 1]); }
    struct timespec ms1 = { 0, 1000000 }, ms10 = { 0, 10000000 };
    printf("name\titers\tus/iter\tvol/iter\tinvol/iter\n");
    RUN("nanosleep_1ms", 300, nanosleep(&ms1, NULL));
    RUN("nanosleep_10ms", 100, nanosleep(&ms10, NULL));
    RUN("poll_timeout_10ms", 100, poll(NULL, 0, 10));
    { int ep = epoll_create1(0); struct epoll_event ev; RUN("epoll_wait_timeout_5ms", 100, epoll_wait(ep, &ev, 1, 5)); close(ep); }
    { unsigned fx = 0; struct timespec to = { 0, 2000000 }; RUN("futex_wait_timeout_2ms", 200, syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 0, &to, NULL, 0)); }
    RUN("sched_yield", 2000, sched_yield());
    RUN("getppid_nonblocking", 20000, syscall(SYS_getppid));
    { int fd = open("/proc/self/status", O_RDONLY); char b[4096]; RUN("read_proc_self_status", 2000, { lseek(fd, 0, SEEK_SET); (void)!read(fd, b, sizeof b); }); close(fd); }
    if (pipe(p1) || pipe(p2)) return 1;
    { pthread_t th; char c = 'x'; pthread_create(&th, NULL, pong, NULL);
      RUN("pipe_pingpong_threads", 3000, { (void)!write(p1[1], &c, 1); (void)!read(p2[0], &c, 1); });
      close(p1[1]); pthread_join(th, NULL); }
    { int stop = 0; pthread_t th; pthread_create(&th, NULL, cvpong, &stop); pthread_mutex_lock(&mu);
      RUN("condvar_pingpong_threads", 2000, { turn = 1; pthread_cond_signal(&cv2); while (turn != 0) pthread_cond_wait(&cv1, &mu); });
      stop = 1; pthread_cond_signal(&cv2); pthread_mutex_unlock(&mu); pthread_join(th, NULL); }
    RUN("fork_exit_wait", 500, { pid_t p = fork(); if (p == 0) _exit(0); waitpid(p, NULL, 0); });
    RUN("fork_exec_wait", 200, { pid_t p = fork(); if (p == 0) { execl(self, self, "--exit", (char *)NULL); execl("/proc/self/exe", self, "--exit", (char *)NULL); _exit(127); } waitpid(p, NULL, 0); });
    RUN("fork_pipe_read_eof_wait", 300, { int q[2]; char b[64]; if (pipe(q)) return 1; pid_t p = fork(); if (p == 0) { close(q[0]); (void)!write(q[1], "12345678", 8); _exit(0); } close(q[1]); while (read(q[0], b, sizeof b) > 0) ; close(q[0]); waitpid(p, NULL, 0); });
    return 0;
}
