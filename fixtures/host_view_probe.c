/* Guest-side probe of /proc/host (docs/HOST_VIEW.md): one JSON line per event.
 *   files            read every file of /proc/host (mem, active, proc/<pid>/{name,state,nthreads,mem,maps,extras}); print the pid list
 *   hold SECONDS     allocate a page filled with a known pattern, print its guest-physical address, keep it for SECONDS
 *   phys PA          pread and mmap /proc/host/phys at host physical address PA and compare with the pattern; pwrite must be refused (no host.phys_rw)
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int fails;
#define EVENT(name, ...) do { printf("{\"fixture\":\"host_view_probe\",\"event\":\"" name "\"" __VA_ARGS__); printf("}\n"); fflush(stdout); } while (0)
#define CHECK(c) do { if (!(c)) { fails++; printf("{\"fixture\":\"host_view_probe\",\"event\":\"fail\",\"line\":%d,\"errno\":%d}\n", __LINE__, errno); fflush(stdout); } } while (0)

static void pattern(unsigned char *p) { for (int i = 0; i < 4096; i++) p[i] = (unsigned char)(((i * 131 + 7) & 255) ^ 0xa5); }

static ssize_t slurp(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n, total = 0;

    if (fd < 0)
        return -1;
    while (total < (ssize_t)cap - 1 && (n = read(fd, buf + total, cap - 1 - total)) > 0)
        total += n;
    close(fd);
    buf[total < 0 ? 0 : total] = 0;
    return total;
}

static int files(void)
{
    static char big[1 << 20];
    char path[128];
    DIR *d;
    struct dirent *e;
    int npids = 0, first = 1;
    ssize_t n;

    n = slurp("/proc/host/mem", big, sizeof(big));
    CHECK(n > 0 && strstr(big, "PageSize:") && strstr(big, "PagesFree:"));
    printf("{\"fixture\":\"host_view_probe\",\"event\":\"mem\",\"bytes\":%zd}\n", n);

    n = slurp("/proc/host/active", big, sizeof(big));
    printf("{\"fixture\":\"host_view_probe\",\"event\":\"active\",\"rc\":%zd,\"errno\":%d}\n", n, n < 0 ? errno : 0);
    CHECK(n > 0 || errno == ENOENT);

    d = opendir("/proc/host/proc");
    CHECK(d != NULL);
    if (!d)
        return 1;
    printf("{\"fixture\":\"host_view_probe\",\"event\":\"pids\",\"pids\":[");
    while ((e = readdir(d))) {
        char *end;
        unsigned long pid = strtoul(e->d_name, &end, 10);
        if (*end || e->d_name[0] == '.')
            continue;
        printf("%s%lu", first ? "" : ",", pid);
        first = 0;
        npids++;
    }
    printf("]}\n");
    rewinddir(d);
    while ((e = readdir(d))) {
        char *end, name[64] = "", state[64] = "", nth[32] = "", mem[512] = "", extras[256] = "";
        unsigned long pid = strtoul(e->d_name, &end, 10);
        DIR *pd;
        struct dirent *f;
        ssize_t nm, nmaps;
        int nmap_lines = 0;
        char *line;

        if (*end || e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "/proc/host/proc/%lu/name", pid);
        nm = slurp(path, name, sizeof(name));
        if (nm < 0)
            continue;                                    /* the process exited since the listing */
        if (nm > 0 && name[nm - 1] == '\n') name[nm - 1] = 0;
        snprintf(path, sizeof(path), "/proc/host/proc/%lu/state", pid); slurp(path, state, sizeof(state));
        snprintf(path, sizeof(path), "/proc/host/proc/%lu/nthreads", pid); slurp(path, nth, sizeof(nth));
        snprintf(path, sizeof(path), "/proc/host/proc/%lu/mem", pid); slurp(path, mem, sizeof(mem));
        snprintf(path, sizeof(path), "/proc/host/proc/%lu/maps", pid); nmaps = slurp(path, big, sizeof(big));
        for (line = strtok(big, "\n"); nmaps > 0 && line; line = strtok(NULL, "\n")) {
            unsigned long long s, en;
            char perms[8];
            if (sscanf(line, "%llx-%llx %7s", &s, &en, perms) != 3 || en <= s || strlen(perms) != 4) { CHECK(0 && "maps line format"); break; }
            nmap_lines++;
        }
        snprintf(path, sizeof(path), "/proc/host/proc/%lu", pid);
        pd = opendir(path);
        if (pd) {
            while ((f = readdir(pd)))
                if (f->d_name[0] != '.' && strlen(extras) + strlen(f->d_name) + 2 < sizeof(extras)) { strcat(extras, f->d_name); strcat(extras, " "); }
            closedir(pd);
        }
        if (access(path, F_OK) != 0)
            continue;                                    /* exited while we read its files */
        printf("{\"fixture\":\"host_view_probe\",\"event\":\"proc\",\"pid\":%lu,\"name\":\"%s\",\"nthreads\":%ld,\"state\":%d,\"maps_lines\":%d,\"mem_bytes\":%zu,\"entries\":\"%s\"}\n",
               pid, name, strtol(nth, NULL, 10), state[0], nmap_lines, strlen(mem), extras);
        CHECK(name[0] != 0 && nth[0] != 0 && state[0] != 0 && strlen(mem) > 0);
    }
    closedir(d);
    CHECK(npids > 0);
    EVENT("done", ",\"npids\":%d,\"fails\":%d", npids, fails);
    return fails != 0;
}

static int hold(int seconds)
{
    unsigned char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    uint64_t ent = 0;
    int fd;

    CHECK(p != MAP_FAILED);
    pattern(p);
    fd = open("/proc/self/pagemap", O_RDONLY);
    CHECK(fd >= 0 && pread(fd, &ent, 8, ((uintptr_t)p / 4096) * 8) == 8);
    CHECK(ent >> 63);                                    /* present */
    printf("{\"fixture\":\"host_view_probe\",\"event\":\"hold\",\"gpa\":%llu}\n", (unsigned long long)((ent & ((1ull << 55) - 1)) * 4096));
    fflush(stdout);
    sleep(seconds);
    return fails != 0;
}

static int phys(uint64_t pa)
{
    unsigned char want[4096], got[4096], *m;
    int fd = open("/proc/host/phys", O_RDWR), rfd;
    off_t pageoff = pa & 4095;

    pattern(want);
    CHECK(fd >= 0);
    if (fd < 0)
        return 1;
    memset(got, 0, sizeof(got));
    CHECK(pread(fd, got, 4096 - pageoff, pa) == 4096 - pageoff && !memcmp(got, want + pageoff, 4096 - pageoff));
    EVENT("pread", ",\"match\":%d", !memcmp(got, want + pageoff, 4096 - pageoff));
    /* a small unaligned read crossing no page, and a read across a page boundary (chunked by the driver) */
    memset(got, 0, sizeof(got));
    CHECK(pread(fd, got, 16, pa) == 16 && !memcmp(got, want + pageoff, 16 <= 4096 - pageoff ? 16 : 4096 - pageoff));
    /* writes are refused without host.phys_rw=1 */
    errno = 0;
    CHECK(pwrite(fd, got, 8, pa) < 0 && errno == EPERM);
    EVENT("pwrite_refused", ",\"errno\":%d", errno);
    /* mmap straight in */
    rfd = open("/proc/host/phys", O_RDONLY);
    m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, rfd, pa & ~4095ull);
    CHECK(m != MAP_FAILED);
    if (m != MAP_FAILED) {
        CHECK(!memcmp(m, want, 4096));
        EVENT("mmap", ",\"match\":%d", !memcmp(m, want, 4096));
        munmap(m, 4096);
    }
    errno = 0;
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pa & ~4095ull) == MAP_FAILED && errno == EPERM);    /* an O_RDWR fd: the driver refuses it (EPERM), not the VFS (EACCES) */
    EVENT("done", ",\"fails\":%d", fails);
    return fails != 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "files"))
        return files();
    if (argc >= 3 && !strcmp(argv[1], "hold"))
        return hold(atoi(argv[2]));
    if (argc >= 3 && !strcmp(argv[1], "phys"))
        return phys(strtoull(argv[2], NULL, 0));
    fprintf(stderr, "usage: host_view_probe files | hold SECONDS | phys PA\n");
    return 2;
}
