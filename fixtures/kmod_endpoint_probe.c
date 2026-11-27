#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    unsigned hold = 20;
    char *end;
    if (argc == 2) {
        unsigned long value = strtoul(argv[1], &end, 10);
        if (*end || value > 60) return 2;
        hold = (unsigned)value;
    } else if (argc != 1) return 2;
    alarm(hold + 10);
    static const char expected[] = "k2-linux-read0\n";
    char received[sizeof(expected) - 1];
    size_t total = 0;
    int saved = 0;
    while (total < sizeof(received)) {
        long amount = syscall(SYS_read, 0, received + total, sizeof(received) - total);
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) { saved = amount < 0 ? errno : 0; break; }
        total += (size_t)amount;
    }
    long result = (long)total;
    bool ok = total == sizeof(received) && memcmp(received, expected, sizeof(received)) == 0;
    printf("{\"fixture\":\"kmod_endpoint_probe\",\"event\":\"ready\",\"linux_pid\":%ld,\"linux_ppid\":%ld,\"uid\":%ld,\"gid\":%ld,\"euid\":%ld,\"egid\":%ld,\"read0_result\":%ld,\"read0_errno\":%d,\"ok\":%s}\n",
        (long)getpid(), (long)getppid(), (long)getuid(), (long)getgid(),
        (long)geteuid(), (long)getegid(), result, saved, ok ? "true" : "false");
    fflush(stdout);
    if (!ok) return 1;
    struct timespec remaining = { .tv_sec = hold };
    while (nanosleep(&remaining, &remaining) && errno == EINTR) {}
    return 0;
}
