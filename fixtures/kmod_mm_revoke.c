#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if !defined(__x86_64__)
#error "The raw clone trampoline requires x86-64"
#endif

#define FIXTURE "kmod_mm_revoke"
#define ORIGINAL UINT64_C(0x123456789abcdef0)
#define REPLACEMENT UINT64_C(0x0fedcba987654321)
#define SHARED_PARENT UINT64_C(0x1357135713571357)
#define SHARED_CHILD UINT64_C(0x2468246824682468)

enum operation { OP_UNMAP, OP_READ_ONLY, OP_REPLACE, OP_COW };
static const char *const operation_names[] = { "munmap", "mprotect_read", "map_fixed", "cow_break" };

static _Thread_local sigjmp_buf fault_environment;
static _Thread_local volatile sig_atomic_t fault_armed;
static _Thread_local uintptr_t fault_low, fault_high;

static inline __attribute__((always_inline)) long
raw_call(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result)
        : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory");
    return result;
}

/* SYS_vfork supplies a second process/vmspace sharing this mm. The child
 * switches stacks before calling C and uses only raw syscalls, never libc. */
extern long fixture_vfork(void *stack, int (*entry)(void *), void *argument);
__asm__(".text\n"
    ".type fixture_vfork,@function\n"
    "fixture_vfork:\n"
    "pushq %r12\n"
    "pushq %r13\n"
    "pushq %r14\n"
    "movq %rdi,%r12\n"
    "movq %rsi,%r13\n"
    "movq %rdx,%r14\n"
    "movl $58,%eax\n"
    "syscall\n"
    "testq %rax,%rax\n"
    "jnz 1f\n"
    "movq %r12,%rsp\n"
    "andq $-16,%rsp\n"
    "movq %r14,%rdi\n"
    "call *%r13\n"
    "movl %eax,%edi\n"
    "movl $60,%eax\n"
    "syscall\n"
    "ud2\n"
    "1: popq %r14\n"
    "popq %r13\n"
    "popq %r12\n"
    "ret\n"
    ".size fixture_vfork,.-fixture_vfork\n");

static void
timeout_handler(int number)
{
    static const char message[] = "{\"fixture\":\"" FIXTURE "\",\"check\":\"deadline\",\"ok\":false,\"exit_status\":124,\"timed_out\":true}\n";
    (void)number;
    (void)raw_call(SYS_write, STDOUT_FILENO, (long)message, sizeof(message) - 1, 0, 0, 0);
    (void)raw_call(SYS_exit_group, 124, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void
fault_handler(int number, siginfo_t *information, void *context)
{
    (void)context;
    uintptr_t address = (uintptr_t)information->si_addr;
    if (fault_armed && address >= fault_low && address < fault_high &&
        information->si_code > 0) {
        fault_armed = 0;
        siglongjmp(fault_environment, number);
    }
    static const char message[] = "{\"fixture\":\"" FIXTURE "\",\"check\":\"unexpected_signal\",\"ok\":false}\n";
    (void)raw_call(SYS_write, STDOUT_FILENO, (long)message, sizeof(message) - 1, 0, 0, 0);
    (void)raw_call(SYS_exit_group, 128 + number, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static int64_t
now_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void
pause_ms(unsigned milliseconds)
{
    struct timespec delay = { milliseconds / 1000, (milliseconds % 1000) * 1000000L };
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
        ;
}

/* Each access has its own recovery point, so no instruction is retried forever
 * after revocation. TLS confines the jump target to the faulting thread. */
static int
probe_read(volatile uint64_t *address, uint64_t *value)
{
    int caught = sigsetjmp(fault_environment, 1);
    if (caught != 0) {
        fault_armed = 0;
        return caught;
    }
    fault_armed = 1;
    atomic_signal_fence(memory_order_seq_cst);
    *value = __atomic_load_n(address, __ATOMIC_RELAXED);
    atomic_signal_fence(memory_order_seq_cst);
    fault_armed = 0;
    return 0;
}

static int
probe_write(volatile uint64_t *address, uint64_t value)
{
    int caught = sigsetjmp(fault_environment, 1);
    if (caught != 0) {
        fault_armed = 0;
        return caught;
    }
    fault_armed = 1;
    atomic_signal_fence(memory_order_seq_cst);
    __atomic_store_n(address, value, __ATOMIC_RELAXED);
    atomic_signal_fence(memory_order_seq_cst);
    fault_armed = 0;
    return 0;
}

static void
fault_range(void *page, size_t size)
{
    fault_low = (uintptr_t)page;
    fault_high = fault_low + size;
}

static bool
wait_flag(atomic_int *flag, int64_t deadline)
{
    while (atomic_load_explicit(flag, memory_order_acquire) == 0) {
        if (now_ms() >= deadline)
            return false;
        pause_ms(1);
    }
    return true;
}

static bool
wait_child(pid_t child, const char *check, const char *mutator)
{
    int status = 0;
    pid_t result;
    bool timed_out = false;
    int64_t deadline = now_ms() + 5000;
    for (;;) {
        result = waitpid(child, &status, WNOHANG);
        if (result == child || (result < 0 && errno != EINTR))
            break;
        if (now_ms() >= deadline) {
            timed_out = true;
            (void)kill(child, SIGKILL);
            do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
            break;
        }
        pause_ms(1);
    }
    bool ok = !timed_out && result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"%s\",\"mutator\":\"%s\",\"ok\":%s,\"child_linux_pid\":%ld,\"exit_status\":%d,\"term_signal\":%d,\"timed_out\":%s}\n",
        check, mutator, ok ? "true" : "false", (long)child,
        result == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1,
        result == child && WIFSIGNALED(status) ? WTERMSIG(status) : 0,
        timed_out ? "true" : "false");
    return ok;
}

static bool
pipe_receive(int fd, char expected)
{
    int64_t deadline = now_ms() + 5000;
    for (;;) {
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0)
            return false;
        struct pollfd pollfd = { .fd = fd, .events = POLLIN };
        int result = poll(&pollfd, 1, (int)remaining);
        if (result < 0 && errno == EINTR)
            continue;
        if (result <= 0 || (pollfd.revents & POLLIN) == 0)
            return false;
        char value;
        ssize_t count = read(fd, &value, 1);
        if (count < 0 && errno == EINTR)
            continue;
        return count == 1 && value == expected;
    }
}

struct revoke_case {
    volatile uint64_t *page;
    size_t size;
    enum operation operation;
    atomic_int ready;
    atomic_int committed;
    atomic_int finished;
    atomic_int abort;
    long mutation_result;
    bool access_ok;
    atomic_bool timed_out;
    unsigned long iterations;
    unsigned long faults;
    pid_t mutator_pid;
};

static void *
access_worker(void *argument)
{
    struct revoke_case *test = argument;
    fault_range((void *)test->page, test->size);
    int64_t deadline = now_ms() + 8000;
    uint64_t value = 0;
    bool warm_ok = true;
    /* Warm the actual translation, then continue accessing throughout mutation.
     * COW must remain unbroken until the mutator writes, so that case warms reads. */
    while (atomic_load_explicit(&test->committed, memory_order_acquire) == 0 &&
        atomic_load_explicit(&test->abort, memory_order_acquire) == 0) {
        int signal_number = probe_read(test->page, &value);
        ++test->iterations;
        if (test->iterations <= 128 && (signal_number != 0 || value != ORIGINAL))
            warm_ok = false;
        if (signal_number != 0)
            ++test->faults;
        if (test->operation != OP_COW && signal_number == 0) {
            signal_number = probe_write(test->page + 1, test->iterations);
            if (signal_number != 0) {
                ++test->faults;
                if (test->iterations <= 128)
                    warm_ok = false;
            }
        }
        if (test->iterations >= 128)
            atomic_store_explicit(&test->ready, 1, memory_order_release);
        if ((test->iterations & 127) == 0 && now_ms() >= deadline) {
            test->timed_out = true;
            atomic_store_explicit(&test->finished, 1, memory_order_release);
            return NULL;
        }
    }
    bool ok = warm_ok && atomic_load_explicit(&test->committed, memory_order_acquire) != 0 &&
        test->mutation_result == 0 && atomic_load_explicit(&test->abort, memory_order_acquire) == 0;
    /* An acquire of committed happens after the mutating syscall has returned:
     * accepting the old writable translation at this point would be a real bug. */
    for (unsigned i = 0; ok && i < 256; ++i) {
        int read_signal = probe_read(test->page, &value);
        if (read_signal != 0)
            ++test->faults;
        switch (test->operation) {
        case OP_UNMAP:
            ok = read_signal == SIGSEGV;
            break;
        case OP_READ_ONLY:
            ok = read_signal == 0 && value == ORIGINAL;
            if (ok) {
                int write_signal = probe_write(test->page + 1, i);
                if (write_signal != 0)
                    ++test->faults;
                ok = write_signal == SIGSEGV;
            }
            break;
        case OP_REPLACE:
        case OP_COW:
            ok = read_signal == 0 && value == REPLACEMENT &&
                probe_write(test->page + 1, i) == 0;
            break;
        }
    }
    test->access_ok = ok;
    atomic_store_explicit(&test->finished, 1, memory_order_release);
    return NULL;
}

static int
raw_mutate(void *argument)
{
    struct revoke_case *test = argument;
    long result = 0;
    switch (test->operation) {
    case OP_UNMAP:
        result = raw_call(SYS_munmap, (long)test->page, test->size, 0, 0, 0, 0);
        break;
    case OP_READ_ONLY:
        result = raw_call(SYS_mprotect, (long)test->page, test->size, PROT_READ, 0, 0, 0);
        break;
    case OP_REPLACE:
        result = raw_call(SYS_mmap, (long)test->page, test->size, PROT_READ | PROT_WRITE,
            MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (result == (long)test->page) {
            __atomic_store_n(test->page, REPLACEMENT, __ATOMIC_RELAXED);
            result = 0;
        } else if (result >= 0) {
            result = -EINVAL;
        }
        break;
    case OP_COW:
        __atomic_store_n(test->page, REPLACEMENT, __ATOMIC_RELAXED);
        break;
    }
    test->mutator_pid = (pid_t)raw_call(SYS_getpid, 0, 0, 0, 0, 0, 0);
    test->mutation_result = result;
    atomic_store_explicit(&test->committed, 1, memory_order_release);
    return result == 0 ? 0 : 1;
}

static void *
sibling_mutator(void *argument)
{
    (void)raw_mutate(argument);
    return NULL;
}

static bool
run_revoke(enum operation operation, bool use_vfork, size_t page_size)
{
    const char *mutator = use_vfork ? "vfork" : "sibling";
    struct revoke_case test = { .size = page_size, .operation = operation };
    test.page = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (test.page == MAP_FAILED) {
        printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"%s\",\"mutator\":\"%s\",\"ok\":false,\"timed_out\":false}\n",
            operation_names[operation], mutator);
        return false;
    }
    test.page[0] = ORIGINAL;
    test.page[1] = 0;
    int observer_pipe[2] = { -1, -1 };
    pid_t observer = -1;
    bool ok = true;
    if (operation == OP_COW) {
        if (pipe(observer_pipe) != 0) {
            ok = false;
            goto cleanup;
        }
        /* Fork before creating any threads; this observer retains the original
         * private physical page while the mutator breaks COW in the shared mm. */
        observer = fork();
        if (observer == 0) {
            close(observer_pipe[1]);
            bool unchanged = pipe_receive(observer_pipe[0], 'C') &&
                test.page[0] == ORIGINAL && test.page[1] == 0;
            close(observer_pipe[0]);
            _exit(unchanged ? 0 : 1);
        }
        close(observer_pipe[0]);
        observer_pipe[0] = -1;
        if (observer < 0) {
            ok = false;
            goto cleanup;
        }
    }
    pthread_t worker;
    if (pthread_create(&worker, NULL, access_worker, &test) != 0) {
        ok = false;
        goto observer_cleanup;
    }
    if (!wait_flag(&test.ready, now_ms() + 5000)) {
        test.timed_out = true;
        ok = false;
        atomic_store_explicit(&test.abort, 1, memory_order_release);
    } else if (use_vfork) {
        const size_t stack_size = 65536;
        void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
        if (stack == MAP_FAILED) {
            ok = false;
            atomic_store_explicit(&test.abort, 1, memory_order_release);
        } else {
            long child = fixture_vfork((char *)stack + stack_size, raw_mutate, &test);
            if (child <= 0) {
                ok = false;
                atomic_store_explicit(&test.abort, 1, memory_order_release);
            } else {
                ok = wait_child((pid_t)child, "vfork_mutator_wait", mutator);
            }
            munmap(stack, stack_size);
        }
    } else {
        pthread_t sibling;
        if (pthread_create(&sibling, NULL, sibling_mutator, &test) != 0) {
            ok = false;
            atomic_store_explicit(&test.abort, 1, memory_order_release);
        } else if (pthread_join(sibling, NULL) != 0) {
            ok = false;
        }
    }
    if (!wait_flag(&test.finished, now_ms() + 5000)) {
        test.timed_out = true;
        atomic_store_explicit(&test.abort, 1, memory_order_release);
        ok = false;
    }
    if (pthread_join(worker, NULL) != 0)
        ok = false;
    ok = ok && test.access_ok && !test.timed_out;
observer_cleanup:
    if (observer > 0) {
        if (write(observer_pipe[1], "C", 1) != 1)
            ok = false;
        close(observer_pipe[1]);
        observer_pipe[1] = -1;
        bool observer_ok = wait_child(observer, "cow_observer_wait", mutator);
        ok = observer_ok && ok;
    }
cleanup:
    if (observer_pipe[0] >= 0)
        close(observer_pipe[0]);
    if (observer_pipe[1] >= 0)
        close(observer_pipe[1]);
    if (operation != OP_UNMAP || !atomic_load_explicit(&test.committed, memory_order_acquire) ||
        test.mutation_result != 0)
        munmap((void *)test.page, page_size);
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"%s\",\"mutator\":\"%s\",\"ok\":%s,\"linux_pid\":%ld,\"mutator_linux_pid\":%ld,\"iterations\":%lu,\"faults\":%lu,\"mutation_result\":%ld,\"timed_out\":%s}\n",
        operation_names[operation], mutator, ok ? "true" : "false", (long)getpid(),
        (long)test.mutator_pid, test.iterations, test.faults, test.mutation_result,
        test.timed_out ? "true" : "false");
    return ok;
}

static bool
shared_and_truncate(size_t page_size)
{
    char path[] = "/tmp/kmod-mm-revoke-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return false;
    unlink(path);
    int commands[2] = { -1, -1 }, replies[2] = { -1, -1 };
    volatile uint64_t *page = MAP_FAILED;
    bool coherence_ok = false, bus_ok = false, child_ok = false;
    pid_t child = -1;
    if (ftruncate(fd, (off_t)page_size) != 0)
        goto out;
    page = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (page == MAP_FAILED || pipe(commands) != 0 || pipe(replies) != 0)
        goto out;
    page[0] = ORIGINAL;
    page[1] = 0;
    child = fork();
    if (child == 0) {
        close(commands[1]);
        close(replies[0]);
        fault_range((void *)page, page_size);
        bool coherent = pipe_receive(commands[0], 'S') && page[0] == SHARED_PARENT;
        if (coherent)
            page[1] = SHARED_CHILD;
        bool reply_ok = write(replies[1], coherent ? "S" : "F", 1) == 1;
        bool truncated = reply_ok && coherent && pipe_receive(commands[0], 'T');
        uint64_t value = 0;
        bool got_bus = truncated && probe_read(page, &value) == SIGBUS;
        printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"sigbus_child\",\"ok\":%s,\"linux_pid\":%ld}\n",
            got_bus ? "true" : "false", (long)getpid());
        fflush(stdout);
        close(commands[0]);
        close(replies[1]);
        close(fd);
        _exit(coherent && got_bus ? 0 : 1);
    }
    close(commands[0]);
    commands[0] = -1;
    close(replies[1]);
    replies[1] = -1;
    if (child < 0)
        goto out;
    page[0] = SHARED_PARENT;
    coherence_ok = write(commands[1], "S", 1) == 1 && pipe_receive(replies[0], 'S') &&
        page[1] == SHARED_CHILD;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"map_shared_coherence\",\"ok\":%s,\"linux_pid\":%ld,\"child_linux_pid\":%ld}\n",
        coherence_ok ? "true" : "false", (long)getpid(), (long)child);
    if (coherence_ok && ftruncate(fd, 0) == 0) {
        fault_range((void *)page, page_size);
        uint64_t value = 0;
        bus_ok = probe_read(page, &value) == SIGBUS;
        if (write(commands[1], "T", 1) != 1)
            bus_ok = false;
    }
    close(commands[1]);
    commands[1] = -1;
    child_ok = wait_child(child, "shared_child_wait", "fork");
    child = -1;
out:
    if (child > 0) {
        (void)kill(child, SIGKILL);
        (void)wait_child(child, "shared_cleanup_wait", "fork");
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (commands[i] >= 0)
            close(commands[i]);
        if (replies[i] >= 0)
            close(replies[i]);
    }
    if (page != MAP_FAILED)
        munmap((void *)page, page_size);
    close(fd);
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"sigbus_after_truncate\",\"ok\":%s,\"parent_sigbus\":%s,\"child_sigbus\":%s,\"timed_out\":false}\n",
        bus_ok && child_ok ? "true" : "false", bus_ok ? "true" : "false", child_ok ? "true" : "false");
    return coherence_ok && bus_ok && child_ok;
}

int
main(int argc, char **argv)
{
    (void)argv;
    if (argc != 1)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction faults = { .sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO };
    struct sigaction timeout = { .sa_handler = timeout_handler };
    struct sigaction ignored = { .sa_handler = SIG_IGN };
    sigemptyset(&faults.sa_mask);
    sigemptyset(&timeout.sa_mask);
    sigemptyset(&ignored.sa_mask);
    if (sigaction(SIGSEGV, &faults, NULL) != 0 || sigaction(SIGBUS, &faults, NULL) != 0 ||
        sigaction(SIGALRM, &timeout, NULL) != 0 || sigaction(SIGPIPE, &ignored, NULL) != 0)
        return 1;
    alarm(90);
    long system_page_size = sysconf(_SC_PAGESIZE);
    if (system_page_size <= 0)
        return 1;
    bool ok = true;
    for (unsigned mutator = 0; mutator < 2; ++mutator)
        for (unsigned operation = OP_UNMAP; operation <= OP_COW; ++operation) {
            bool case_ok = run_revoke((enum operation)operation, mutator != 0, (size_t)system_page_size);
            ok = case_ok && ok;
        }
    bool shared_ok = shared_and_truncate((size_t)system_page_size);
    ok = shared_ok && ok;
    errno = 0;
    int status;
    bool no_children = waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"no_children\",\"ok\":%s}\n", no_children ? "true" : "false");
    ok = no_children && ok;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"result\",\"ok\":%s,\"linux_pid\":%ld,\"exit_status\":%d,\"timed_out\":false}\n",
        ok ? "true" : "false", (long)getpid(), ok ? 0 : 1);
    return ok ? 0 : 1;
}
