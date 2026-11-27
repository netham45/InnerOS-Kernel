/* shm_sparse_probe: does mmap(MAP_SHARED) of a sparse tmpfs file allocate/populate pages that were never touched?
 * Wine's server creates every anonymous section as an ftruncate()d tmpfs file (tmpmap-*) and Chromium maps 25 MiB pools of which only the first page is ever written.
 * Native Linux: st_blocks stays ~4 KiB, Rss of the mapping ~one page, tmpfs 'used' grows by one page.  Prints used/Rss/st_blocks after each step.
 * WINE_GROW=1 uses Wine server's grow_file() sequence (pwrite 1 byte at offset size, then ftruncate(size)) instead of a plain ftruncate.
 * usage: shm_sparse_probe [dir=/run/user/UID] [pools=8] [mib=25] */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
static long rss_kb(void *a)
{
    FILE *f = fopen("/proc/self/smaps", "r"); char l[512]; unsigned long lo, hi; long rss = -1; int in = 0;
    while (f && fgets(l, sizeof l, f)) {
        if (sscanf(l, "%lx-%lx ", &lo, &hi) == 2) in = ((unsigned long)a >= lo && (unsigned long)a < hi);
        else if (in && !strncmp(l, "Rss:", 4)) { rss = atol(l + 4); break; }
    }
    if (f) fclose(f);
    return rss;
}
static long used_kb(const char *d) { struct statvfs v; statvfs(d, &v); return (long)((v.f_blocks - v.f_bfree) * (v.f_frsize / 1024)); }
int main(int argc, char **argv)
{
    char dir[256]; snprintf(dir, sizeof dir, "/run/user/%d", getuid());
    if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
    int pools = argc > 2 ? atoi(argv[2]) : 8; long size = (argc > 3 ? atol(argv[3]) : 25) * 1024 * 1024 + 4096;
    long u0 = used_kb(dir); int bad = 0;
    printf("dir=%s pools=%d size=%ld used0=%ld kB\n", dir, pools, size, u0);
    for (int i = 0; i < pools; i++) {
        char p[300]; snprintf(p, sizeof p, "%s/sparse-%d-%d", dir, getpid(), i);
        int fd = open(p, O_RDWR | O_CREAT | O_EXCL, 0600); unlink(p);
        if (fd < 0) { perror("create"); return 2; }
        if (getenv("WINE_GROW")) { char z = 0; if (pwrite(fd, &z, 1, size) < 0) { perror("pwrite"); return 2; } ftruncate(fd, size); }   /* Wine's server/mapping.c grow_file(): write one byte at EOF+size, then ftruncate(size) */
        else if (ftruncate(fd, size)) { perror("create"); return 2; }
        long u1 = used_kb(dir);
        char *a = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); if (a == MAP_FAILED) { perror("mmap"); return 2; }
        long u2 = used_kb(dir), r2 = rss_kb(a);
        memset(a, 0xab, 4096);                       /* write the first page only, like the Chromium pool header */
        struct stat st; fstat(fd, &st);
        long u3 = used_kb(dir), r3 = rss_kb(a);
        printf("pool %d: after ftruncate used+%ld kB | after mmap used+%ld kB rss=%ld kB | after 1-page write used+%ld kB rss=%ld kB st_blocks=%ld kB\n",
               i, u1 - u0, u2 - u0, r2, u3 - u0, r3, (long)st.st_blocks / 2);
        if (u3 - u0 > (long)(i + 1) * 64 || r3 > 256) bad = 1;
    }
    printf("SHM_SPARSE_RESULT %s (a sparse pool must cost ~4-64 kB of tmpfs and ~4 kB Rss; used grew %ld kB for %d pools)\n", bad ? "FAIL" : "PASS", used_kb(dir) - u0, pools);
    return bad;
}
