/* Wine maps one shared memfd page at 0x7ffe0000 and a private anonymous
 * page immediately after it. A second MAP_SHARED at a fixed, noncongruent
 * address must also work. Both aliases keep the original shared frame and
 * remain coherent across processes; the private page retains COW semantics. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define SHARED_VA ((void *)0x7ffe0000UL)
#define UNALIGNED_VA ((void *)0x7fff5000UL)
#define MOVED_VA ((void *)0x7fff6000UL)
#define PRIVATE_VA ((void *)0x7ffe1000UL)
#define GUARD_VA ((void *)0x7ffe2000UL)

static void *at(void *address, size_t size, int prot, int flags, int fd)
{
    void *mapped = mmap(address, size, prot, flags | MAP_FIXED_NOREPLACE, fd, 0);

    if (mapped != address) {
        perror("fixed mmap");
        exit(1);
    }
    return mapped;
}

static int receive(int fd)
{
    char byte;

    if (read(fd, &byte, 1) != 1) {
        perror("pipe read");
        return -1;
    }
    return byte;
}

static int send(int fd, char byte)
{
    if (write(fd, &byte, 1) != 1) {
        perror("pipe write");
        return -1;
    }
    return 0;
}

int main(void)
{
    volatile unsigned char *writer, *shared, *shared_unaligned, *moved;
    volatile uint32_t *private;
    int fd, ready[2], resume[2], status;
    pid_t child, parent = getpid();
    int fail = 0;

    alarm(8);
    fd = memfd_create("wine-mapping", 0);
    if (fd < 0 || ftruncate(fd, PAGE) || pipe(ready) || pipe(resume)) {
        perror("memfd/ftruncate/pipe");
        return 1;
    }
    writer = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (writer == MAP_FAILED) {
        perror("writable alias");
        return 1;
    }
    *writer = 0x11;
    shared = at(SHARED_VA, PAGE, PROT_READ, MAP_SHARED, fd);
    shared_unaligned = at(UNALIGNED_VA, PAGE, PROT_READ, MAP_SHARED, fd);
    private = at(PRIVATE_VA, PAGE, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1);
    at(GUARD_VA, 2 * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    *private = 0x11223344;
    if (*shared != 0x11 || *shared_unaligned != 0x11)
        fail = 1;

    child = fork();
    if (child < 0) {
        perror("fork");
        return 1;
    }
    if (!child) {
        close(ready[0]);
        close(resume[1]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(2);
        *private = 0x87654321;
        *writer = 0x22;
        if (*shared != 0x22 || *shared_unaligned != 0x22 ||
            send(ready[1], 'x') || receive(resume[0]) != 'y' ||
            *shared != 0x33 || *shared_unaligned != 0x33 ||
            *private != 0x87654321)
            _exit(3);
        _exit(0);
    }
    close(ready[1]);
    close(resume[0]);
    if (receive(ready[0]) != 'x' || *shared != 0x22 ||
        *shared_unaligned != 0x22 || *private != 0x11223344)
        fail = 1;
    if (!fail) {
        *writer = 0x33;
        if (send(resume[1], 'y'))
            fail = 1;
    }
    close(resume[1]);
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) || *shared != (fail ? 0x22 : 0x33) ||
        *shared_unaligned != (fail ? 0x22 : 0x33) ||
        *private != 0x11223344)
        fail = 1;
    moved = mremap(UNALIGNED_VA, PAGE, PAGE,
                   MREMAP_MAYMOVE | MREMAP_FIXED, MOVED_VA);
    if (moved != MOVED_VA || *moved != *writer) {
        perror("fixed shared mremap");
        fail = 1;
    } else {
        *writer = 0x44;
        if (*moved != 0x44 || *shared != 0x44)
            fail = 1;
    }
    printf("mixed_shared_mapping: %s\n", fail ? "FAIL" : "PASS");
    return fail;
}
