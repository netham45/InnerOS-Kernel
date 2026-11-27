#include <sys/types.h>
#include <sys/mman.h>
#include <sys/procctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#define PROFILE_PAGE 16384UL
#define PROFILE_THREADS 510

extern char **environ;
static _Atomic int release_threads;

static void *
blocked_thread(void *unused)
{
    (void)unused;
    while (atomic_load_explicit(&release_threads, memory_order_acquire) == 0)
        usleep(1000);
    return NULL;
}

static uint64_t
xgetbv0(void)
{
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return ((uint64_t)high << 32) | low;
}

/* FreeBSD 11.4 cpuid.h can overlap its RBX scratch with the ECX subleaf. */
static void
profile_cpuid(unsigned int leaf, unsigned int subleaf, uint32_t *eax,
    uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    __asm__ volatile("cpuid" : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
        : "0"(leaf), "2"(subleaf));
}

int
main(void)
{
    assert(getpagesize() == (int)PROFILE_PAGE);
    assert(sysconf(_SC_PAGESIZE) == (long)PROFILE_PAGE);

    errno = 0;
    assert(mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) ==
        MAP_FAILED && errno == EINVAL);
    void *mapping = mmap(NULL, PROFILE_PAGE, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(mapping != MAP_FAILED && ((uintptr_t)mapping & (PROFILE_PAGE - 1)) == 0);
    errno = 0;
    assert(mprotect((char *)mapping + 4096, PROFILE_PAGE, PROT_READ) == -1 &&
        errno == EINVAL);
    errno = 0;
    assert(munmap(mapping, 4096) == -1 && errno == EINVAL);
    assert(munmap(mapping, PROFILE_PAGE) == 0);

    /* The PS5 ceiling is not FreeBSD's 2 GiB MAP_32BIT allocator limit. */
    size_t sparse_size = (size_t)3 * 1024 * 1024 * 1024;
    mapping = mmap(NULL, sparse_size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(mapping != MAP_FAILED);
    assert((uintptr_t)mapping + sparse_size <= UINT64_C(0xff00000000));
    assert(munmap(mapping, sparse_size) == 0);

    errno = 0;
    assert(mmap((void *)UINT64_C(0xff00000000), PROFILE_PAGE, PROT_NONE,
        MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED &&
        errno == ENOMEM);
    errno = 0;
    assert(mmap((void *)UINT64_C(0x200000000), PROFILE_PAGE, PROT_NONE,
        MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED &&
        errno == EEXIST);

    char path[] = "/tmp/ps5profile-fd.XXXXXX";
    int temporary = mkstemp(path);
    assert(temporary >= 0);
    close(temporary);
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    assert(descriptor >= 0 && (fcntl(descriptor, F_GETFD) & FD_CLOEXEC) == 0);
    errno = 0;
    assert(fcntl(descriptor, F_DUPFD_CLOEXEC, 0) == -1 &&
        errno == EOPNOTSUPP);
    close(descriptor);
    unlink(path);

    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
        0, pair) == 0);
    assert((fcntl(pair[0], F_GETFD) & FD_CLOEXEC) == 0);
    assert((fcntl(pair[0], F_GETFL) & O_NONBLOCK) == 0);
    close(pair[0]);
    close(pair[1]);
    assert(pipe2(pair, O_CLOEXEC | O_NONBLOCK) == 0);
    assert((fcntl(pair[0], F_GETFD) & FD_CLOEXEC) == 0);
    assert((fcntl(pair[0], F_GETFL) & O_NONBLOCK) != 0);
    close(pair[0]);
    close(pair[1]);

    char *argv[] = { "lkl-translated-runner", NULL };
    pid_t pid = -1;
    assert(posix_spawn(&pid, "/tmp/lkl-translated-runner", NULL, NULL,
        argv, environ) == EACCES);
    errno = 0;
    assert(execve("/tmp/lkl-translated-runner", argv, environ) == -1 &&
        errno == EACCES);

    int signal_number = SIGKILL;
    errno = 0;
    assert(procctl(P_PID, getpid(), PROC_PDEATHSIG_CTL, &signal_number) == -1 &&
        errno == ESRCH);
    errno = 0;
    assert(ptrace(PT_TRACE_ME, 0, NULL, 0) == -1 && errno == EPERM);

    pthread_t threads[PROFILE_THREADS];
    unsigned int created = 0;
    for (; created < PROFILE_THREADS; created++)
        assert(pthread_create(&threads[created], NULL, blocked_thread, NULL) == 0);
    pthread_t extra;
    assert(pthread_create(&extra, NULL, blocked_thread, NULL) == EAGAIN);
    atomic_store_explicit(&release_threads, 1, memory_order_release);
    for (unsigned int index = 0; index < created; index++)
        assert(pthread_join(threads[index], NULL) == 0);

    uint32_t eax, ebx, ecx, edx;
    profile_cpuid(0, 0, &eax, &ebx, &ecx, &edx);
    assert(eax >= 0x0d);
    profile_cpuid(7, 0, &eax, &ebx, &ecx, &edx);
    assert((ebx & (1u << 16)) == 0); /* AVX512F */
    assert(xgetbv0() == 7);
    profile_cpuid(0x0d, 0, &eax, &ebx, &ecx, &edx);
    assert(ebx == 832);

    puts("PS5_PROFILE_RULES_PASS");
    return 0;
}
