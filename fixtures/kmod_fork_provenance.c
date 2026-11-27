#define _GNU_SOURCE
#include <asm/prctl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if !defined(__x86_64__)
#error "This fixture tests the x86-64 arch_prctl ABI"
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define FIXTURE "kmod_fork_provenance"
#define TLS_INITIAL UINT64_C(0x1122334455667788)
#define TLS_INHERITED UINT64_C(0x8877665544332211)
#define PAGE_COUNT 8
#define M5_MAGIC UINT32_C(0x4d354b34)

static _Thread_local uint64_t tls_cookie = TLS_INITIAL;
static unsigned hold_seconds;
static const char file_contents[] = "Linux descriptor inherited through fork and exec\n";
extern char **environ;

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

/* A private child stack avoids vfork's shared C stack. The child trampoline
 * and every operation in raw_child use raw syscalls, never libc or errno. */
extern long fixture_clone(unsigned long flags, void *stack,
    int (*entry)(void *), void *argument);
__asm__(".text\n"
    ".type fixture_clone,@function\n"
    "fixture_clone:\n"
    "andq $-16,%rsi\n"
    "subq $16,%rsi\n"
    "movq %rdx,0(%rsi)\n"
    "movq %rcx,8(%rsi)\n"
    "xorl %edx,%edx\n"
    "xorl %r10d,%r10d\n"
    "xorl %r8d,%r8d\n"
    "movl $56,%eax\n"
    "syscall\n"
    "testq %rax,%rax\n"
    "jnz 1f\n"
    "xorl %ebp,%ebp\n"
    "popq %rax\n"
    "popq %rdi\n"
    "call *%rax\n"
    "movl %eax,%edi\n"
    "movl $60,%eax\n"
    "syscall\n"
    "ud2\n"
    "1: ret\n"
    ".size fixture_clone,.-fixture_clone\n");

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
    "jnz 2f\n"
    "movq %r12,%rsp\n"
    "andq $-16,%rsp\n"
    "movq %r14,%rdi\n"
    "call *%r13\n"
    "movl %eax,%edi\n"
    "movl $60,%eax\n"
    "syscall\n"
    "ud2\n"
    "2: popq %r14\n"
    "popq %r13\n"
    "popq %r12\n"
    "ret\n"
    ".size fixture_vfork,.-fixture_vfork\n");

static void
timeout_handler(int signal_number)
{
    static const char message[] = "{\"fixture\":\"" FIXTURE "\",\"check\":\"deadline\",\"ok\":false,\"exit_status\":124,\"timed_out\":true}\n";
    (void)signal_number;
    (void)raw_call(SYS_write, STDOUT_FILENO, (long)message, sizeof(message) - 1, 0, 0, 0);
    (void)raw_call(SYS_exit_group, 124, 0, 0, 0, 0, 0);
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

static void
marker(const char *check, bool ok, pid_t parent_pid)
{
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"%s\",\"ok\":%s,\"linux_pid\":%ld,\"linux_ppid\":%ld,\"parent_linux_pid\":%ld,\"ready\":true,\"hold_seconds\":%u}\n",
        check, ok ? "true" : "false", (long)getpid(), (long)getppid(),
        (long)parent_pid, hold_seconds);
    fflush(stdout);
    if (ok && hold_seconds != 0)
        pause_ms(hold_seconds * 1000);
}

static bool
wait_child(pid_t child, const char *check)
{
    int status = 0;
    bool timed_out = false;
    int64_t deadline = now_ms() + 20000 + hold_seconds * 4000;
    pid_t result;
    for (;;) {
        result = waitpid(child, &status, WNOHANG);
        if (result == child)
            break;
        if (result < 0 && errno != EINTR)
            break;
        if (now_ms() >= deadline) {
            timed_out = true;
            (void)kill(child, SIGKILL);
            do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
            break;
        }
        pause_ms(2);
    }
    bool ok = result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 && !timed_out;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"%s\",\"ok\":%s,\"linux_pid\":%ld,\"child_linux_pid\":%ld,\"exit_status\":%d,\"term_signal\":%d,\"timed_out\":%s}\n",
        check, ok ? "true" : "false", (long)getpid(), (long)child,
        result == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1,
        result == child && WIFSIGNALED(status) ? WTERMSIG(status) : 0,
        timed_out ? "true" : "false");
    fflush(stdout);
    return ok;
}

static bool
fd_matches(int fd)
{
    char buffer[sizeof(file_contents)];
    return pread(fd, buffer, sizeof(file_contents) - 1, 0) == (ssize_t)sizeof(file_contents) - 1 &&
        memcmp(buffer, file_contents, sizeof(file_contents) - 1) == 0;
}

static bool
pages_match(const unsigned char *pages, size_t page_size)
{
    for (size_t p = 0; p < PAGE_COUNT; ++p)
        for (size_t b = 0; b < page_size; ++b)
            if (pages[p * page_size + b] != (unsigned char)(p * 17 + b))
                return false;
    return true;
}

struct raw_context {
    unsigned char *pages;
    size_t page_size;
    int fd;
    unsigned long fs;
    pid_t parent_pid;
    bool is_vfork;
    volatile int verified;
};

static size_t
raw_decimal(char *buffer, unsigned long value)
{
    char reverse[32];
    size_t count = 0;
    do { reverse[count++] = (char)('0' + value % 10); value /= 10; } while (value != 0);
    for (size_t i = 0; i < count; ++i)
        buffer[i] = reverse[count - i - 1];
    return count;
}

static int
raw_child(void *argument)
{
    struct raw_context *context = argument;
    unsigned long fs = 0;
    char buffer[sizeof(file_contents)];
    bool ok = raw_call(SYS_arch_prctl, ARCH_GET_FS, (long)&fs, 0, 0, 0, 0) == 0 &&
        fs == context->fs && tls_cookie == TLS_INHERITED;
    for (size_t p = 0; p < PAGE_COUNT; ++p)
        for (size_t b = 0; b < context->page_size; ++b)
            if (context->pages[p * context->page_size + b] != (unsigned char)(p * 17 + b))
                ok = false;
    if (raw_call(SYS_pread64, context->fd, (long)buffer, sizeof(file_contents) - 1, 0, 0, 0) != sizeof(file_contents) - 1)
        ok = false;
    for (size_t i = 0; i < sizeof(file_contents) - 1; ++i)
        if (buffer[i] != file_contents[i])
            ok = false;
    context->pages[0] = 0xa5;
    if (raw_call(SYS_close, context->fd, 0, 0, 0, 0, 0) != 0)
        ok = false;
    context->verified = ok ? 1 : -1;
    char pid_text[32], parent_text[32];
    size_t pid_length = raw_decimal(pid_text, (unsigned long)raw_call(SYS_getpid, 0, 0, 0, 0, 0, 0));
    size_t parent_length = raw_decimal(parent_text, (unsigned long)context->parent_pid);
    const char *prefix = context->is_vfork ?
        "{\"fixture\":\"" FIXTURE "\",\"check\":\"vfork_child\",\"ok\":" :
        "{\"fixture\":\"" FIXTURE "\",\"check\":\"clone_vm_child\",\"ok\":";
    const char *truth = ok ? "true,\"linux_pid\":" : "false,\"linux_pid\":";
    struct iovec vectors[] = {
        { (void *)prefix, context->is_vfork ? sizeof("{\"fixture\":\"" FIXTURE "\",\"check\":\"vfork_child\",\"ok\":") - 1 : sizeof("{\"fixture\":\"" FIXTURE "\",\"check\":\"clone_vm_child\",\"ok\":") - 1 },
        { (void *)truth, ok ? sizeof("true,\"linux_pid\":") - 1 : sizeof("false,\"linux_pid\":") - 1 },
        { pid_text, pid_length },
        { (void *)",\"parent_linux_pid\":", sizeof(",\"parent_linux_pid\":") - 1 },
        { parent_text, parent_length },
        { (void *)"}\n", 2 }
    };
    if (raw_call(SYS_writev, STDOUT_FILENO, (long)vectors, 6, 0, 0, 0) < 0)
        ok = false;
    return ok ? 0 : 1;
}

static bool
shared_vm_case(unsigned char *pages, size_t page_size, int fd, unsigned long fs, bool is_vfork)
{
    const size_t stack_size = 65536;
    void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED)
        return false;
    struct raw_context context = { pages, page_size, fd, fs, getpid(), is_vfork, 0 };
    long child = is_vfork ?
        fixture_vfork((char *)stack + stack_size, raw_child, &context) :
        fixture_clone(CLONE_VM | SIGCHLD, (char *)stack + stack_size, raw_child, &context);
    bool ok = child > 0;
    if (ok)
        ok = wait_child((pid_t)child, is_vfork ? "vfork_wait" : "clone_vm_wait");
    bool memory_shared = child > 0 && pages[0] == 0xa5;
    bool descriptors_separate = child > 0 && fd_matches(fd);
    ok = ok && context.verified == 1 && memory_shared && descriptors_separate;
    pages[0] = 0;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"%s\",\"ok\":%s,\"linux_pid\":%ld,\"shared_mm\":%s,\"separate_fd_tables\":%s}\n",
        is_vfork ? "vfork_isolation" : "clone_vm_isolation", ok ? "true" : "false", (long)getpid(),
        memory_shared ? "true" : "false", descriptors_separate ? "true" : "false");
    fflush(stdout);
    munmap(stack, stack_size);
    return ok;
}

static atomic_int exec_thread_tid;
static void *
exec_sibling(void *unused)
{
    (void)unused;
    atomic_store_explicit(&exec_thread_tid, (int)syscall(SYS_gettid), memory_order_release);
    for (;;)
        pause_ms(10);
    return NULL;
}

static bool
parse_unsigned(const char *text, unsigned long *value)
{
    char *end;
    errno = 0;
    unsigned long parsed = strtoul(text, &end, 0);
    if (errno != 0 || *text == '\0' || *text == '-' || *end != '\0')
        return false;
    *value = parsed;
    return true;
}

static int
after_exec(int argc, char **argv)
{
    unsigned long expected_pid, fd_value, old_address, old_size, hold_value, old_tid;
    if (argc != 8 || !parse_unsigned(argv[2], &expected_pid) ||
        !parse_unsigned(argv[3], &fd_value) || fd_value > INT_MAX ||
        !parse_unsigned(argv[4], &old_address) || !parse_unsigned(argv[5], &old_size) ||
        !parse_unsigned(argv[6], &hold_value) || hold_value > 30 ||
        !parse_unsigned(argv[7], &old_tid) || old_tid > INT_MAX || old_tid == expected_pid)
        return 2;
    hold_seconds = (unsigned)hold_value;
    alarm(40 + hold_seconds);
    long page_size = sysconf(_SC_PAGESIZE);
    bool old_mapping_gone = page_size > 0 && old_size == PAGE_COUNT * (unsigned long)page_size;
    for (unsigned p = 0; old_mapping_gone && p < PAGE_COUNT; ++p) {
        unsigned char residency;
        errno = 0;
        old_mapping_gone = mincore((void *)(uintptr_t)(old_address + p * (unsigned long)page_size),
            1, &residency) == -1 && errno == ENOMEM;
    }
    errno = 0;
    bool sibling_gone = syscall(SYS_tgkill, getpid(), (pid_t)old_tid, 0) == -1 && errno == ESRCH;
    bool ok = (unsigned long)getpid() == expected_pid && tls_cookie == TLS_INITIAL &&
        fd_matches((int)fd_value) && old_mapping_gone && sibling_gone;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"exec_image_reset\",\"ok\":%s,\"linux_pid\":%ld,\"expected_linux_pid\":%lu,\"old_mapping_gone\":%s,\"fresh_tls\":%s,\"sibling_gone\":%s}\n",
        ok ? "true" : "false", (long)getpid(), expected_pid,
        old_mapping_gone ? "true" : "false", tls_cookie == TLS_INITIAL ? "true" : "false",
        sibling_gone ? "true" : "false");
    marker("afterexec", ok, getppid());
    close((int)fd_value);
    return ok ? 0 : 1;
}

struct m5_header {
    uint32_t magic;
    uint32_t writer_pid;
    uint32_t reader_pid;
    uint32_t writer_ready;
    uint32_t reader_ready;
    uint32_t writer_closed;
    uint32_t reader_checked;
    uint32_t shared_value;
    char token[128];
};

static bool
m5_wait(uint32_t *word, uint32_t expected, int64_t deadline)
{
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) != expected) {
        if (now_ms() >= deadline)
            return false;
        pause_ms(2);
    }
    return true;
}

static int
m5_run(const char *role, const char *path, const char *token)
{
    bool writer = strcmp(role, "writer") == 0;
    if ((!writer && strcmp(role, "reader") != 0) || strlen(token) == 0 || strlen(token) >= 128)
        return 2;
    int64_t deadline = now_ms() + 20000;
    int fd = -1;
    bool created = false, ok = false, timed_out = false;
    size_t length = (size_t)sysconf(_SC_PAGESIZE);
    struct m5_header *shared = MAP_FAILED;
    uint64_t *private_page = MAP_FAILED;
    if (writer) {
        fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0)
            goto out;
        created = true;
        if (ftruncate(fd, (off_t)length) != 0)
            goto out;
        struct m5_header header = { .magic = M5_MAGIC, .writer_pid = (uint32_t)getpid() };
        memcpy(header.token, token, strlen(token) + 1);
        if (pwrite(fd, &header, sizeof(header), 0) != (ssize_t)sizeof(header))
            goto out;
    } else {
        for (;;) {
            fd = open(path, O_RDWR);
            if (fd >= 0) {
                struct m5_header header;
                ssize_t count = pread(fd, &header, sizeof(header), 0);
                if (count == (ssize_t)sizeof(header) && header.magic == M5_MAGIC &&
                    memcmp(header.token, token, strlen(token) + 1) == 0)
                    break;
                close(fd);
                fd = -1;
            } else if (errno != ENOENT) {
                goto out;
            }
            if (now_ms() >= deadline) {
                timed_out = true;
                goto out;
            }
            pause_ms(2);
        }
    }
    /* The equal, deliberately fixed descriptor and VA make isolation observable:
     * a writer close and a peer's private write must not change the reader. */
    if (fd != 123) {
        if (dup2(fd, 123) != 123)
            goto out;
        close(fd);
        fd = 123;
    }
    shared = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    private_page = mmap((void *)UINT64_C(0x510000000000), length, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (shared == MAP_FAILED || private_page == MAP_FAILED)
        goto out;
    uint64_t own_value = writer ? UINT64_C(0x575249544552) : UINT64_C(0x524541444552);
    *(volatile uint64_t *)private_page = own_value;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"m5_ready\",\"ok\":true,\"role\":\"%s\",\"linux_pid\":%ld,\"fd\":123,\"private_address\":%llu,\"ready\":true,\"hold_seconds\":%u}\n",
        role, (long)getpid(), (unsigned long long)(uintptr_t)private_page, hold_seconds);
    fflush(stdout);
    if (hold_seconds != 0)
        pause_ms(hold_seconds * 1000);
    deadline = now_ms() + 20000;
    if (writer) {
        __atomic_store_n(&shared->shared_value, 0x1357, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->writer_ready, 1, __ATOMIC_RELEASE);
        if (!m5_wait(&shared->reader_ready, 1, deadline)) {
            timed_out = true;
            goto out;
        }
        if (shared->reader_pid == 0 || shared->reader_pid == (uint32_t)getpid() ||
            __atomic_load_n(&shared->shared_value, __ATOMIC_ACQUIRE) != 0x2468 ||
            *(volatile uint64_t *)private_page != own_value)
            goto out;
        if (close(fd) != 0)
            goto out;
        fd = -1;
        __atomic_store_n(&shared->writer_closed, 1, __ATOMIC_RELEASE);
        if (!m5_wait(&shared->reader_checked, 1, deadline)) {
            timed_out = true;
            goto out;
        }
        ok = *(volatile uint64_t *)private_page == own_value;
    } else {
        if (!m5_wait(&shared->writer_ready, 1, deadline)) {
            timed_out = true;
            goto out;
        }
        if (shared->writer_pid == 0 || shared->writer_pid == (uint32_t)getpid() ||
            __atomic_load_n(&shared->shared_value, __ATOMIC_ACQUIRE) != 0x1357)
            goto out;
        shared->reader_pid = (uint32_t)getpid();
        __atomic_store_n(&shared->shared_value, 0x2468, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->reader_ready, 1, __ATOMIC_RELEASE);
        if (!m5_wait(&shared->writer_closed, 1, deadline)) {
            timed_out = true;
            goto out;
        }
        uint32_t magic = 0;
        ok = fcntl(fd, F_GETFD) >= 0 && pread(fd, &magic, sizeof(magic), 0) == sizeof(magic) &&
            magic == M5_MAGIC && *(volatile uint64_t *)private_page == own_value;
        if (ok)
            __atomic_store_n(&shared->reader_checked, 1, __ATOMIC_RELEASE);
    }
out:
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"m5\",\"ok\":%s,\"role\":\"%s\",\"linux_pid\":%ld,\"separate_mm\":%s,\"separate_fd_tables\":%s,\"exit_status\":%d,\"timed_out\":%s}\n",
        ok ? "true" : "false", role, (long)getpid(), ok ? "true" : "false",
        ok ? "true" : "false", ok ? 0 : 1, timed_out ? "true" : "false");
    if (shared != MAP_FAILED)
        munmap(shared, length);
    if (private_page != MAP_FAILED)
        munmap(private_page, length);
    if (fd >= 0)
        close(fd);
    if (created)
        unlink(path);
    return ok ? 0 : 1;
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction action = { .sa_handler = timeout_handler };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL) != 0)
        return 1;
    alarm(240);
    if (argc > 1 && strcmp(argv[1], "--after-exec") == 0)
        return after_exec(argc, argv);
    if ((argc == 5 || argc == 7) && strcmp(argv[1], "--m5") == 0) {
        if (argc == 7) {
            unsigned long value;
            if (strcmp(argv[5], "--hold-seconds") != 0 ||
                !parse_unsigned(argv[6], &value) || value > 30)
                return 2;
            hold_seconds = (unsigned)value;
        }
        return m5_run(argv[2], argv[3], argv[4]);
    }
    if (argc == 3 && strcmp(argv[1], "--hold-seconds") == 0) {
        unsigned long value;
        if (!parse_unsigned(argv[2], &value) || value > 30)
            return 2;
        hold_seconds = (unsigned)value;
    } else if (argc != 1) {
        return 2;
    }
    size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
    size_t size = page_size * PAGE_COUNT;
    unsigned char *pages = mmap((void *)UINT64_C(0x500000000000), size,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED)
        return 1;
    for (size_t p = 0; p < PAGE_COUNT; ++p)
        for (size_t b = 0; b < page_size; ++b)
            pages[p * page_size + b] = (unsigned char)(p * 17 + b);
    unsigned long fs = 0, fs_after = 0;
    bool ok = syscall(SYS_arch_prctl, ARCH_GET_FS, &fs) == 0 && fs != 0;
    /* Setting the current value exercises ARCH_SET_FS without breaking libc TLS. */
    ok = ok && syscall(SYS_arch_prctl, ARCH_SET_FS, fs) == 0 &&
        syscall(SYS_arch_prctl, ARCH_GET_FS, &fs_after) == 0 && fs_after == fs;
    tls_cookie = TLS_INHERITED;
    char path[] = "/tmp/kmod-fork-provenance-XXXXXX";
    int fd = mkstemp(path);
    if (fd >= 0)
        unlink(path);
    ok = ok && fd >= 0;
    if (fd >= 0)
        ok = ok && write(fd, file_contents, sizeof(file_contents) - 1) == sizeof(file_contents) - 1;
    char self[PATH_MAX];
    ssize_t self_length = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (self_length > 0 && self_length < (ssize_t)sizeof(self) - 1)
        self[self_length] = '\0';
    else if (realpath(argv[0], self) == NULL)
        ok = false;
    char exec_directory[] = "/tmp/k4-exec-XXXXXX";
    char exec_path[PATH_MAX] = { 0 };
    bool exec_directory_created = false, exec_link_created = false;
    if (ok) {
        if (mkdtemp(exec_directory) == NULL) {
            ok = false;
        } else {
            exec_directory_created = true;
            int count = snprintf(exec_path, sizeof(exec_path), "%s/k4-after-exec", exec_directory);
            if (count <= 0 || count >= (int)sizeof(exec_path) || symlink(self, exec_path) != 0)
                ok = false;
            else
                exec_link_created = true;
        }
    }
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"parent_setup\",\"ok\":%s,\"linux_pid\":%ld,\"fs_base\":%lu,\"linux_fd\":%d,\"mapping\":%llu,\"mapping_size\":%zu}\n",
        ok ? "true" : "false", (long)getpid(), fs, fd,
        (unsigned long long)(uintptr_t)pages, size);
    if (!ok)
        goto out;
    pid_t parent_pid = getpid();
    marker("beforefork", true, getppid());
    pid_t child = fork();
    if (child == 0) {
        alarm(30 + hold_seconds * 3);
        unsigned long child_fs = 0;
        bool child_ok = pages_match(pages, page_size) && fd_matches(fd) &&
            tls_cookie == TLS_INHERITED && syscall(SYS_arch_prctl, ARCH_GET_FS, &child_fs) == 0 && child_fs == fs;
        pages[0] = 0xcc;
        marker("child", child_ok, parent_pid);
        if (!child_ok)
            _exit(1);
        pthread_t thread;
        if (pthread_create(&thread, NULL, exec_sibling, NULL) != 0)
            _exit(1);
        int64_t deadline = now_ms() + 5000;
        while (atomic_load_explicit(&exec_thread_tid, memory_order_acquire) == 0 && now_ms() < deadline)
            pause_ms(1);
        int thread_tid = atomic_load_explicit(&exec_thread_tid, memory_order_acquire);
        bool sibling_alive = thread_tid > 0 && syscall(SYS_tgkill, getpid(), thread_tid, 0) == 0;
        printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"exec_with_threads\",\"ok\":%s,\"linux_pid\":%ld,\"sibling_linux_tid\":%d}\n",
            sibling_alive ? "true" : "false", (long)getpid(), thread_tid);
        if (!sibling_alive)
            _exit(1);
        marker("beforeexec", true, parent_pid);
        char pid_text[32], fd_text[32], address_text[32], size_text[32], hold_text[32], tid_text[32];
        snprintf(pid_text, sizeof(pid_text), "%ld", (long)getpid());
        snprintf(fd_text, sizeof(fd_text), "%d", fd);
        snprintf(address_text, sizeof(address_text), "%llu", (unsigned long long)(uintptr_t)pages);
        snprintf(size_text, sizeof(size_text), "%zu", size);
        snprintf(hold_text, sizeof(hold_text), "%u", hold_seconds);
        snprintf(tid_text, sizeof(tid_text), "%d", thread_tid);
        char *arguments[] = { exec_path, "--after-exec", pid_text, fd_text, address_text, size_text, hold_text, tid_text, NULL };
        execve(exec_path, arguments, environ);
        marker("execve_failed", false, parent_pid);
        _exit(1);
    }
    ok = child > 0 && wait_child(child, "fork_exec_wait");
    bool cow_ok = pages_match(pages, page_size) && tls_cookie == TLS_INHERITED && fd_matches(fd);
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"fork_cow_isolation\",\"ok\":%s,\"linux_pid\":%ld}\n",
        cow_ok ? "true" : "false", (long)getpid());
    ok = cow_ok && ok;
    bool vfork_ok = shared_vm_case(pages, page_size, fd, fs, true);
    bool clone_ok = shared_vm_case(pages, page_size, fd, fs, false);
    ok = ok && vfork_ok && clone_ok;
out:
    if (exec_link_created)
        unlink(exec_path);
    if (exec_directory_created)
        rmdir(exec_directory);
    if (fd >= 0)
        close(fd);
    munmap(pages, size);
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"result\",\"ok\":%s,\"linux_pid\":%ld,\"exit_status\":%d,\"timed_out\":false}\n",
        ok ? "true" : "false", (long)getpid(), ok ? 0 : 1);
    return ok ? 0 : 1;
}
