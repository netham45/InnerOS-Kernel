#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define FAULT_COUNT 3

static volatile sig_atomic_t faults;
static volatile unsigned char *fault_page;
static size_t page_size;

static void
handle_segv(int signo, siginfo_t *info, void *context)
{
    static const char *const messages[FAULT_COUNT] = {
        "signal-return handler 1\n",
        "signal-return handler 2\n",
        "signal-return handler 3\n",
    };
    (void)context;
    if (signo != SIGSEGV || info->si_addr != (void *)fault_page ||
        faults >= FAULT_COUNT)
        _exit(2);
    const int index = faults++;
    const char *message = messages[index];
    size_t length = 0;
    while (message[length] != '\0')
        length++;
    if (write(STDERR_FILENO, message, length) != (ssize_t)length)
        _exit(4);
    if (faults == FAULT_COUNT &&
        mprotect((void *)fault_page, page_size, PROT_READ | PROT_WRITE) != 0)
        _exit(3);
}

int
main(void)
{
    struct sigaction action = {0};
    sigset_t blocked;
    const long size = sysconf(_SC_PAGESIZE);
    if (size <= 0) {
        perror("sysconf");
        return 1;
    }
    page_size = (size_t)size;
    fault_page = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fault_page == MAP_FAILED ||
        mprotect((void *)fault_page, page_size, PROT_READ) != 0) {
        perror("mmap/mprotect");
        return 1;
    }
    action.sa_sigaction = handle_segv;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL) != 0) {
        perror("sigaction");
        return 1;
    }
    fputs("signal-return begin faults=3\n", stderr);
    *fault_page = 0x5a;
    if (faults != FAULT_COUNT || *fault_page != 0x5a ||
        sigprocmask(SIG_SETMASK, NULL, &blocked) != 0 ||
        sigismember(&blocked, SIGSEGV) != 0) {
        fprintf(stderr, "signal-return FAIL faults=%d errno=%d\n",
            (int)faults, errno);
        return 1;
    }
    puts("signal-return PASS faults=3 mask=unblocked");
    return 0;
}
