#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* A run is capped by both a monotonic deadline and an alarm for blocked I/O. */
#define SECOND_NS 1000000000ULL
#define RUN_NS (18 * SECOND_NS)
#define FILE_BYTES (1024 * 1024)

static uint64_t deadline;
static volatile uint64_t sink;
static int zero_fd, null_fd, passwd_fd, cached_fd, kmsg_fd = -1;
static char cached_data[FILE_BYTES];
static char byte;
static struct stat stat_buffer;
static struct timespec time_buffer;
static struct timeval timeval_buffer;
static size_t page_size;
static const char *phase;

static uint64_t now_ns(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0)
        _exit(2);
    return (uint64_t)value.tv_sec * SECOND_NS + value.tv_nsec;
}

static void alarm_exit(int unused)
{
    (void)unused;
    _exit(124);
}
static void log_line(const char *line, size_t length)
{
    size_t written = 0;
    while (written < length) {
        ssize_t count = write(STDOUT_FILENO, line + written, length - written);
        if (count <= 0) break;
        written += (size_t)count;
    }
    if (kmsg_fd >= 0) {
        char message[256 + 3];
        memcpy(message, "<6>", 3);
        memcpy(message + 3, line, length);
        if (write(kmsg_fd, message, length + 3) < 0) {
            /* stdout still carries the sample when kernel logging is denied. */
        }
    }
}


static void emit(const char *name, unsigned int count, uint64_t elapsed,
                 uint64_t minimum)
{
    char line[256];
    int len = snprintf(line, sizeof(line), "bench op=%s_%s iters=%u ns_per_op=%llu min_ns=%llu\n",
                       phase, name, count, (unsigned long long)(elapsed / count),
                       (unsigned long long)minimum);
    if (len < 0 || (size_t)len >= sizeof(line))
        _exit(2);
    log_line(line, (size_t)len);
}

static void problem(const char *name)
{
    char line[160];
    int len = snprintf(line, sizeof(line), "bench_error op=%s_%s errno=%d\n",
                       phase, name, errno);
    if (len > 0 && (size_t)len < sizeof(line)) {
        log_line(line, (size_t)len);
    }
}

typedef int (*operation)(void *);

static void measure(const char *name, unsigned int iterations, operation op, void *arg)
{
    if (now_ns() >= deadline)
        return;
    if (op(arg) != 0) {
        problem(name);
        return;
    }
    uint64_t sum = 0, minimum = UINT64_MAX;
    unsigned int count = 0;
    while (count < iterations && now_ns() < deadline) {
        uint64_t start = now_ns();
        if (op(arg) != 0) {
            problem(name);
            break;
        }
        uint64_t elapsed = now_ns() - start;
        sum += elapsed;
        if (elapsed < minimum)
            minimum = elapsed;
        ++count;
    }
    if (count)
        emit(name, count, sum, minimum);
}

static int op_getppid(void *unused) { (void)unused; sink = getppid(); return 0; }
static int op_sys_getpid(void *unused) { (void)unused; sink = syscall(SYS_getpid); return 0; }
static int op_read_zero(void *unused) { (void)unused; return read(zero_fd, &byte, 1) == 1 ? 0 : -1; }
static int op_write_null(void *unused) { (void)unused; return write(null_fd, &byte, 1) == 1 ? 0 : -1; }
static int op_stat(void *unused) { (void)unused; return stat("/etc/passwd", &stat_buffer); }
static int op_fstat(void *unused) { (void)unused; return fstat(passwd_fd, &stat_buffer); }
static int op_open_close(void *unused)
{
    (void)unused;
    int fd = open("/etc/passwd", O_RDONLY);
    if (fd < 0) return -1;
    return close(fd);
}
static int op_clock(void *unused) { (void)unused; return clock_gettime(CLOCK_MONOTONIC, &time_buffer); }
static int op_gettimeofday(void *unused) { (void)unused; return gettimeofday(&timeval_buffer, NULL); }
static int op_cached_read(void *unused)
{
    (void)unused;
    return pread(cached_fd, cached_data, FILE_BYTES, 0) == FILE_BYTES ? 0 : -1;
}
static int op_mmap(void *unused)
{
    (void)unused;
    void *memory = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return -1;
    return munmap(memory, 65536);
}

/* Mappings are fresh for each sample; page faults themselves are inside the timer. */
static int op_fault(void *arg)
{
    size_t length = *(size_t *)arg;
    void *memory = mmap(NULL, length, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return -1;
    for (size_t offset = 0; offset < length; offset += page_size)
        ((volatile char *)memory)[offset] = 1;
    return munmap(memory, length);
}

static int op_fork(void *unused)
{
    (void)unused;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) _exit(0);
    int status;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}
static int op_fork_exec(void *unused)
{
    (void)unused;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char *const argv[] = {"/bin/true", NULL};
        char *const envp[] = {NULL};
        execve(argv[0], argv, envp);
        _exit(127);
    }
    int status;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}
static void *empty_thread(void *unused) { return unused; }
static int op_pthread(void *unused)
{
    pthread_t thread;
    if (pthread_create(&thread, NULL, empty_thread, unused) != 0) return -1;
    return pthread_join(thread, NULL);
}

struct pipe_pair { int request[2], reply[2]; pid_t child; };
static int op_pipe(void *arg)
{
    struct pipe_pair *pair = arg;
    return write(pair->request[1], &byte, 1) == 1 &&
           read(pair->reply[0], &byte, 1) == 1 ? 0 : -1;
}
static int pipe_start(struct pipe_pair *pair)
{
    if (pipe(pair->request) || pipe(pair->reply)) return -1;
    pair->child = fork();
    if (pair->child < 0) return -1;
    if (pair->child == 0) {
        close(pair->request[1]); close(pair->reply[0]);
        char value;
        while (read(pair->request[0], &value, 1) == 1)
            if (write(pair->reply[1], &value, 1) != 1) break;
        _exit(0);
    }
    close(pair->request[0]); close(pair->reply[1]);
    return 0;
}
static void pipe_stop(struct pipe_pair *pair)
{
    close(pair->request[1]); close(pair->reply[0]);
    waitpid(pair->child, NULL, 0);
}

struct futex_pair { int request, reply, stop; pthread_t thread; };
static int futex_wait(int *word, int expected)
{
    int result = syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, NULL, NULL, 0);
    return result == 0 || errno == EAGAIN ? 0 : -1;
}
static void futex_wake(int *word)
{
    (void)syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}
static void *futex_worker(void *arg)
{
    struct futex_pair *pair = arg;
    int seen = 0;
    for (;;) {
        int next = __atomic_load_n(&pair->request, __ATOMIC_ACQUIRE);
        if (next == seen) {
            (void)futex_wait(&pair->request, seen);
            continue;
        }
        if (__atomic_load_n(&pair->stop, __ATOMIC_ACQUIRE)) break;
        seen = next;
        __atomic_store_n(&pair->reply, seen, __ATOMIC_RELEASE);
        futex_wake(&pair->reply);
    }
    return NULL;
}
static int op_futex(void *arg)
{
    struct futex_pair *pair = arg;
    int next = __atomic_load_n(&pair->request, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&pair->request, next, __ATOMIC_RELEASE);
    futex_wake(&pair->request);
    while (__atomic_load_n(&pair->reply, __ATOMIC_ACQUIRE) != next)
        if (futex_wait(&pair->reply, next - 1)) return -1;
    return 0;
}

struct tcp_pair { int listener; struct sockaddr_in address; pthread_t thread; };
static void *tcp_worker(void *arg)
{
    struct tcp_pair *pair = arg;
    for (;;) {
        int fd = accept(pair->listener, NULL, NULL);
        if (fd < 0) break;
        char value;
        if (read(fd, &value, 1) == 1 && write(fd, &value, 1) != 1) {
            close(fd);
            break;
        }
        close(fd);
    }
    return NULL;
}
static int tcp_start(struct tcp_pair *pair)
{
    pair->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (pair->listener < 0) return -1;
    pair->address.sin_family = AF_INET;
    pair->address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    pair->address.sin_port = 0;
    if (bind(pair->listener, (void *)&pair->address, sizeof(pair->address)) ||
        listen(pair->listener, 8)) return -1;
    socklen_t length = sizeof(pair->address);
    if (getsockname(pair->listener, (void *)&pair->address, &length)) return -1;
    return pthread_create(&pair->thread, NULL, tcp_worker, pair);
}
static int op_tcp(void *arg)
{
    struct tcp_pair *pair = arg;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int result = connect(fd, (void *)&pair->address, sizeof(pair->address));
    if (!result) result = write(fd, &byte, 1) == 1 && read(fd, &byte, 1) == 1 ? 0 : -1;
    close(fd);
    return result;
}

int main(int argc, char **argv)
{
    phase = argc > 1 && strcmp(argv[1], "late") == 0 ? "late" : "early";
    signal(SIGALRM, alarm_exit);
    signal(SIGPIPE, SIG_IGN);
    alarm(20);
    deadline = now_ns() + RUN_NS;
    kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    zero_fd = open("/dev/zero", O_RDONLY);
    null_fd = open("/dev/null", O_WRONLY);
    passwd_fd = open("/etc/passwd", O_RDONLY);
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    if (zero_fd < 0 || null_fd < 0 || passwd_fd < 0 || !page_size || page_size > 16384) {
        problem("setup"); return 1;
    }
    char file[] = "/tmp/ps5-syscall-bench-XXXXXX";
    cached_fd = mkstemp(file);
    if (cached_fd >= 0) {
        unlink(file);
        if (write(cached_fd, cached_data, sizeof(cached_data)) != sizeof(cached_data)) {
            close(cached_fd); cached_fd = -1;
        }
    }
    measure("getppid", 256, op_getppid, NULL);
    measure("sys_getpid", 256, op_sys_getpid, NULL);
    measure("read_zero_1b", 256, op_read_zero, NULL);
    measure("write_null_1b", 256, op_write_null, NULL);
    measure("stat_passwd", 128, op_stat, NULL);
    measure("fstat", 128, op_fstat, NULL);
    measure("open_close", 128, op_open_close, NULL);
    measure("clock_gettime_libc", 256, op_clock, NULL);
    measure("gettimeofday", 256, op_gettimeofday, NULL);
    measure("mmap_munmap_64k", 64, op_mmap, NULL);
    measure("minor_fault_page", 128, op_fault, &page_size);
    size_t size_16k = 16384;
    measure("minor_fault_16k", 128, op_fault, &size_16k);
    if (cached_fd >= 0) measure("cached_read_1m", 32, op_cached_read, NULL);
    else problem("cached_read_1m");
    struct pipe_pair pipes;
    if (!pipe_start(&pipes)) {
        measure("pipe_pingpong", 64, op_pipe, &pipes);
        pipe_stop(&pipes);
    } else problem("pipe_pingpong");
    struct futex_pair futex = {0};
    if (!pthread_create(&futex.thread, NULL, futex_worker, &futex)) {
        measure("futex_pingpong", 64, op_futex, &futex);
        __atomic_store_n(&futex.stop, 1, __ATOMIC_RELEASE);
        __atomic_add_fetch(&futex.request, 1, __ATOMIC_RELEASE);
        futex_wake(&futex.request);
        pthread_join(futex.thread, NULL);
    } else problem("futex_pingpong");
    measure("fork_exit_wait", 16, op_fork, NULL);
    measure("fork_exec_wait", 8, op_fork_exec, NULL);
    measure("pthread_create_join", 32, op_pthread, NULL);
    struct tcp_pair tcp;
    if (!tcp_start(&tcp)) {
        measure("tcp_connect_echo", 16, op_tcp, &tcp);
        /* Complete the accept before closing the listener; do not rely on
         * shutdown or cancellation alone to wake a blocked server thread. */
        int wake = socket(AF_INET, SOCK_STREAM, 0);
        if (wake >= 0)
            (void)connect(wake, (void *)&tcp.address, sizeof(tcp.address));
        shutdown(tcp.listener, SHUT_RDWR);
        close(tcp.listener);
        if (wake >= 0)
            close(wake);
        pthread_join(tcp.thread, NULL);
    } else problem("tcp_connect_echo");
    if (cached_fd >= 0) close(cached_fd);
    return 0;
}
