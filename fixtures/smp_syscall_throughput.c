/* Two synchronized Linux processes executing real kernel syscalls.
 * Unlike a native user-space busy loop, every iteration must borrow a
 * Linux CPU token. Build as a static Linux fixture alongside sclat.c.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct result {
    uint64_t elapsed_ns;
    uint64_t checksum;
    pid_t pid;
    int cpu_before, cpu_after;
};

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        _exit(90);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void child(int start_fd, int result_fd, uint64_t calls, int cpu)
{
    struct result out = {0};
    cpu_set_t affinity;
    char go;
    uint64_t start;

    if (cpu >= 0) {
        CPU_ZERO(&affinity);
        CPU_SET(cpu, &affinity);
        if (sched_setaffinity(0, sizeof(affinity), &affinity) < 0)
            _exit(91);
    }
    out.pid = getpid();
    if (read(start_fd, &go, 1) != 1)
        _exit(92);
    out.cpu_before = sched_getcpu();
    start = monotonic_ns();
    for (uint64_t i = 0; i < calls; ++i)
        out.checksum += (uint64_t)syscall(SYS_getpid);
    out.elapsed_ns = monotonic_ns() - start;
    out.cpu_after = sched_getcpu();
    if (write(result_fd, &out, sizeof(out)) != sizeof(out))
        _exit(93);
    _exit(0);
}

int main(int argc, char **argv)
{
    uint64_t calls = argc > 1 ? strtoull(argv[1], NULL, 10) : 2000000;
    int pin = argc > 2 ? atoi(argv[2]) : 0;
    int start_pipe[2], result_pipe[2];
    pid_t pid[2];
    struct result out[2];
    uint64_t start, end;
    int status;

    if (!calls || (pin != 0 && pin != 1) || pipe(start_pipe) || pipe(result_pipe))
        return 1;
    for (int i = 0; i != 2; ++i) {
        pid[i] = fork();
        if (pid[i] < 0)
            return 2;
        if (!pid[i]) {
            close(start_pipe[1]);
            close(result_pipe[0]);
            child(start_pipe[0], result_pipe[1], calls, pin ? i : -1);
        }
    }
    close(start_pipe[0]);
    close(result_pipe[1]);
    start = monotonic_ns();
    if (write(start_pipe[1], "xx", 2) != 2)
        return 3;
    close(start_pipe[1]);
    for (int i = 0; i != 2; ++i)
        if (read(result_pipe[0], &out[i], sizeof(out[i])) != sizeof(out[i]))
            return 4;
    end = monotonic_ns();
    for (int i = 0; i != 2; ++i) {
        if (waitpid(pid[i], &status, 0) != pid[i] || !WIFEXITED(status) || WEXITSTATUS(status))
            return 5;
        if ((out[i].pid != pid[0] && out[i].pid != pid[1]) ||
            out[i].checksum != calls * (uint64_t)out[i].pid)
            return 6;
    }
    if (out[0].pid == out[1].pid)
        return 7;
    printf("SMP_SYSCALL calls=%llu wall_ns=%llu child_ns=%llu,%llu cpu=%d-%d,%d-%d checksum=%llx,%llx\n",
           (unsigned long long)calls, (unsigned long long)(end - start),
           (unsigned long long)out[0].elapsed_ns, (unsigned long long)out[1].elapsed_ns,
           out[0].cpu_before, out[0].cpu_after, out[1].cpu_before, out[1].cpu_after,
           (unsigned long long)out[0].checksum, (unsigned long long)out[1].checksum);
    return 0;
}
