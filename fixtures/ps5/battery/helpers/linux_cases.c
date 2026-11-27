#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s (errno=%d)\n", __LINE__, #x, errno); return 1; } } while (0)
static volatile sig_atomic_t seen, code, sender;
static void handler(int sig, siginfo_t *info, void *ctx) { (void)ctx; seen = sig; code = info->si_code; sender = info->si_pid; }
static void trap(int sig) { seen = sig; }
static int fork_process(void)
{
    int st;
    for (int n = 0; n <= 255; n++) {
        pid_t p = fork(); CHECK(p >= 0);
        if (!p) _exit(n);
        CHECK(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == n);
    }
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) _exit(setsid() == getpid() && getsid(0) == getpid() ? 0 : 1);
    CHECK(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    child = fork(); CHECK(child >= 0);
    if (!child) _exit(setpgid(0, 0) == 0 && getpgrp() == getpid() ? 0 : 1);
    CHECK(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    child = fork(); CHECK(child >= 0);
    if (!child) _exit(71);
    siginfo_t info;
    CHECK(waitid(P_PID, (id_t)child, &info, WEXITED | WNOWAIT) == 0 && info.si_pid == child &&
          info.si_code == CLD_EXITED && info.si_status == 71);
    char path[96], state[256];
    CHECK(snprintf(path, sizeof(path), "/proc/%d/status", (int)child) < (int)sizeof(path));
    FILE *fp = fopen(path, "r"); CHECK(fp != NULL);
    int zombie = 0;
    while (fgets(state, sizeof(state), fp))
        if (!strncmp(state, "State:", 6) && strchr(state, 'Z')) zombie = 1;
    fclose(fp);
    CHECK(zombie && waitpid(child, &st, 0) == child && WEXITSTATUS(st) == 71);
    int fds[2]; CHECK(pipe(fds) == 0);
    child = fork(); CHECK(child >= 0);
    if (!child) {
        close(fds[0]);
        pid_t orphan = fork();
        if (orphan < 0) _exit(1);
        if (!orphan) {
            struct timespec nap = { 0, 10000000 };
            for (int n = 0; n < 100 && getppid() != 1; ++n) nanosleep(&nap, NULL);
            pid_t parent = getppid();
            if (write(fds[1], &parent, sizeof(parent)) != sizeof(parent)) _exit(1);
            _exit(0);
        }
        _exit(0);
    }
    close(fds[1]);
    CHECK(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    pid_t parent = 0;
    CHECK(read(fds[0], &parent, sizeof(parent)) == sizeof(parent) && parent == 1);
    CHECK(close(fds[0]) == 0);
    return 0;
}

static int signals(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    sigemptyset(&sa.sa_mask);
    CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
    CHECK(kill(getpid(), SIGUSR1) == 0 && seen == SIGUSR1 && code == SI_USER && sender == getpid());
    seen = 0;
    pid_t p = fork(); CHECK(p >= 0);
    if (!p) { kill(getppid(), SIGUSR1); _exit(37); }
    int st; pid_t waited;
    do { waited = waitpid(p, &st, 0); } while (waited < 0 && errno == EINTR);
    CHECK(waited == p && WIFEXITED(st) && WEXITSTATUS(st) == 37 && seen == SIGUSR1);
    CHECK(sigaction(SIGCHLD, &sa, NULL) == 0);
    p = fork(); CHECK(p >= 0);
    if (!p) _exit(0);
    do { waited = waitpid(p, &st, 0); } while (waited < 0 && errno == EINTR);
    CHECK(waited == p && WIFEXITED(st) && seen == SIGCHLD && code == CLD_EXITED && sender == p);
    p = fork(); CHECK(p >= 0);
    if (!p) { raise(SIGSTOP); for (;;) pause(); }
    do { waited = waitpid(p, &st, WUNTRACED); } while (waited < 0 && errno == EINTR);
    CHECK(waited == p && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    CHECK(kill(p, SIGCONT) == 0);
    do { waited = waitpid(p, &st, WCONTINUED); } while (waited < 0 && errno == EINTR);
    CHECK(waited == p && WIFCONTINUED(st));
    CHECK(kill(p, SIGKILL) == 0);
    do { waited = waitpid(p, &st, 0); } while (waited < 0 && errno == EINTR);
    CHECK(waited == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    sigset_t mask; sigemptyset(&mask); sigaddset(&mask, SIGUSR2);
    CHECK(sigprocmask(SIG_BLOCK, &mask, NULL) == 0);
    CHECK(kill(getpid(), SIGUSR2) == 0);
    struct timespec t = { 0, 100000000 };
    siginfo_t info; CHECK(sigtimedwait(&mask, &info, &t) == SIGUSR2 && info.si_pid == getpid());
    p = fork(); CHECK(p >= 0);
    if (!p) {
        sigset_t inherited; sigprocmask(SIG_SETMASK, NULL, &inherited);
        if (!sigismember(&inherited, SIGUSR2)) _exit(1);
        execl("/proc/self/exe", "linux_cases", "mask_exec", (char *)NULL);
        _exit(2);
    }
    do { waited = waitpid(p, &st, 0); } while (waited < 0 && errno == EINTR);
    CHECK(waited == p && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(sigprocmask(SIG_UNBLOCK, &mask, NULL) == 0);
    stack_t stack = { 0 }; stack.ss_sp = malloc(SIGSTKSZ); stack.ss_size = SIGSTKSZ;
    CHECK(stack.ss_sp && sigaltstack(&stack, NULL) == 0);
    stack_t disable = { .ss_flags = SS_DISABLE }; CHECK(sigaltstack(&disable, NULL) == 0); free(stack.ss_sp);
    return 0;
}
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int ready, fut;
static __thread int tls;
static void *worker(void *arg)
{
    (void)arg; tls = 42;
    pthread_mutex_lock(&lock); ready++; pthread_cond_signal(&cv); pthread_mutex_unlock(&lock);
    return (void *)(intptr_t)tls;
}
static int release_parked, parked_ready, fut_ready, fut2, target_ready;
static pid_t target_tid;
static void *parked_worker(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&lock);
    parked_ready = 1; pthread_cond_broadcast(&cv);
    while (!release_parked) pthread_cond_wait(&cv, &lock);
    pthread_mutex_unlock(&lock);
    return (void *)(intptr_t)17;
}
static void *futex_waiter(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&lock); fut_ready = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&lock);
    return (void *)(intptr_t)syscall(SYS_futex, &fut, FUTEX_WAIT, 0, NULL, NULL, 0);
}
static void *tgkill_waiter(void *unused)
{
    (void)unused;
    sigset_t mask; sigemptyset(&mask); sigaddset(&mask, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &mask, NULL)) return (void *)(intptr_t)1;
    pthread_mutex_lock(&lock); target_tid = (pid_t)syscall(SYS_gettid);
    target_ready = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&lock);
    siginfo_t info; struct timespec timeout = { 3, 0 };
    int sig = sigtimedwait(&mask, &info, &timeout);
    /* Linux WSL reports SI_USER here (code 0), while native tgkill reports
     * SI_TKILL; sender PID and delivery to this waiting TID are invariant. */
    if (sig != SIGUSR1 || info.si_pid != getpid()) {
        fprintf(stderr, "tgkill sig=%d code=%d sender=%d self=%d errno=%d\n",
                sig, info.si_code, info.si_pid, getpid(), errno);
        return (void *)(intptr_t)1;
    }
    return NULL;
}

static int threads_futex(void)
{
    pthread_t threads[4];
    for (int i=0; i<4; ++i) CHECK(!pthread_create(&threads[i], NULL, worker, NULL));
    pthread_mutex_lock(&lock);
    while (ready != 4) CHECK(!pthread_cond_wait(&cv, &lock));
    pthread_mutex_unlock(&lock);
    for (int i=0; i<4; ++i) { void *ret = NULL; CHECK(!pthread_join(threads[i], &ret) && (intptr_t)ret == 42); }
    CHECK(tls == 0);
    CHECK(syscall(SYS_futex, &fut, FUTEX_WAKE, 1, NULL, NULL, 0) == 0);
    CHECK(syscall(SYS_futex, &fut, FUTEX_WAIT, 1, NULL, NULL, 0) == -1 && errno == EAGAIN);
    pthread_t parked, early, waiter, targeted;
    CHECK(!pthread_create(&parked, NULL, parked_worker, NULL));
    pthread_mutex_lock(&lock);
    while (!parked_ready) CHECK(!pthread_cond_wait(&cv, &lock));
    pthread_mutex_unlock(&lock);
    CHECK(!pthread_create(&early, NULL, worker, NULL));
    void *ret = NULL;
    CHECK(!pthread_join(early, &ret) && (intptr_t)ret == 42 && !release_parked);
    /* POSIX fork from a process with another live thread: the child uses only _exit. */
    pid_t p = fork(); CHECK(p >= 0);
    if (p == 0) _exit(19);
    int st; CHECK(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 19);
    pthread_mutex_lock(&lock); release_parked = 1; pthread_cond_signal(&cv); pthread_mutex_unlock(&lock);
    CHECK(!pthread_join(parked, &ret) && (intptr_t)ret == 17);
    CHECK(!pthread_create(&waiter, NULL, futex_waiter, NULL));
    pthread_mutex_lock(&lock);
    while (!fut_ready) CHECK(!pthread_cond_wait(&cv, &lock));
    pthread_mutex_unlock(&lock);
    int moved = 0;
    struct timespec nap = { 0, 1000000 };
    for (int n = 0; n < 100 && !moved; ++n) {
        long rc = syscall(SYS_futex, &fut, FUTEX_CMP_REQUEUE, 0, 1, &fut2, 0);
        CHECK(rc >= 0);
        moved = rc == 1;
        if (!moved) nanosleep(&nap, NULL);
    }
    if (!moved) syscall(SYS_futex, &fut, FUTEX_WAKE, 1, NULL, NULL, 0);
    else CHECK(syscall(SYS_futex, &fut2, FUTEX_WAKE, 1, NULL, NULL, 0) == 1);
    CHECK(!pthread_join(waiter, &ret) && (intptr_t)ret == 0 && moved);
    CHECK(!pthread_create(&targeted, NULL, tgkill_waiter, NULL));
    pthread_mutex_lock(&lock);
    while (!target_ready) CHECK(!pthread_cond_wait(&cv, &lock));
    pid_t tid = target_tid;
    pthread_mutex_unlock(&lock);
    CHECK(syscall(SYS_tgkill, getpid(), tid, SIGUSR1) == 0);
    CHECK(!pthread_join(targeted, &ret) && (intptr_t)ret == 0);
    return 0;
}
static int mmap_cow(void)
{
    long pg = sysconf(_SC_PAGESIZE); CHECK(pg >= 4096);
    char *a = mmap(NULL, (size_t)pg * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(a != MAP_FAILED && a[0] == 0); a[0] = 51;
    pid_t p = fork(); CHECK(p >= 0);
    if (p == 0) { if (a[0] != 51) _exit(1); a[0] = 29; _exit(a[0] == 29 ? 0 : 1); }
    int st; CHECK(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0 && a[0] == 51);
    CHECK(mprotect(a, pg, PROT_READ) == 0); CHECK(a[0] == 51);
    CHECK(mprotect(a, pg, PROT_READ | PROT_WRITE) == 0);
    CHECK(madvise(a, pg, MADV_DONTNEED) == 0 && a[0] == 0);
    char *b = mremap(a, (size_t)pg * 2, (size_t)pg * 3, MREMAP_MAYMOVE);
    CHECK(b != MAP_FAILED && b[0] == 0); CHECK(munmap(b, (size_t)pg * 3) == 0);
    char path[] = "/tmp/bat-map-XXXXXX"; int fd = mkstemp(path); CHECK(fd >= 0);
    CHECK(write(fd, "A", 1) == 1);
    b = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(b != MAP_FAILED && b[0] == 'A'); b[0] = 'B'; CHECK(msync(b, pg, MS_SYNC) == 0);
    char ch; CHECK(pread(fd, &ch, 1, 0) == 1 && ch == 'B');
    char *private = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(private != MAP_FAILED && private[0] == 'B');
    p = fork(); CHECK(p >= 0);
    if (!p) { private[0] = 'C'; _exit(private[0] == 'C' ? 0 : 1); }
    CHECK(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(private[0] == 'B' && pread(fd, &ch, 1, 0) == 1 && ch == 'B');
    CHECK(munmap(private, pg) == 0);
    CHECK(munmap(b, pg) == 0 && close(fd) == 0 && unlink(path) == 0);
    return 0;
}
static int pipes(void)
{
    int f[2]; CHECK(pipe2(f, O_NONBLOCK) == 0);
    struct pollfd pp = { .fd = f[1], .events = POLLOUT };
    CHECK(poll(&pp, 1, 50) == 1 && (pp.revents & POLLOUT));
    CHECK(write(f[1], "Z", 1) == 1);
    fd_set rd; FD_ZERO(&rd); FD_SET(f[0], &rd); struct timeval tv = { 0, 50000 };
    CHECK(select(f[0] + 1, &rd, NULL, NULL, &tv) == 1);
    char ch; CHECK(read(f[0], &ch, 1) == 1 && ch == 'Z');
    CHECK(read(f[0], &ch, 1) == -1 && errno == EAGAIN);
    close(f[0]);
    struct sigaction sa = { .sa_handler = trap }; CHECK(sigaction(SIGPIPE, &sa, NULL) == 0);
    CHECK(write(f[1], "Z", 1) == -1 && errno == EPIPE && seen == SIGPIPE);
    close(f[1]); return 0;
}
static int file_io_ops(void)
{
    const char *dir = getenv("BAT_IO");
    CHECK(dir != NULL);
    CHECK(mkdir(dir, 0755) == 0 || errno == EEXIST);
    char path[512], moved[512], linkpath[512];
    CHECK(snprintf(path, sizeof(path), "%s/ops", dir) < (int)sizeof(path));
    CHECK(snprintf(moved, sizeof(moved), "%s/renamed", dir) < (int)sizeof(moved));
    CHECK(snprintf(linkpath, sizeof(linkpath), "%s/link", dir) < (int)sizeof(linkpath));
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "abcdef", 6) == 6);
    CHECK(pwrite(fd, "Z", 1, 2) == 1);
    char buf[8] = { 0 };
    CHECK(pread(fd, buf, 6, 0) == 6 && !strcmp(buf, "abZdef"));
    CHECK(fsync(fd) == 0 && ftruncate(fd, 3) == 0);
    struct stat st; CHECK(fstat(fd, &st) == 0 && st.st_size == 3);
    CHECK(close(fd) == 0);
    fd = open(path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && write(fd, "!", 1) == 1 && close(fd) == 0);
    CHECK(rename(path, moved) == 0 && symlink("renamed", linkpath) == 0);
    fd = open(linkpath, O_RDONLY);
    CHECK(fd >= 0 && read(fd, buf, sizeof(buf)) == 4 && !memcmp(buf, "abZ!", 4));
    CHECK(close(fd) == 0 && unlink(linkpath) == 0 && unlink(moved) == 0);
    CHECK(rmdir(dir) == 0);
    return 0;
}

static int misc(void)
{
    struct rlimit old; CHECK(getrlimit(RLIMIT_NOFILE, &old) == 0);
    CHECK(setrlimit(RLIMIT_NOFILE, &old) == 0);
    CHECK(prctl(PR_SET_NAME, "bat-misc") == 0);
    char name[16]; CHECK(prctl(PR_GET_NAME, name) == 0 && !strcmp(name, "bat-misc"));
    char b[16]; CHECK(syscall(SYS_getrandom, b, sizeof(b), 0) == sizeof(b));
    struct timespec a, z; CHECK(clock_gettime(CLOCK_MONOTONIC, &a) == 0);
    struct timespec delay = { 0, 1000000 }; CHECK(nanosleep(&delay, NULL) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &z) == 0);
    CHECK(z.tv_sec > a.tv_sec || (z.tv_sec == a.tv_sec && z.tv_nsec > a.tv_nsec));
    return 0;
}
int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "signals")) return signals();
    if (!strcmp(argv[1], "threads_futex")) return threads_futex();
    if (!strcmp(argv[1], "fork_process")) return fork_process();
    if (!strcmp(argv[1], "mask_exec")) {
        sigset_t inherited; struct sigaction cur;
        CHECK(sigprocmask(SIG_SETMASK, NULL, &inherited) == 0);
        CHECK(sigaction(SIGUSR1, NULL, &cur) == 0);
        return sigismember(&inherited, SIGUSR2) && cur.sa_handler == SIG_DFL ? 0 : 1;
    }
    if (!strcmp(argv[1], "mmap_cow")) return mmap_cow();
    if (!strcmp(argv[1], "pipes")) return pipes();
    if (!strcmp(argv[1], "file_io_ops")) return file_io_ops();
    if (!strcmp(argv[1], "misc")) return misc();
    return 2;
}
