/* SPDX-License-Identifier: GPL-2.0 */
/* Build on kvmhost: cc -O2 -static -pthread -Wall -Wextra -Werror -o futex-smp this-file.c */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define WAKE (FUTEX_WAKE | FUTEX_PRIVATE_FLAG)
#define WAIT (FUTEX_WAIT | FUTEX_PRIVATE_FLAG)
#define WAKE_BITS (FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG)
#define WAIT_BITS (FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG)
#define MASK31 UINT32_C(0x80000000)
typedef _Atomic int word;

static long fx(word *p, int op, int n, uintptr_t a4, word *p2, unsigned bits)
{
    long r = syscall(SYS_futex, p, (long)op, (long)n, a4, p2, (unsigned long)bits);
    return r < 0 ? -errno : r;
}

static int fx32(uint32_t va, uint32_t op, uint32_t n, uint32_t bits)
{
    uint32_t r = 240;
    register uint64_t arg6 asm("rbp") = UINT64_C(0xbad0000000000000) | bits;
    uint64_t rawva = UINT64_C(0xdead000000000000) | va;

    asm volatile("int $0x80" : "+a"(r) : "b"(rawva), "c"(op), "d"(n), "r"(arg6),
                 "S"(0), "D"(0) : "memory", "r8", "r9", "r10", "r11", "cc");
    return (int)r;
}

static void abi(void)
{
    word *unmapped = (word *)UINT64_C(0x40000000);
    printf("abi pid=%ld\n", syscall(SYS_gettid));
    assert(fx(unmapped, WAKE, 0, ULONG_MAX, (word *)-1, 0) == 0);
    assert(fx(unmapped, WAKE, -1, ULONG_MAX, (word *)-1, 0) == 0);
    assert(fx(unmapped, WAKE_BITS, INT_MAX, ULONG_MAX, (word *)-1, MASK31) == 0);
    assert(fx(unmapped, WAKE_BITS, INT_MAX, 0, NULL, 0) == -EINVAL);
    assert(fx((void *)((uintptr_t)unmapped + 1), WAKE, 1, 0, NULL, 0) == -EINVAL);
    assert(fx((word *)UINT64_C(0x7ffffffff000), WAKE, 1, 0, NULL, 0) == -EFAULT);
    assert(fx((word *)UINT64_C(0x7fffffffeffc), WAKE, 1, 0, NULL, 0) == 0);
    assert(fx((word *)(UINTPTR_MAX - 3), WAKE, 1, 0, NULL, 0) == -EFAULT);
    assert(fx(unmapped, WAKE | FUTEX_CLOCK_REALTIME, 1, 0, NULL, 0) == -ENOSYS);
    assert(fx32(0xffffe000U, WAKE, 0, 0) == 0);  /* ELF64 address window even with int80 */
    assert(fx32(0x40000000, WAKE_BITS, -1, MASK31) == 0);
    assert(fx32(0x40000000, WAKE_BITS, 1, 0) == -EINVAL);
    assert(fx32(0x40000001, WAKE, 1, 0) == -EINVAL);
}

static word src, dst;
static struct timespec deadline;
static void *sleep_on_src(void *arg)
{
    (void)arg;
    assert(fx(&src, WAIT_BITS, 0, (uintptr_t)&deadline, NULL, MASK31) == 0);
    return NULL;
}

static pthread_t queued_bitset(void)
{
    pthread_t t;
    assert(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
    deadline.tv_sec += 5;
    assert(pthread_create(&t, NULL, sleep_on_src, NULL) == 0);
    /* No hand-wave sleep: a successful requeue proves the waiter is linked. */
    for (;;) {
        long r = fx(&src, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 0, 1, &dst, 0);
        assert(r == 0 || r == 1);
        if (r == 1)
            return t;
        sched_yield();
    }
}

static void wake_queued(pthread_t sleeper)
{
    assert(fx(&dst, WAKE_BITS, 1, 0, NULL, 1) == 0);
    assert(fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) == 1);
    assert(pthread_join(sleeper, NULL) == 0);
}

static int vfork_wake(void *arg)
{
    (void)arg;
    if (fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) != 1)
        _exit(1);
    execl("/proc/self/exe", "futex-smp", "after-exec", (char *)NULL);
    _exit(2);
}

static void private_mm(void)
{
    pthread_t sleeper = queued_bitset();
    int status;
    pid_t p = fork();
    assert(p >= 0);
    if (!p)
        _exit(fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) != 0);
    assert(waitpid(p, &status, 0) == p && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* An explicit stack avoids using the parent's C stack under CLONE_VM. */
    size_t size = 65536;
    char *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    assert(stack != MAP_FAILED);
    p = clone(vfork_wake, stack + size, CLONE_VM | CLONE_VFORK | SIGCHLD, NULL);
    assert(p > 0);
    assert(waitpid(p, &status, 0) == p && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(pthread_join(sleeper, NULL) == 0);
    assert(munmap(stack, size) == 0);
}

static word turn, ack;
static void *racing_waiter(void *arg)
{
    struct timespec timeout = { .tv_sec = 2 };
    int n = *(int *)arg;
    for (int i = 0; i < n; i++) {
        while (atomic_load_explicit(&turn, memory_order_acquire) == i) {
            long r = fx(&turn, WAIT, i, (uintptr_t)&timeout, NULL, 0);
            assert(r == 0 || r == -EAGAIN);
        }
        atomic_store_explicit(&ack, i + 1, memory_order_release);
    }
    return NULL;
}

static void migratory_waker(void)
{
    enum { ROUNDS = 2048 };
    cpu_set_t available, one;
    int cpus[CPU_SETSIZE], nr = 0, n = ROUNDS;
    unsigned aux, previous_aux = 0, migrations = 0;
    pthread_t t;

    assert(sched_getaffinity(0, sizeof(available), &available) == 0);
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
        if (CPU_ISSET(cpu, &available))
            cpus[nr++] = cpu;
    assert(nr >= 2);
    assert(pthread_create(&t, NULL, racing_waiter, &n) == 0);
    for (int i = 0; i < n; i++) {
        if ((i & 63) == 0) {
            int cpu = cpus[(i >> 6) % nr];
            CPU_ZERO(&one);
            CPU_SET(cpu, &one);
            assert(sched_setaffinity(0, sizeof(one), &one) == 0);
            unsigned observed;
            assert(syscall(SYS_getcpu, &observed, NULL, NULL) == 0 && observed == (unsigned)cpu);
        }
        (void)__rdtscp(&aux);
        if (i && aux != previous_aux)
            migrations++;
        previous_aux = aux;
        atomic_store_explicit(&turn, i + 1, memory_order_release);
        long r = fx(&turn, WAKE, 1, 0, NULL, 0);
        assert(r == 0 || r == 1);
        while (atomic_load_explicit(&ack, memory_order_acquire) != i + 1)
            _mm_pause();
    }
    assert(pthread_join(t, NULL) == 0);
    assert(sched_setaffinity(0, sizeof(available), &available) == 0);
    assert(migrations > 0);
    printf("migration: %d rounds, %d guest CPUs, %u native TSC_AUX changes\n", n, nr, migrations);
}

static pthread_mutex_t robust;
static word robust_ready;
static void *robust_owner(void *arg)
{
    struct timespec pause = { .tv_nsec = 10000000 };
    (void)arg;
    assert(pthread_mutex_lock(&robust) == 0);
    atomic_store(&robust_ready, 1);
    nanosleep(&pause, NULL);  /* main enters pthread_join before CHILD_CLEARTID */
    return NULL;
}

static void exit_cleanup(void)
{
    pthread_mutexattr_t a;
    pthread_t t;
    assert(pthread_mutexattr_init(&a) == 0);
    assert(pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST) == 0);
    assert(pthread_mutex_init(&robust, &a) == 0);
    assert(pthread_create(&t, NULL, robust_owner, NULL) == 0);
    while (!atomic_load(&robust_ready))
        _mm_pause();
    assert(pthread_join(t, NULL) == 0);
    assert(pthread_mutex_lock(&robust) == EOWNERDEAD);
    assert(pthread_mutex_consistent(&robust) == 0);
    assert(pthread_mutex_unlock(&robust) == 0);
    assert(pthread_mutex_destroy(&robust) == 0);
    assert(pthread_mutexattr_destroy(&a) == 0);
}

static void tracing(void)
{
    int status, seen = 0;
    pid_t p = fork();
    assert(p >= 0);
    if (!p) {
        assert(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0);
        raise(SIGSTOP);
        assert(fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) == -EINVAL);
        _exit(0);
    }
    assert(waitpid(p, &status, 0) == p && WIFSTOPPED(status));
    assert(ptrace(PTRACE_SETOPTIONS, p, 0, PTRACE_O_TRACESYSGOOD) == 0);
    for (;;) {
        struct user_regs_struct r;
        assert(ptrace(PTRACE_SYSCALL, p, 0, 0) == 0);
        assert(waitpid(p, &status, 0) == p);
        if (WIFEXITED(status)) {
            assert(WEXITSTATUS(status) == 0 && seen == 1);
            break;
        }
        assert(WIFSTOPPED(status) && WSTOPSIG(status) == (SIGTRAP | 0x80));
        assert(ptrace(PTRACE_GETREGS, p, 0, &r) == 0);
        if (!seen && r.orig_rax == SYS_futex && (uint32_t)r.rsi == WAKE_BITS &&
            (uint32_t)r.r9 == MASK31) {
            seen++;
            assert(ptrace(PTRACE_POKEUSER, p, offsetof(struct user_regs_struct, r9), 0) == 0);
        }
    }
}

static word tsync_ready, tsync_done;
static void *filter_peer(void *arg)
{
    (void)arg;
    assert(fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) == 0);
    atomic_store(&tsync_ready, 1);
    while (!atomic_load(&tsync_done))
        _mm_pause();
    assert(fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) == -EPERM);
    return NULL;
}

static void filters(void)
{
    struct sock_filter insn[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_futex, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, WAKE_BITS, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog f = { .len = sizeof(insn)/sizeof(insn[0]), .filter = insn };
    int status;
    pid_t p = fork();
    assert(p >= 0);
    if (!p) {
        pthread_t t;
        assert(pthread_create(&t, NULL, filter_peer, NULL) == 0);
        while (!atomic_load(&tsync_ready))
            _mm_pause();
        assert(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
        assert(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &f) == 0);
        atomic_store(&tsync_done, 1);
        assert(fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) == -EPERM);
        assert(pthread_join(t, NULL) == 0);
        _exit(0);
    }
    assert(waitpid(p, &status, 0) == p && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static volatile sig_atomic_t saw_timer;
static void alarm_handler(int sig) { (void)sig; saw_timer = 1; }

static void signals_and_timers(void)
{
    struct sigaction sa = { .sa_handler = alarm_handler };
    struct itimerval timer = { .it_value.tv_usec = 10000 };
    assert(sigemptyset(&sa.sa_mask) == 0);
    assert(sigaction(SIGALRM, &sa, NULL) == 0);
    /* Prove timer/AST progress without relying on any new syscall entry. */
    assert(setitimer(ITIMER_REAL, &timer, NULL) == 0);
    uint64_t end = __rdtsc() + UINT64_C(4000000000);
    while (!saw_timer && __rdtsc() < end)
        _mm_pause();
    assert(saw_timer);
    saw_timer = 0;
    assert(setitimer(ITIMER_REAL, &timer, NULL) == 0);
    /* Timer expiry must kick an otherwise continuously fast caller. */
    while (!saw_timer)
        assert(fx(&dst, WAKE, 1, 0, NULL, 0) == 0);
    saw_timer = 0;
    assert(setitimer(ITIMER_REAL, &timer, NULL) == 0);
    assert(fx(&dst, WAIT, 0, 0, NULL, 0) == -EINTR && saw_timer);
}

/* Two serializing reads bracket exactly one futex, no clock syscall in the
 * sample interval. Migration samples are not compared across TSC_AUX IDs. */
#define MAX_WORKERS 8
#define SAMPLES 4096
#define COLD_WORDS (1u << 17)
static word cold[COLD_WORDS], go, ready;
static word hot[MAX_WORKERS];
static uint64_t samples[MAX_WORKERS * SAMPLES];
static unsigned sample_count[MAX_WORKERS];
static int bench_kind;

static void *bench_worker(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg, n = 0;
    uint64_t *out = &samples[id * SAMPLES];
    uint32_t rnd = id + 1;

    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go))
        _mm_pause();
    for (unsigned i = 0; i < SAMPLES; i++) {
        unsigned a, b;
        rnd = rnd * UINT32_C(1664525) + UINT32_C(1013904223);
        word *p = bench_kind == 2 ? &dst : bench_kind == 1 ? &cold[rnd >> 15] : &hot[id];
        uint64_t start = __rdtscp(&a);
        _mm_lfence();
        long r = bench_kind == 3 ? fx32((uint32_t)(uintptr_t)p, WAKE, 1, 0) :
            fx(p, bench_kind == 2 ? WAKE_BITS : WAKE, 1, 0, NULL, 1);
        uint64_t end = __rdtscp(&b);
        assert(r == 0);
        if (a == b)
            out[n++] = end - start;
    }
    sample_count[id] = n;
    return NULL;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void bench(unsigned workers, unsigned kind)
{
    unsigned n = 0;
    pthread_t t[MAX_WORKERS], sleeper;
    assert(workers > 0 && workers <= MAX_WORKERS && kind < 4);
    if (kind == 3)
        assert((uintptr_t)&hot[MAX_WORKERS - 1] <= UINT32_MAX);
    bench_kind = kind;
    if (kind == 2)
        sleeper = queued_bitset();
    for (unsigned i = 0; i < workers; i++)
        assert(pthread_create(&t[i], NULL, bench_worker, (void *)(uintptr_t)i) == 0);
    while (atomic_load(&ready) != (int)workers)
        _mm_pause();
    atomic_store(&go, 1);
    for (unsigned i = 0; i < workers; i++) {
        assert(pthread_join(t[i], NULL) == 0);
        memmove(&samples[n], &samples[i * SAMPLES], sample_count[i] * sizeof(samples[0]));
        n += sample_count[i];
    }
    if (kind == 2)
        wake_queued(sleeper);
    assert(n > workers * SAMPLES / 2);
    qsort(samples, n, sizeof(samples[0]), cmp_u64);
    printf("kind=%u workers=%u samples=%u/%u p50=%lu p95=%lu p99=%lu cycles\n", kind, workers,
           n, workers * SAMPLES, samples[n/2], samples[n*95/100], samples[n*99/100]);
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    if (argc == 4 && !strcmp(argv[1], "bench")) {
        alarm(8);
        bench(strtoul(argv[2], NULL, 10), strtoul(argv[3], NULL, 10));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "trace")) {
        printf("trace tid=%ld\n", syscall(SYS_gettid));
        for (unsigned i = 0; i < 2048; ++i)
            assert(fx(&dst, i & 1 ? WAKE : WAKE_BITS, 1, 0, NULL, MASK31) == 0);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "after-exec"))
        return fx(&dst, WAKE_BITS, 1, 0, NULL, MASK31) != 0;
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        {"abi", abi}, {"migration", migratory_waker}, {"robust", exit_cleanup},
        {"ptrace", tracing}, {"seccomp", filters}, {"signals", signals_and_timers},
        {"private-mm", private_mm},
    };
    assert(argc <= 2);
    int ran = 0;
    alarm(10);
    if (argc == 1 || !strcmp(argv[1], "queued")) {
        wake_queued(queued_bitset());
        puts("queued: PASS");
        ran++;
    }
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (argc == 1 || !strcmp(argv[1], cases[i].name)) {
            cases[i].fn();
            printf("%s: PASS\n", cases[i].name);
            ran++;
        }
    }
    assert(ran);
    return 0;
}
