/* Guest-side probe of /proc/host (docs/HOST_VIEW.md): one JSON line per event.
 *   files            read every file of /proc/host (mem, active, proc/<pid>/{name,state,nthreads,mem,maps,extras}); print the pid list
 *   hold SECONDS     allocate a page filled with a known pattern, print its guest-physical address, keep it for SECONDS
 *   phys PA          pread and mmap /proc/host/phys at host physical address PA and compare with the pattern; pwrite must be refused (no host.phys_rw)
 *   devmem PA LEN    read [PA, PA+LEN) of /proc/host/phys exactly the way dmidecode 3.5 mem_chunk() does (util.c): open O_RDONLY, fstat, refuse a root caller's non-character-device file,
 *                    mmap PROT_READ MAP_SHARED at the page-aligned offset, else lseek + read; compare with a plain pread of the same range
 *   holes            stat, lseek, pread at addresses no host mapping covers (EFAULT, never a host fault), a read that straddles the end of the mapped memory, mmap refusals
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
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

static sigjmp_buf bus_env;
static void on_bus(int sig) { (void)sig; siglongjmp(bus_env, 1); }

/* memcpy that reports a bus error instead of dying of it: 0 = copied, -1 = SIGBUS/SIGSEGV */
static int guarded_copy(void *dst, const void *src, size_t n)
{
    struct sigaction sa, ob, os;
    int rc = 0;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_bus;
    sigaction(SIGBUS, &sa, &ob);
    sigaction(SIGSEGV, &sa, &os);
    if (sigsetjmp(bus_env, 1) == 0)
        memcpy(dst, src, n);
    else
        rc = -1;
    sigaction(SIGBUS, &ob, NULL);
    sigaction(SIGSEGV, &os, NULL);
    return rc;
}

static void hex16(const unsigned char *p, size_t n, char *out)
{
    for (size_t i = 0; i < 16 && i < n; i++)
        sprintf(out + 2 * i, "%02x", p[i]);
}

static unsigned long sum_of(const unsigned char *p, size_t n)
{
    unsigned long s = 0;
    for (size_t i = 0; i < n; i++)
        s = s * 31 + p[i];
    return s;
}

/* dmidecode 3.5 util.c mem_chunk(), step for step */
static int devmem(uint64_t base, size_t len)
{
    const char *devmem_path = "/proc/host/phys";
    struct stat st;
    int fd = open(devmem_path, O_RDONLY), rfd, via_mmap = 0, ok = 0, same = -1, bus = 0, mmap_errno = 0;
    unsigned char *p = malloc(len), *q = malloc(len);
    char hx[40] = "";
    off_t mmoffset;
    void *mmp;
    ssize_t n;

    CHECK(fd >= 0 && p && q);
    if (fd < 0 || !p || !q)
        return 1;
    if (fstat(fd, &st) == -1 || (geteuid() == 0 && !S_ISCHR(st.st_mode))) {          /* dmidecode: "Can't read memory from %s" */
        EVENT("devmem", ",\"base\":%llu,\"len\":%zu,\"ok\":0,\"chr_refused\":1,\"mode\":%o", (unsigned long long)base, len, (unsigned)st.st_mode);
        CHECK(0 && "not a character device");
        return 1;
    }
    if (S_ISREG(st.st_mode) && (off_t)(base + len) > st.st_size) {
        EVENT("devmem", ",\"base\":%llu,\"len\":%zu,\"ok\":0,\"beyond_eof\":1", (unsigned long long)base, len);
        CHECK(0 && "beyond end of file");
        return 1;
    }
    mmoffset = base % sysconf(_SC_PAGESIZE);
    mmp = mmap(NULL, mmoffset + len, PROT_READ, MAP_SHARED, fd, base - mmoffset);
    if (mmp != MAP_FAILED) {
        if (guarded_copy(p, (unsigned char *)mmp + mmoffset, len) == 0) {
            via_mmap = 1;
            ok = 1;
        } else {
            bus = 1;                                        /* mapped, then a bus error on first touch: dmidecode would be killed */
        }
        munmap(mmp, mmoffset + len);
    } else {
        mmap_errno = errno;
    }
    if (!ok && !bus) {                                      /* try_read: lseek + read */
        size_t got = 0;
        if (lseek(fd, base, SEEK_SET) == -1) {
            EVENT("devmem", ",\"base\":%llu,\"len\":%zu,\"ok\":0,\"lseek_errno\":%d", (unsigned long long)base, len, errno);
            CHECK(0 && "lseek");
            return 1;
        }
        while (got < len && (n = read(fd, p + got, len - got)) > 0)
            got += (size_t)n;
        ok = got == len;
        if (!ok)
            EVENT("devmem_read_failed", ",\"got\":%zu,\"errno\":%d", got, errno);
    }
    rfd = open(devmem_path, O_RDONLY);
    if (ok && rfd >= 0) {
        n = pread(rfd, q, len, base);
        same = n == (ssize_t)len && !memcmp(p, q, len);
    }
    if (ok)
        hex16(p, len, hx);
    EVENT("devmem", ",\"base\":%llu,\"len\":%zu,\"ok\":%d,\"via\":\"%s\",\"mmap_errno\":%d,\"bus\":%d,\"same_as_pread\":%d,\"sum\":%lu,\"hex16\":\"%s\"",
          (unsigned long long)base, len, ok, via_mmap ? "mmap" : "read", mmap_errno, bus, same, ok ? sum_of(p, len) : 0, hx);
    CHECK(ok && same == 1 && !bus);
    return fails != 0;
}

static int holes(void)
{
    int fd = open("/proc/host/phys", O_RDONLY);
    struct stat st;
    unsigned char buf[8192];
    uint64_t b, straddle = 0;
    void *m;
    ssize_t n;

    CHECK(fd >= 0);
    if (fd < 0)
        return 1;
    CHECK(fstat(fd, &st) == 0);
    EVENT("stat", ",\"mode\":%o,\"is_chr\":%d,\"is_reg\":%d,\"size\":%llu", (unsigned)st.st_mode, S_ISCHR(st.st_mode) ? 1 : 0, S_ISREG(st.st_mode) ? 1 : 0, (unsigned long long)st.st_size);
    CHECK(S_ISCHR(st.st_mode));

    CHECK(lseek(fd, 0xF0000, SEEK_SET) == 0xF0000);
    CHECK(lseek(fd, 16, SEEK_CUR) == 0xF0010);
    CHECK(lseek(fd, 0, SEEK_END) == (off_t)(1ull << 48));
    errno = 0;
    CHECK(lseek(fd, -1, SEEK_SET) == (off_t)-1 && errno == EINVAL);
    EVENT("lseek", ",\"ok\":1");

    /* addresses no host mapping covers: EFAULT, and the host is still alive to answer the next call */
    static const uint64_t far[] = { 1ull << 38, 1ull << 40, 1ull << 41, 1ull << 47, (1ull << 48) - 4096 };
    for (unsigned i = 0; i < sizeof(far) / sizeof(far[0]); i++) {
        errno = 0;
        n = pread(fd, buf, 4096, far[i]);
        EVENT("pread_far", ",\"pa\":%llu,\"rc\":%zd,\"errno\":%d", (unsigned long long)far[i], n, errno);
        CHECK(n == -1 && errno == EFAULT);
    }
    n = pread(fd, buf, 16, 1ull << 48);                      /* past the end of the view: EOF */
    CHECK(n == 0);
    errno = 0;
    n = pread(fd, buf, 16, (1ull << 48) - 8);                /* clipped at the end of the view, then unreadable */
    EVENT("pread_end", ",\"rc\":%zd,\"errno\":%d", n, errno);
    CHECK(n == -1 && errno == EFAULT);

    /* the first unmapped page above a mapped one, on a 1 GiB grid below 256 GiB: a read straddling it returns the mapped part, then EFAULT */
    for (b = 1ull << 30; b <= 256ull << 30 && !straddle; b += 1ull << 30) {
        if (pread(fd, buf, 1, b - 4096) == 1 && pread(fd, buf, 1, b) == -1 && errno == EFAULT)
            straddle = b;
    }
    if (straddle) {
        off_t pos = (off_t)(straddle - 4096);
        ssize_t a, c;
        errno = 0;
        CHECK(lseek(fd, pos, SEEK_SET) == pos);
        a = read(fd, buf, 8192);                             /* the mapped page only */
        errno = 0;
        c = read(fd, buf, 8192);                             /* nothing left to read: EFAULT */
        EVENT("straddle", ",\"boundary\":%llu,\"first\":%zd,\"second\":%zd,\"errno\":%d", (unsigned long long)straddle, a, c, errno);
        CHECK(a == 4096 && c == -1 && errno == EFAULT);
    } else {
        EVENT("straddle", ",\"boundary\":0");               /* no such edge found on the grid (everything below 256 GiB mapped or nothing mapped past the first page) */
    }

    /* mmap: no host page descriptor, no mapping (ENXIO); none of it may bus-error */
    errno = 0;
    m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 1ull << 40);
    EVENT("mmap_far", ",\"failed\":%d,\"errno\":%d", m == MAP_FAILED, errno);
    CHECK(m == MAP_FAILED && errno == ENXIO);
    errno = 0;
    m = mmap(NULL, 16 * 4096, PROT_READ, MAP_SHARED, fd, 0xF0000);          /* the legacy BIOS window dmidecode scans: ROM has no vm_page */
    if (m == MAP_FAILED) {
        EVENT("mmap_bios", ",\"failed\":1,\"errno\":%d", errno);
        CHECK(errno == ENXIO);
    } else {
        unsigned char *copy = malloc(16 * 4096);
        int bus = guarded_copy(copy, m, 16 * 4096);
        EVENT("mmap_bios", ",\"failed\":0,\"bus\":%d", bus != 0);
        CHECK(bus == 0);
        free(copy);
        munmap(m, 16 * 4096);
    }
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
    if (argc >= 4 && !strcmp(argv[1], "devmem"))
        return devmem(strtoull(argv[2], NULL, 0), strtoull(argv[3], NULL, 0));
    if (argc >= 2 && !strcmp(argv[1], "holes"))
        return holes();
    fprintf(stderr, "usage: host_view_probe files | hold SECONDS | phys PA | devmem PA LEN | holes\n");
    return 2;
}
