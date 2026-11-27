/* Diagnostic copy of fixtures/kmod_threads.c: do not modify the production fixture. */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <cpuid.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(__x86_64__)
#error "This fixture qualifies the Linux x86-64 signal/xstate ABI"
#endif

static _Thread_local volatile sig_atomic_t tls_cookie;
static _Thread_local volatile sig_atomic_t tls_signals;
static atomic_int thread_tid, ready, turn, worker_failed;
static volatile sig_atomic_t alarm_seen, expected_fault, fault_seen, handler_bad;
static uintptr_t fault_resume;
static int cpu_a, cpu_b;
static bool native_control;
static const char *native_go_path;
static atomic_int start_threads, parallel_ready, parallel_done[2];
static atomic_ulong parallel_progress[2];
static unsigned physical_a, physical_b;
static int linux_cpu_a, linux_cpu_b;
static timer_t deadline_timer;
static const unsigned char avx_pattern[32] __attribute__((aligned(32))) = {
    0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
    0xff,0xee,0xdd,0xcc,0xbb,0xaa,0x99,0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,0
};
static unsigned char avx_result[32] __attribute__((aligned(32)));
static void diag(unsigned step, const char *what, long rc, int error, long long got)
{
    printf("DIAG: kmod_threads step %u %s rc=%ld errno=%d got=%lld\n",
           step, what, rc, error, got);
    fflush(stdout);
}


static void record(const char *check, bool ok)
{
    printf("{\"fixture\":\"kmod_threads_diag\",\"check\":\"%s\",\"ok\":%s,\"linux_pid\":%ld,\"exit_status\":%d,\"timed_out\":false}\n",
        check, ok ? "true" : "false", (long)getpid(), ok ? 0 : 1);
    fflush(stdout);
}

static void deadline(int signo)
{
    (void)signo;
    static const char text[] = "{\"fixture\":\"kmod_threads_diag\",\"check\":\"deadline\",\"ok\":false,\"exit_status\":124,\"timed_out\":true}\n";
    (void)write(1, text, sizeof(text)-1);
    _exit(124);
}

static bool watchdog(unsigned seconds)
{
    struct sigaction action = { .sa_handler = deadline };
    sigemptyset(&action.sa_mask);
    struct sigevent event = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR2 };
    struct itimerspec value = { .it_value.tv_sec = seconds };
    return sigaction(SIGUSR2, &action, NULL) == 0 &&
        timer_create(CLOCK_MONOTONIC, &event, &deadline_timer) == 0 &&
        timer_settime(deadline_timer, 0, &value, NULL) == 0;
}

static bool pin(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    int set_rc = sched_setaffinity(0, sizeof(set), &set);
    int set_errno = errno;
    diag(5, "pin_setaffinity cpu", set_rc, set_errno, cpu);
    if (set_rc != 0) return false;
    int got_cpu = sched_getcpu();
    diag(6, "pin_sched_getcpu want", got_cpu, errno, cpu);
    if (got_cpu == cpu) return true;
    /* Preserve the production skip marker only for successful setaffinity
     * followed by a mismatched virtual getcpu result. */
    printf("{\"fixture\":\"kmod_threads_diag\",\"check\":\"cross_cpu_available\",\"skipped\":true,\"reason\":\"cpu confinement unavailable on this target\"}\n");
    return false;
}

static bool futex_wait_value(atomic_int *word, int value)
{
    struct timespec timeout = { .tv_sec = 1 };
    long result = syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, value, &timeout, NULL, 0);
    return result == 0 || errno == EINTR || errno == EAGAIN || errno == ETIMEDOUT;
}

static bool futex_wake(atomic_int *word)
{
    return syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) >= 0;
}

static void thread_signal(int signo)
{
    if (signo != SIGUSR1 || tls_cookie != 0x2222)
        atomic_store_explicit(&worker_failed, 1, memory_order_relaxed);
    ++tls_signals;
}

/* The physical CPU the thread runs on, as the guest sees it: the (x2)APIC id from CPUID.  NOT rdtscp's IA32_TSC_AUX: FreeBSD 14.4 writes TSC_AUX
 * (amd64/amd64/initcpu.c `wrmsr(MSR_TSC_AUX, cpu_auxmsr())`), stock 11.0-RELEASE-p1 never does (no MSR_TSC_AUX in /usr/src/sys), so there rdtscp
 * returned 0 on both CPUs and the cross-CPU check failed with cpu_a == cpu_b == 0 although the two threads were pinned to different CPUs. */
static unsigned physical_cpu(void)
{
    unsigned a, b, c, d;

    if (__get_cpuid_max(0, NULL) >= 0xb) {
        __cpuid_count(0xb, 0, a, b, c, d);
        if (b & 0xffff)
            return d;                                   /* x2APIC id */
    }
    __cpuid(1, a, b, c, d);
    return b >> 24;                                     /* initial APIC id */
}

static bool parallel_user_mode(unsigned lane)
{
    atomic_fetch_add_explicit(&parallel_ready, 1, memory_order_release);
    while (atomic_load_explicit(&parallel_ready, memory_order_acquire) != 2)
        __asm__ volatile("pause" ::: "memory");
    for (unsigned n = 0; n < 100000; ++n)
        atomic_fetch_add_explicit(&parallel_progress[lane], 1, memory_order_relaxed);
    atomic_store_explicit(&parallel_done[lane], 1, memory_order_release);
    while (!atomic_load_explicit(&parallel_done[1 - lane], memory_order_acquire))
        atomic_fetch_add_explicit(&parallel_progress[lane], 1, memory_order_relaxed);
    return atomic_load_explicit(&parallel_progress[1 - lane], memory_order_relaxed) != 0;
}

static void *ping_worker(void *unused)
{
    (void)unused;
    tls_cookie = 0x2222;
    errno = EDOM;
    bool worker_pinned = native_control || pin(cpu_b);
    diag(7, "worker_pin want", worker_pinned, errno, cpu_b);
    if (!native_control && !worker_pinned) atomic_store(&worker_failed, 1);
    atomic_store_explicit(&thread_tid, (int)syscall(SYS_gettid), memory_order_release);
    atomic_store_explicit(&ready, 1, memory_order_release);
    if (!futex_wake(&ready)) diag(9, "worker_ready_wake", -1, errno, 0);
    while (!atomic_load_explicit(&start_threads, memory_order_acquire))
        if (!futex_wait_value(&start_threads, 0)) {
            diag(10, "worker_start_wait", -1, errno, 0);
            atomic_store(&worker_failed, 1);
            return NULL;
        }
    physical_b = physical_cpu();
    linux_cpu_b = sched_getcpu();
    diag(11, "worker_physical_and_linux_cpu", physical_b, errno, linux_cpu_b);
    if (native_control && !parallel_user_mode(1)) {
        diag(12, "worker_parallel", -1, errno, 0);
        atomic_store(&worker_failed, 1);
    }
    for (unsigned round = 0; round < 128; ++round) {
        while (atomic_load_explicit(&turn, memory_order_acquire) != 1) {
            if (!futex_wait_value(&turn, 0)) {
                diag(13, "worker_turn_wait round", -1, errno, round);
                atomic_store(&worker_failed, 1);
                return NULL;
            }
        }
        int current_linux = sched_getcpu();
        unsigned current_physical = physical_cpu();
        if (current_linux != linux_cpu_b || current_physical != physical_b || tls_cookie != 0x2222) {
            diag(14, "worker_cpu_or_tls round", current_linux, current_physical, round);
            atomic_store(&worker_failed, 1);
        }
        atomic_store_explicit(&turn, 0, memory_order_release);
        if (!futex_wake(&turn)) {
            diag(15, "worker_turn_wake round", -1, errno, round);
            atomic_store(&worker_failed, 1);
        }
    }
    if (tls_signals != 2) {
        diag(16, "worker_signal_count want_2", tls_signals, errno, tls_cookie);
        atomic_store(&worker_failed, 1);
    }
    return (void *)(uintptr_t)(unsigned)tls_signals;
}

static int release_cpus(const char *path)
{
    char temporary[PATH_MAX];
    int length = snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    if (length < 0 || (size_t)length >= sizeof(temporary)) return 1;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return 1;
    bool ok = write(fd, "G", 1) == 1;
    if (ok && fsync(fd) != 0) ok = false;
    if (close(fd) != 0) ok = false;
    if (ok && rename(temporary, path) != 0) ok = false;
    if (!ok) (void)unlink(temporary);
    return ok ? 0 : 1;
}

static bool await_cpus(const char *path)
{
    for (;;) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char command;
            ssize_t got = read(fd, &command, 1);
            int closed = close(fd);
            return got == 1 && command == 'G' && closed == 0;
        }
        if (errno != ENOENT && errno != EINTR) return false;
        struct timespec pause = { .tv_nsec = 10000000 };
        if (nanosleep(&pause, NULL) != 0 && errno != EINTR) return false;
    }
}

static bool thread_futex_test(void)
{
    cpu_set_t allowed = {0};
    int affinity_rc = sched_getaffinity(0, sizeof(allowed), &allowed);
    int affinity_errno = errno;
    diag(1, "getaffinity rc", affinity_rc, affinity_errno, affinity_rc);
    if (affinity_rc != 0) return false;
    int allowed_count = CPU_COUNT(&allowed);
    for (unsigned word = 0; word < sizeof(allowed) / sizeof(unsigned long); ++word) {
        unsigned long bits = 0;
        memcpy(&bits, (const unsigned char *)&allowed + word * sizeof(bits), sizeof(bits));
        printf("DIAG: kmod_threads step 2 allowed_mask_word rc=%u errno=0 got=%#018lx count=%d\n",
               word, bits, allowed_count);
    }
    cpu_a = cpu_b = -1;
    if (!native_control) {
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed)) continue;
            if (cpu_a < 0) cpu_a = cpu;
            else { cpu_b = cpu; break; }
        }
        diag(3, "selected_cpu_a_and_b", cpu_a, errno, cpu_b);
        if (cpu_b < 0) {
            printf("{\"fixture\":\"kmod_threads_diag\",\"check\":\"cross_cpu_available\",\"ok\":false,\"blocked\":true,\"reason\":\"reference mode needs two Linux CPUs; native mode uses BSD thread affinity\"}\n");
            return false;
        }
    }
    struct sigaction action = { .sa_handler = thread_signal };
    sigemptyset(&action.sa_mask);
    int action_rc = sigaction(SIGUSR1, &action, NULL);
    diag(4, "sigaction_SIGUSR1", action_rc, errno, SIGUSR1);
    if (action_rc != 0) return false;
    if (!native_control && !pin(cpu_a)) return false;
    tls_cookie = 0x1111;
    pthread_t thread = 0;
    int create_rc = pthread_create(&thread, NULL, ping_worker, NULL);
    diag(8, "pthread_create", create_rc, errno, (long long)thread);
    if (create_rc != 0) return false;
    bool ok = true;
    while (!atomic_load_explicit(&ready, memory_order_acquire))
        if (!futex_wait_value(&ready, 0)) {
            diag(9, "main_ready_wait", -1, errno, 0);
            ok = false;
            break;
        }
    int tid = atomic_load_explicit(&thread_tid, memory_order_acquire);
    if (native_control) {
        printf("{\"fixture\":\"kmod_threads_diag\",\"event\":\"cpu_ready\",\"ok\":true,\"linux_pid\":%ld,\"main_tid\":%ld,\"worker_tid\":%d}\n",
            (long)getpid(), syscall(SYS_gettid), tid);
        if (!await_cpus(native_go_path)) {
            diag(17, "native_await_cpus", -1, errno, tid);
            return false;
        }
    }
    physical_a = physical_cpu();
    linux_cpu_a = sched_getcpu();
    diag(18, "main_physical_and_linux_cpu", physical_a, errno, linux_cpu_a);
    atomic_store_explicit(&start_threads, 1, memory_order_release);
    if (!futex_wake(&start_threads)) diag(19, "main_start_wake", -1, errno, tid);
    if (native_control && !parallel_user_mode(0)) {
        diag(20, "main_parallel", -1, errno, 0);
        ok = false;
    }
    long kill_rc = tid > 0 ? syscall(SYS_tgkill, getpid(), tid, SIGUSR1) : -1;
    if (tid <= 0 || kill_rc != 0) {
        diag(21, "tgkill_worker", kill_rc, errno, tid);
        ok = false;
    }
    for (unsigned round = 0; round < 128; ++round) {
        if (round == 64) {
            int kill_thread_rc = pthread_kill(thread, SIGUSR1);
            if (kill_thread_rc != 0) {
                diag(22, "pthread_kill", kill_thread_rc, errno, round);
                ok = false;
            }
        }
        atomic_store_explicit(&turn, 1, memory_order_release);
        if (!futex_wake(&turn)) {
            diag(23, "main_turn_wake round", -1, errno, round);
            ok = false;
        }
        while (atomic_load_explicit(&turn, memory_order_acquire) != 0)
            if (!futex_wait_value(&turn, 1)) {
                diag(24, "main_turn_wait round", -1, errno, round);
                ok = false;
                goto join;
            }
        int current_linux = sched_getcpu();
        unsigned current_physical = physical_cpu();
        if (current_linux != linux_cpu_a || current_physical != physical_a ||
            tls_cookie != 0x1111 || tls_signals != 0) {
            diag(25, "main_cpu_or_tls round", current_linux, current_physical, round);
            ok = false;
        }
    }
join:;
    void *value = NULL;
    int join_rc = pthread_join(thread, &value);
    if (join_rc != 0) {
        diag(26, "pthread_join", join_rc, errno, (long long)(uintptr_t)value);
        ok = false;
    }
    bool signals_ok = (uintptr_t)value == 2;
    bool worker_ok = !atomic_load(&worker_failed);
    bool distinct_physical = physical_a != physical_b;
    diag(27, "final_signals_worker_distinct", signals_ok, worker_ok, distinct_physical);
    ok = ok && signals_ok && worker_ok && distinct_physical;
    if (!native_control) {
        int restore_rc = sched_setaffinity(0, sizeof(allowed), &allowed);
        if (restore_rc != 0) {
            diag(28, "restore_allowed_affinity", restore_rc, errno, CPU_COUNT(&allowed));
            ok = false;
        }
    }
    printf("{\"fixture\":\"kmod_threads_diag\",\"check\":\"cross_cpu_futex\",\"ok\":%s,\"linux_pid\":%ld,\"cpu_a\":%u,\"cpu_b\":%u,\"linux_cpu_a\":%d,\"linux_cpu_b\":%d,\"rounds\":128,\"directed_signals\":%lu,\"user_parallel\":%s}\n",
        ok ? "true" : "false", (long)getpid(), physical_a, physical_b, linux_cpu_a, linux_cpu_b,
        (unsigned long)(uintptr_t)value, native_control ? "true" : "false");
    record("thread_signal_tls", ok);
    return ok;
}

static atomic_int cancel_ready, cancel_cleaned;
static int cancel_pipe[2];
static void cancel_cleanup(void *unused)
{
    (void)unused;
    atomic_store(&cancel_cleaned, 1);
}
static void *cancel_worker(void *unused)
{
    (void)unused;
    char byte;
    pthread_cleanup_push(cancel_cleanup, NULL);
    atomic_store_explicit(&cancel_ready, 1, memory_order_release);
    (void)futex_wake(&cancel_ready);
    (void)read(cancel_pipe[0], &byte, 1);
    pthread_cleanup_pop(1);
    return NULL;
}
static bool cancel_test(void)
{
    if (pipe(cancel_pipe) != 0) return false;
    pthread_t thread;
    bool ok = pthread_create(&thread, NULL, cancel_worker, NULL) == 0;
    if (ok) {
        while (!atomic_load_explicit(&cancel_ready, memory_order_acquire))
            if (!futex_wait_value(&cancel_ready, 0)) { ok = false; break; }
        if (pthread_cancel(thread) != 0) ok = false;
        void *result = NULL;
        if (pthread_join(thread, &result) != 0 || result != PTHREAD_CANCELED || !atomic_load(&cancel_cleaned)) ok = false;
    }
    close(cancel_pipe[0]); close(cancel_pipe[1]);
    return ok;
}

static void alarm_handler(int signo)
{
    if (signo == SIGALRM) alarm_seen = 1;
}
static bool alarm_test(void)
{
    struct sigaction action = { .sa_handler = alarm_handler };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL) != 0) return false;
    alarm_seen = 0;
    alarm(1);
    /* No syscalls, cancellation points, or scheduler calls in the loop. */
    while (!alarm_seen) __asm__ volatile("pause" ::: "memory");
    alarm(0);
    return alarm_seen == 1;
}

extern void avx_segv(const void *, void *), avx_fpe(const void *, void *), avx_ill(const void *, void *);
extern char avx_segv_resume[], avx_fpe_resume[], avx_ill_resume[];
__asm__(".text\n"
    ".type avx_segv,@function\navx_segv:\nvmovdqu (%rdi),%ymm0\nxor %eax,%eax\nmov (%rax),%rax\n"
    ".global avx_segv_resume\navx_segv_resume:\nvmovdqu %ymm0,(%rsi)\nvzeroupper\nret\n"
    ".type avx_fpe,@function\navx_fpe:\nvmovdqu (%rdi),%ymm0\nmov $1,%eax\nxor %edx,%edx\nxor %ecx,%ecx\nidiv %ecx\n"
    ".global avx_fpe_resume\navx_fpe_resume:\nvmovdqu %ymm0,(%rsi)\nvzeroupper\nret\n"
    ".type avx_ill,@function\navx_ill:\nvmovdqu (%rdi),%ymm0\nud2\n"
    ".global avx_ill_resume\navx_ill_resume:\nvmovdqu %ymm0,(%rsi)\nvzeroupper\nret\n");

static void fault_handler(int signo, siginfo_t *info, void *opaque)
{
    ucontext_t *context = opaque;
    if (signo != expected_fault || info->si_code <= 0 || fault_resume == 0) {
        handler_bad = 1;
        _exit(90);
    }
    if ((signo == SIGSEGV && info->si_addr != NULL) ||
        (signo == SIGFPE && info->si_code != FPE_INTDIV) ||
        (signo == SIGILL && info->si_code != ILL_ILLOPN)) handler_bad = 1;
    ++fault_seen;
    context->uc_mcontext.gregs[REG_RIP] = (greg_t)fault_resume;
    /* The handler deliberately destroys all 256 bits. A real rt_sigreturn
     * must restore the interrupted lower and upper halves from xstate. */
    __asm__ volatile("vpcmpeqd %%ymm0,%%ymm0,%%ymm0" ::: "ymm0");
}

static bool avx_available(void)
{
    unsigned a,b,c,d;
    if (!__get_cpuid(1,&a,&b,&c,&d) || !(c & bit_AVX) || !(c & bit_OSXSAVE)) return false;
    unsigned lo,hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 6) != 6) return false;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(7), "2"(0));
    return (b & bit_AVX2) != 0;
}
static bool fault_avx_test(void)
{
    if (!avx_available()) {
        printf("{\"fixture\":\"kmod_threads_diag\",\"check\":\"avx_available\",\"ok\":false,\"blocked\":true}\n");
        return false;
    }
    struct sigaction action = { .sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO };
    sigemptyset(&action.sa_mask);
    int signals[] = {SIGSEGV,SIGFPE,SIGILL};
    void (*functions[])(const void *,void *) = {avx_segv,avx_fpe,avx_ill};
    uintptr_t resumes[] = {(uintptr_t)avx_segv_resume,(uintptr_t)avx_fpe_resume,(uintptr_t)avx_ill_resume};
    const char *names[] = {"sigsegv_rt_sigreturn_avx","sigfpe_rt_sigreturn_avx","sigill_rt_sigreturn_avx"};
    bool ok = true;
    for (unsigned n=0;n<3;++n) {
        if (sigaction(signals[n],&action,NULL) != 0) return false;
        expected_fault = signals[n]; fault_seen = 0; handler_bad = 0; fault_resume = resumes[n];
        memset(avx_result,0,sizeof(avx_result));
        functions[n](avx_pattern,avx_result);
        bool passed = fault_seen == 1 && !handler_bad && memcmp(avx_pattern,avx_result,32) == 0;
        record(names[n],passed);
        ok = passed && ok;
    }
    expected_fault = 0; fault_resume = 0;
    return ok;
}

static void term_handler(int signo)
{
    (void)signo;
    /* Only async-signal-safe operations; getpid/write preserve real Linux IDs. */
    static const char prefix[] = "{\"fixture\":\"kmod_threads_diag\",\"event\":\"sigterm\",\"ok\":true,\"linux_pid\":";
    char digits[32], reverse[32];
    unsigned long value = (unsigned long)getpid();
    size_t count = 0;
    do { reverse[count++] = (char)('0' + value%10); value /= 10; } while (value);
    for (size_t n=0;n<count;++n) digits[n]=reverse[count-n-1];
    (void)write(1,prefix,sizeof(prefix)-1); (void)write(1,digits,count); (void)write(1,"}\n",2);
}

static bool arch_prctl_test(void)
{
    unsigned long before = 0, after = 0;
    /* Retain libc's valid TLS base while exercising Linux's SET_FS path. */
    return syscall(SYS_arch_prctl, ARCH_GET_FS, &before) == 0 && before != 0 &&
        syscall(SYS_arch_prctl, ARCH_SET_FS, before) == 0 &&
        syscall(SYS_arch_prctl, ARCH_GET_FS, &after) == 0 && after == before;
}

int main(int argc,char **argv)
{
    setvbuf(stdout,NULL,_IOLBF,0);
    if (argc == 3 && strcmp(argv[1], "--release-cpus") == 0)
        return release_cpus(argv[2]);
    if (argc == 2 && strcmp(argv[1],"--signal-wait") == 0) {
        if (!watchdog(90)) return 1;
        struct sigaction action = {.sa_handler=term_handler};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGTERM,&action,NULL) != 0) return 1;
        printf("{\"fixture\":\"kmod_threads_diag\",\"event\":\"ready\",\"ok\":true,\"linux_pid\":%ld}\n",(long)getpid());
        for (;;) __asm__ volatile("pause" ::: "memory");
    }
    native_control = argc == 3 && strcmp(argv[1], "--native-cpus") == 0;
    if (argc != 1 && !native_control) return 2;
    if (native_control) native_go_path = argv[2];
    if (!watchdog(native_control ? 120 : 45)) { record("watchdog",false); return 1; }
    bool arch=arch_prctl_test(); record("arch_prctl",arch);
    bool threads=thread_futex_test();
    record("pthreads_cross_cpu_futex",threads);
    bool cancel=cancel_test(); record("pthread_cancel",cancel);
    bool alarm_ok=alarm_test(); record("busy_sigalrm",alarm_ok);
    bool faults=fault_avx_test(); record("faults_and_avx",faults);
    bool ok=threads && cancel && alarm_ok && faults && arch;
    (void)timer_delete(deadline_timer);
    printf("{\"fixture\":\"kmod_threads_diag\",\"event\":\"selftest\",\"ok\":%s,\"linux_pid\":%ld,\"exit_status\":%d,\"timed_out\":false}\n",ok?"true":"false",(long)getpid(),ok?0:1);
    return ok?0:1;
}
