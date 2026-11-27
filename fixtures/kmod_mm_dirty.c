/*
 * kmod_mm_dirty - dirty tracking through the native projection (plan 4.2 "rules kept").
 *
 * A native store must reach Linux as a write fault whenever Linux needs to learn about it:
 *   writeback_redirty    write, msync(MS_SYNC) (writeback => page_mkclean => the writable native PTE must be downgraded
 *                        by a PROTECT/UNMAP), write again: the second store must fault so the folio becomes dirty again.
 *   read_then_write      a read fault installs a READ-ONLY native PTE (writable only on a write fault of a writable dirty
 *                        PTE); the following store must fault and dirty the folio.
 * Observable: the global nr_dirtied counter of /proc/vmstat (file pages dirtied by the stores; N pages per case, the check
 * accepts 3/4 to tolerate background writeback), plus file content after munmap (no write may be lost).
 * Usage: kmod_mm_dirty DIRECTORY   (a directory on a real writable filesystem, e.g. the scratch ext4)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FIXTURE "kmod_mm_dirty"
#define PAGES 512                 /* larger than the per-CPU vmstat batching threshold */
#define PAGE 4096

/* nr_dirtied is monotonic (pages dirtied since boot): background writeback cannot hide a store from it. */
static long nr_dirty(void)
{
    FILE *f = fopen("/proc/vmstat", "r");
    char line[128];
    long value = -1;

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "nr_dirtied %ld", &value) == 1)
            break;
    fclose(f);
    return value;
}

static void emit(const char *check, bool ok, long before, long after, const char *detail)
{
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"%s\",\"ok\":%s,\"nr_dirtied_before\":%ld,\"nr_dirtied_after\":%ld,\"pages\":%d,\"detail\":\"%s\"}\n",
           check, ok ? "true" : "false", before, after, PAGES, detail);
    fflush(stdout);
}

static bool content_ok(int fd, int offset, char value)
{
    char page[PAGE];
    int i;

    for (i = 0; i < PAGES; i++) {
        if (pread(fd, page, PAGE, (off_t)i * PAGE) != PAGE || page[offset] != value)
            return false;
    }
    return true;
}

static bool open_case(const char *dir, const char *name, int *fd, char **map, bool prefill)
{
    char path[512];

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    *fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (*fd < 0)
        return false;
    unlink(path);
    if (prefill) {
        char zero[PAGE] = { 0 };
        int i;

        for (i = 0; i < PAGES; i++)
            if (write(*fd, zero, PAGE) != PAGE)
                return false;
    } else if (ftruncate(*fd, (off_t)PAGES * PAGE) != 0) {
        return false;
    }
    *map = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, *fd, 0);
    return *map != MAP_FAILED;
}

static bool writeback_redirty(const char *dir)
{
    int fd, i;
    char *p;
    long d1, d2;
    bool ok;

    if (!open_case(dir, ".dirty-writeback", &fd, &p, false)) {
        emit("writeback_redirty", false, -1, -1, "setup");
        return false;
    }
    for (i = 0; i < PAGES; i++)
        p[(size_t)i * PAGE] = 'A';
    ok = msync(p, (size_t)PAGES * PAGE, MS_SYNC) == 0;
    sync();
    d1 = nr_dirty();
    for (i = 0; i < PAGES; i++)
        p[(size_t)i * PAGE + 1] = 'B';
    d2 = nr_dirty();
    ok = ok && d1 >= 0 && d2 - d1 >= PAGES * 3 / 4;
    ok = ok && msync(p, (size_t)PAGES * PAGE, MS_SYNC) == 0;
    munmap(p, (size_t)PAGES * PAGE);
    ok = ok && content_ok(fd, 0, 'A') && content_ok(fd, 1, 'B');
    close(fd);
    emit("writeback_redirty", ok, d1, d2, ok ? "ok" : "second store after writeback did not dirty the page cache");
    return ok;
}

static bool read_then_write(const char *dir)
{
    int fd, i;
    char *p;
    long d1, d2;
    volatile char sink = 0;
    bool ok;

    if (!open_case(dir, ".dirty-readwrite", &fd, &p, true)) {
        emit("read_then_write", false, -1, -1, "setup");
        return false;
    }
    fsync(fd);
    sync();
    for (i = 0; i < PAGES; i++)
        sink += p[(size_t)i * PAGE];
    (void)sink;
    d1 = nr_dirty();
    for (i = 0; i < PAGES; i++)
        p[(size_t)i * PAGE + 2] = 'C';
    d2 = nr_dirty();
    ok = d1 >= 0 && d2 - d1 >= PAGES * 3 / 4;
    ok = ok && msync(p, (size_t)PAGES * PAGE, MS_SYNC) == 0;
    munmap(p, (size_t)PAGES * PAGE);
    ok = ok && content_ok(fd, 2, 'C');
    close(fd);
    emit("read_then_write", ok, d1, d2, ok ? "ok" : "store after a read fault did not dirty the page cache");
    return ok;
}

int main(int argc, char **argv)
{
    bool ok;

    if (argc != 2) {
        fprintf(stderr, "usage: " FIXTURE " DIRECTORY\n");
        return 2;
    }
    ok = writeback_redirty(argv[1]);
    ok = read_then_write(argv[1]) && ok;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"result\",\"ok\":%s,\"exit_status\":%d,\"timed_out\":false}\n",
           ok ? "true" : "false", ok ? 0 : 1);
    fflush(stdout);
    return ok ? 0 : 1;
}
