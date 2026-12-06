/* Fragment shared shmem cache, then grow a second shmem file under pressure.
 * With a 256-MiB LKL guest, 8192 groups must complete and a 32768-group
 * run may be OOM-killed, but must leave the core healthy. The caller checks
 * the core state after either outcome. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PAGE 4096U
#define QUARTET (4U * PAGE)
#define MAX_GROUPS 32768U

static long vmstat(const char *name)
{
    char key[80];
    long value;
    FILE *file = fopen("/proc/vmstat", "r");
    long found = -1;

    if (!file)
        return -1;
    while (fscanf(file, "%79s %ld", key, &value) == 2)
        if (!strcmp(key, name)) {
            found = value;
            break;
        }
    fclose(file);
    return found;
}

static int new_memfd(const char *name)
{
    return (int)syscall(SYS_memfd_create, name, 0);
}

int main(int argc, char **argv)
{
    size_t groups = MAX_GROUPS;
    size_t bytes;
    char *end;
    long before, after;
    unsigned char *view;
    int source, growth;

    if (argc > 2) {
        fprintf(stderr, "usage: %s [groups 1..%u]\n", argv[0], MAX_GROUPS);
        return 2;
    }
    if (argc == 2) {
        errno = 0;
        groups = strtoul(argv[1], &end, 10);
        if (errno || end == argv[1] || *end || !groups || groups > MAX_GROUPS) {
            fprintf(stderr, "invalid groups: %s\n", argv[1]);
            return 2;
        }
    }
    bytes = groups * QUARTET;

    alarm(20);
    source = new_memfd("quartet-compaction-source");
    growth = new_memfd("quartet-compaction-growth");
    if (source < 0 || growth < 0 || ftruncate(source, (off_t)bytes)) {
        perror("memfd/ftruncate");
        return 1;
    }
    view = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, source, 0);
    if (view == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (size_t i = 0; i < groups; i++)
        view[i * QUARTET] = (unsigned char)i;
    /* The no-punch control stresses reclaim with the same live mappings
     * but without punching holes in the sparse file cache. */
    if (!getenv("QUARTET_SKIP_PUNCH"))
        for (size_t i = 0; i < groups; i++)
            if (fallocate(source, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                          (off_t)i * QUARTET + PAGE, PAGE)) {
                perror("punch hole");
                return 1;
            }
    before = vmstat("compact_migrate_scanned");
    for (size_t i = 0; i < groups; i++) {
        unsigned char byte = (unsigned char)i;
        if (pwrite(growth, &byte, 1, (off_t)i * QUARTET) != 1) {
            perror("grow shmem");
            return 1;
        }
    }
    after = vmstat("compact_migrate_scanned");
    for (size_t i = 0; i < groups; i++)
        if (view[i * QUARTET] != (unsigned char)i) {
            fprintf(stderr, "source corruption at %zu\n", i);
            return 1;
        }
    printf("quartet_compaction_pressure: PASS groups=%zu compact_migrate_scanned=%ld\n",
           groups, before < 0 || after < 0 ? -1 : after - before);
    munmap(view, bytes);
    close(source);
    close(growth);
    return 0;
}
