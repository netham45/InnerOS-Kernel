/* SPDX-License-Identifier: GPL-2.0 */
/* Build on kvmhost: cc -O2 -static -pthread -Wall -Wextra -Werror -o futex-smp this-file.c */
#define _GNU_SOURCE
#include <assert.h>
#include <elf.h>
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
#include <sys/uio.h>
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

enum { IA32_FUTEX_TIME32 = 240, IA32_FUTEX_TIME64 = 422 };

static int fx32_call(uint32_t nr, uint32_t va, uint32_t op, uint32_t n,
                     uint32_t a4, uint32_t va2, uint32_t bits)
{
    register uint64_t arg6 asm("rbp") = UINT64_C(0xbad0000000000000) | bits;
    uint64_t rawva = UINT64_C(0xdead000000000000) | va;

    asm volatile("int $0x80" : "+a"(nr) : "b"(rawva), "c"(op), "d"(n), "r"(arg6),
                 "S"(a4), "D"(va2) : "memory", "r8", "r9", "r10", "r11", "cc");
    return (int32_t)nr;
}

static int fx32(uint32_t va, uint32_t op, uint32_t n, uint32_t bits)
{
    return fx32_call(IA32_FUTEX_TIME32, va, op, n, 0, 0, bits);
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

static struct {
    word a, b;
    struct { int32_t sec, nsec; } time32;
    struct { int64_t sec, nsec; } time64;
} matrix;
static uint64_t errno_digest = UINT64_C(1469598103934665603);


static long matrix_call(unsigned abi, word *p, int op, int val,
                        uintptr_t a4, word *p2, unsigned bits)
{
    if (abi == 2)
        return fx(p, op, val, a4, p2, bits);
    return fx32_call(abi ? IA32_FUTEX_TIME64 : IA32_FUTEX_TIME32,
                     (uintptr_t)p, op, val, a4, (uintptr_t)p2, bits);
}

static void matrix_expect(unsigned abi, word *p, int op, int val,
                          uintptr_t a4, word *p2, unsigned bits, long expected)
{
    long actual = matrix_call(abi, p, op, val, a4, p2, bits);
    if (actual != expected) {
        fprintf(stderr, "futex matrix: abi=%s op=%#x uaddr=%p val=%d arg4=%#lx uaddr2=%p val3=%#x: got %ld, wanted %ld\n",
                (const char *[]){"int80-time32", "int80-time64", "syscall-x64"}[abi],
                op, (void *)p, val, (unsigned long)a4, (void *)p2, bits, actual, expected);
        abort();
    }
    /* Stable fingerprint for comparison with native Linux and both VM paths. */
    errno_digest = (errno_digest ^ (uint64_t)(uint32_t)actual) * UINT64_C(1099511628211);
}
static void realtime_cond(void);


static void errno_matrix(void)
{
    word *a = &matrix.a, *b = &matrix.b;
    assert((uintptr_t)&matrix + sizeof(matrix) <= UINT32_MAX);
    for (unsigned abi = 0; abi < 3; ++abi) {
        uintptr_t timeout = abi ? (uintptr_t)&matrix.time64 : (uintptr_t)&matrix.time32;
        uintptr_t bad = UINT32_MAX - 15;

        for (unsigned flags = 0; flags < 4; ++flags) {
            int f = flags << 7;  /* FUTEX_PRIVATE_FLAG and FUTEX_CLOCK_REALTIME */
            int rt = f & FUTEX_CLOCK_REALTIME;

            for (int cmd = 0; cmd < FUTEX_PRIVATE_FLAG; ++cmd) {
                uintptr_t arg4 = 0;
                unsigned bits = 1;
                int val = 1;
                long expected = -ENOSYS;

                atomic_store(a, 0);
                atomic_store(b, 0);
                switch (cmd) {
                case FUTEX_WAIT:
                    if (!rt)
                        expected = -EAGAIN;
                    arg4 = timeout;
                    break;
                case FUTEX_WAIT_BITSET:
                case FUTEX_WAIT_REQUEUE_PI:
                    expected = -EAGAIN;
                    arg4 = timeout;
                    break;
                case FUTEX_WAKE:
                case FUTEX_WAKE_BITSET:
                case FUTEX_REQUEUE:
                    if (!rt)
                        expected = 0;
                    break;
                case FUTEX_CMP_REQUEUE:
                    if (!rt)
                        expected = -EAGAIN;
                    break;
                case FUTEX_CMP_REQUEUE_PI:
                    if (!rt)
                        expected = -EAGAIN;
                    break;
                case FUTEX_WAKE_OP:
                    if (!rt)
                        expected = 0;
                    bits = FUTEX_OP(FUTEX_OP_ADD, 2, FUTEX_OP_CMP_EQ, 0);
                    break;
                case FUTEX_LOCK_PI:
                case FUTEX_TRYLOCK_PI:
                    if (!rt)
                        expected = 0;
                    break;
                case FUTEX_LOCK_PI2:
                    expected = 0;
                    arg4 = timeout;
                    break;
                case FUTEX_UNLOCK_PI:
                    if (!rt)
                        expected = -EPERM;
                    break;
                }
                matrix_expect(abi, a, cmd | f, val, arg4, b, bits, expected);
                if (expected == 0 && (cmd == FUTEX_LOCK_PI || cmd == FUTEX_TRYLOCK_PI || cmd == FUTEX_LOCK_PI2)) {
                    matrix_expect(abi, a, FUTEX_TRYLOCK_PI | (f & FUTEX_PRIVATE_FLAG), 0, 0, NULL, 0, -EDEADLK);
                    matrix_expect(abi, a, FUTEX_UNLOCK_PI | (f & FUTEX_PRIVATE_FLAG), 0, 0, NULL, 0, 0);
                }
                if (cmd == FUTEX_WAKE_OP)
                    assert(atomic_load(b) == (rt ? 0 : 2));
            }

            /* Timer expiry vs mismatch, validation order, pointer errors, and bitset handling. */
            atomic_store(a, 0);
            matrix_expect(abi, a, FUTEX_WAIT_BITSET | f, 0, timeout, NULL, MASK31, -ETIMEDOUT);
            matrix_expect(abi, a, FUTEX_WAIT_REQUEUE_PI | f, 0, timeout, b, 0, -ETIMEDOUT);
            matrix_expect(abi, a, FUTEX_WAIT_BITSET | f, 1, timeout, NULL, 0, -EINVAL);
            matrix_expect(abi, a, FUTEX_WAIT_BITSET | f, 1, bad, NULL, MASK31, -EFAULT);
            matrix.time32.nsec = matrix.time64.nsec = 1000000000;
            matrix_expect(abi, a, FUTEX_WAIT_BITSET | f, 1, timeout, NULL, MASK31, -EINVAL);
            matrix.time32.nsec = matrix.time64.nsec = 0;
            matrix_expect(abi, a, FUTEX_WAKE_BITSET | f, 1, bad, b, 0, rt ? -ENOSYS : -EINVAL);
            matrix_expect(abi, (void *)((uintptr_t)a + 1), FUTEX_WAKE | f, 1, bad, b, 0, rt ? -ENOSYS : -EINVAL);
            if (!rt) {
                matrix_expect(abi, a, FUTEX_WAIT | f, 0, timeout, NULL, 0, -ETIMEDOUT);
                matrix_expect(abi, a, FUTEX_WAIT | f, 1, timeout, NULL, 0, -EAGAIN);
                matrix_expect(abi, (void *)bad, FUTEX_WAIT | f, 0, timeout, NULL, 0, -EFAULT);
                matrix_expect(abi, a, FUTEX_WAKE | f, -1, bad, b, 0, 0);
                matrix_expect(abi, a, FUTEX_WAKE_BITSET | f, 0, bad, b, MASK31, 0);
                matrix_expect(abi, a, FUTEX_WAKE_OP | f, 1, 1, b, UINT32_C(0xf0000000), -ENOSYS);
                matrix_expect(abi, a, FUTEX_CMP_REQUEUE_PI | f, 0, 1, b, 0, -EINVAL);
            }
            matrix_expect(abi, a, 0x400 | FUTEX_WAKE | f, 1, 0, NULL, 0, -ENOSYS);
        }
    }
    realtime_cond();
    printf("errno-matrix digest=%016llx\n", (unsigned long long)errno_digest);
}

static void vector_and_robust(void)
{
    word *a = &matrix.a;
    struct futex_waitv waiter = {
        .val = 1, .uaddr = (uintptr_t)a,
        .flags = FUTEX_32 | FUTEX_PRIVATE_FLAG,
    };
    struct timespec expired = { 0, 0 };
    struct robust_list_head *head;
    size_t len;

    atomic_store(a, 0);
    matrix_expect(2, a, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 1,
                  (uintptr_t)&expired, NULL, FUTEX_BITSET_MATCH_ANY, -EAGAIN);
#ifdef SYS_futex_waitv
    assert(syscall(SYS_futex_waitv, &waiter, 1, 0, &expired, CLOCK_MONOTONIC) == -1 && errno == EAGAIN);
    waiter.val = 0;
    assert(syscall(SYS_futex_waitv, &waiter, 1, 0, &expired, CLOCK_MONOTONIC) == -1 && errno == ETIMEDOUT);
    assert(syscall(SYS_futex_waitv, &waiter, 1, 0, &expired, CLOCK_REALTIME) == -1 && errno == ETIMEDOUT);
    waiter.flags = 0;
    assert(syscall(SYS_futex_waitv, &waiter, 1, 0, NULL, CLOCK_MONOTONIC) == -1 && errno == EINVAL);
    assert(syscall(SYS_futex_waitv, &waiter, 0, 0, NULL, CLOCK_MONOTONIC) == -1 && errno == EINVAL);
    waiter.flags = FUTEX_32 | FUTEX_PRIVATE_FLAG;
    assert(syscall(SYS_futex_waitv, &waiter, 1, 1, NULL, CLOCK_MONOTONIC) == -1 && errno == EINVAL);
    assert(syscall(SYS_futex_waitv, &waiter, 1, 0, &expired, CLOCK_TAI) == -1 && errno == EINVAL);
#endif
    assert(syscall(SYS_get_robust_list, 0, &head, &len) == 0);
    assert(len == sizeof(*head));
    assert(syscall(SYS_set_robust_list, head, len - 1) == -1 && errno == EINVAL);
    assert(syscall(SYS_get_robust_list, 0, (void *)1, &len) == -1 && errno == EFAULT);
    assert(syscall(SYS_get_robust_list, INT_MAX, &head, &len) == -1 && errno == ESRCH);
}

static word direct_word, direct_ready;
static pthread_mutex_t cond_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond_variable = PTHREAD_COND_INITIALIZER;
static word cond_ready;
static int cond_done;

static void *direct_realtime_waiter(void *unused)
{
    (void)unused;
    atomic_store_explicit(&direct_ready, 1, memory_order_release);
    assert(fx(&direct_word, WAIT_BITS | FUTEX_CLOCK_REALTIME, 0, 0,
              NULL, FUTEX_BITSET_MATCH_ANY) == 0);
    return NULL;
}

static word interrupted_word, interrupted_dst, interrupted_ready;

static void signal_noop(int signal_number)
{
    (void)signal_number;
}

static void *interrupted_realtime_waiter(void *unused)
{
    (void)unused;
    atomic_store_explicit(&interrupted_ready, 1, memory_order_release);
    return (void *)(intptr_t)fx(&interrupted_word,
                                WAIT_BITS | FUTEX_CLOCK_REALTIME,
                                0, 0, NULL, FUTEX_BITSET_MATCH_ANY);
}


static void *condition_waiter(void *unused)
{
    (void)unused;
    assert(pthread_mutex_lock(&cond_mutex) == 0);
    atomic_store_explicit(&cond_ready, 1, memory_order_release);
    while (!cond_done)
        assert(pthread_cond_wait(&cond_variable, &cond_mutex) == 0);
    assert(pthread_mutex_unlock(&cond_mutex) == 0);
    return NULL;
}

static void realtime_cond(void)
{
    pthread_t thread;
    assert(pthread_create(&thread, NULL, direct_realtime_waiter, NULL) == 0);
    while (!atomic_load_explicit(&direct_ready, memory_order_acquire))
        sched_yield();
    for (;;) {
        long woke = fx(&direct_word, WAKE_BITS, 1, 0, NULL,
                       FUTEX_BITSET_MATCH_ANY);
        assert(woke == 0 || woke == 1);
        if (woke == 1)
            break;
        sched_yield();
    }
    assert(pthread_join(thread, NULL) == 0);
    {
        struct sigaction action = { .sa_handler = signal_noop }, previous;
        void *result;
        assert(sigemptyset(&action.sa_mask) == 0);
        assert(sigaction(SIGUSR1, &action, &previous) == 0);
        assert(pthread_create(&thread, NULL, interrupted_realtime_waiter, NULL) == 0);
        while (!atomic_load_explicit(&interrupted_ready, memory_order_acquire))
            sched_yield();
        for (;;) {
            long moved = fx(&interrupted_word, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG,
                            0, 1, &interrupted_dst, 0);
            assert(moved == 0 || moved == 1);
            if (moved == 1)
                break;  /* Exactly one linked waiter proves signal occurs in the wait. */
            sched_yield();
        }
        assert(pthread_kill(thread, SIGUSR1) == 0);
        assert(pthread_join(thread, &result) == 0);
        assert((intptr_t)result == -EINTR);
        assert(sigaction(SIGUSR1, &previous, NULL) == 0);
    }
    assert(pthread_create(&thread, NULL, condition_waiter, NULL) == 0);
    while (!atomic_load_explicit(&cond_ready, memory_order_acquire))
        sched_yield();
    assert(pthread_mutex_lock(&cond_mutex) == 0);
    cond_done = 1;
    assert(pthread_cond_signal(&cond_variable) == 0);
    assert(pthread_mutex_unlock(&cond_mutex) == 0);
    assert(pthread_join(thread, NULL) == 0);
    assert(pthread_cond_destroy(&cond_variable) == 0);
    assert(pthread_mutex_destroy(&cond_mutex) == 0);
    puts("realtime-wait: PASS");
}

/* Stop/continue and ptrace attach/detach can interrupt a private, untimed
 * FUTEX_WAIT_BITSET without delivering a userspace handler.  In both cases
 * the waiter must restart its futex, not escape into another syscall. */
struct restart_wait_state {
    word futex, ready, release;
};

static void *restart_waker(void *arg)
{
    struct restart_wait_state *state = arg;
    const struct timespec pause = { .tv_nsec = 1000000 };

    while (!atomic_load_explicit(&state->release, memory_order_acquire))
        sched_yield();
    for (;;) {
        long woke = fx(&state->futex, WAKE, 1, 0, NULL, 0);
        assert(woke == 0 || woke == 1);
        if (woke == 1)
            return NULL;
        nanosleep(&pause, NULL);
    }
}

static void restart_wait_case(int use_ptrace, int compat)
{
    struct restart_wait_state *state = mmap(NULL, sizeof(*state),
        PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS |
        (compat ? MAP_32BIT : 0), -1, 0);
    const struct timespec pause = { .tv_nsec = 1000000 };
    struct timespec start, now;
    int status;
    pid_t child;

    assert(state != MAP_FAILED);
    if (compat)
        assert((uintptr_t)state + sizeof(*state) <= UINT32_MAX);
    child = fork();
    assert(child >= 0);
    if (!child) {
        pthread_t waker;
        long ret;

        assert(pthread_create(&waker, NULL, restart_waker, state) == 0);
        atomic_store_explicit(&state->ready, 1, memory_order_release);
        ret = compat ?
            fx32_call(IA32_FUTEX_TIME32, (uintptr_t)&state->futex,
                      WAIT_BITS | FUTEX_CLOCK_REALTIME, 0, 0, 0,
                      FUTEX_BITSET_MATCH_ANY) :
            fx(&state->futex, WAIT_BITS | FUTEX_CLOCK_REALTIME, 0,
               0, NULL, FUTEX_BITSET_MATCH_ANY);
        if (ret)
            fprintf(stderr, "restart-%s-%s futex unexpectedly returned %ld\n",
                    use_ptrace ? "ptrace" : "stop", compat ? "int80" : "x64", ret);
        _exit(ret != 0);
    }
    while (!atomic_load_explicit(&state->ready, memory_order_acquire))
        sched_yield();
    {
        const struct timespec queued = { .tv_nsec = 20000000 };
        nanosleep(&queued, NULL);
    }
    if (use_ptrace) {
        assert(ptrace(PTRACE_ATTACH, child, 0, 0) == 0);
        assert(waitpid(child, &status, __WALL) == child && WIFSTOPPED(status));
        assert(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    } else {
        assert(kill(child, SIGSTOP) == 0);
        assert(waitpid(child, &status, WUNTRACED) == child &&
               WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
        assert(kill(child, SIGCONT) == 0);
    }
    atomic_store_explicit(&state->release, 1, memory_order_release);
    assert(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    for (;;) {
        pid_t ended = waitpid(child, &status, WNOHANG);
        assert(ended == 0 || ended == child);
        if (ended == child)
            break;
        assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
        if (now.tv_sec - start.tv_sec > 3) {
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            fprintf(stderr, "restart-%s-%s waiter did not resume\n",
                    use_ptrace ? "ptrace" : "stop", compat ? "int80" : "x64");
            abort();
        }
        nanosleep(&pause, NULL);
    }
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(munmap(state, sizeof(*state)) == 0);
}

static void restart_nohandler(void)
{
    for (int compat = 0; compat < 2; compat++) {
        restart_wait_case(0, compat);
        restart_wait_case(1, compat);
    }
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

/* Remote FP regset requests may fail when the native backend only permits
 * self-owned FPU access.  The failure belongs to the ptracer, not the stopped
 * tracee's futex syscall.  Native Linux permits the request; test both paths. */
static void ptrace_remote_xstate_wait(void)
{
    const int op = FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME;
    word *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t p;
    int status, regset_errno = 0;
    unsigned char image[8192];
    struct iovec io = { .iov_base = image, .iov_len = sizeof(image) };
    struct user_regs_struct regs;

    assert(shared != MAP_FAILED);
    atomic_store(shared, 0);
    p = fork();
    assert(p >= 0);
    if (!p) {
        long ret;
        assert(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0);
        raise(SIGSTOP);
        ret = fx(shared, op, 0, 0, NULL, FUTEX_BITSET_MATCH_ANY);
        if (ret)
            fprintf(stderr, "ptrace-xstate futex unexpectedly returned %ld\n", ret);
        _exit(ret != 0);
    }
    assert(waitpid(p, &status, 0) == p && WIFSTOPPED(status));
    assert(ptrace(PTRACE_SETOPTIONS, p, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL) == 0);
    for (;;) {
        assert(ptrace(PTRACE_SYSCALL, p, 0, 0) == 0);
        assert(waitpid(p, &status, 0) == p && WIFSTOPPED(status));
        assert(WSTOPSIG(status) == (SIGTRAP | 0x80));
        assert(ptrace(PTRACE_GETREGS, p, 0, &regs) == 0);
        if (regs.orig_rax == SYS_futex && (int)regs.rsi == op &&
            (long)regs.rax == -ENOSYS)
            break;
    }
    if (ptrace(PTRACE_GETREGSET, p, (void *)(uintptr_t)NT_X86_XSTATE, &io) < 0) {
        regset_errno = errno;
        assert(regset_errno == ESRCH);
    }
    assert(ptrace(PTRACE_CONT, p, 0, 0) == 0);
    for (unsigned spins = 0; fx(shared, FUTEX_WAKE, 1, 0, NULL, 0) == 0; ++spins) {
        if (!(spins & 255))
            assert(waitpid(p, &status, WNOHANG) == 0);
        sched_yield();
    }
    assert(waitpid(p, &status, 0) == p && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(munmap(shared, sizeof(*shared)) == 0);
    printf("ptrace-xstate: regset errno=%d, futex wake=0\n", regset_errno);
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
        {"abi", abi}, {"errno-matrix", errno_matrix}, {"waitv-robust", vector_and_robust},
        {"migration", migratory_waker}, {"robust", exit_cleanup},
        {"ptrace", tracing}, {"ptrace-xstate", ptrace_remote_xstate_wait},
        {"seccomp", filters}, {"signals", signals_and_timers},
        {"restart-nohandler", restart_nohandler}, {"private-mm", private_mm},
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
