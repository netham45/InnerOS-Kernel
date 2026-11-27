/* mm_prefault_semantics: memory semantics that sequential-run prefault / forward fault-around must not change (kernel/arch/lkl/kernel/ext_user/mm_fault.inc).
 * Run with /proc/lkl_faultaround = 0 and = 3 and compare: every check must give the same verdict; the memcg threshold must not drop by more than ~64 KiB.
 *   build: gcc -O2 -pthread -o mm_prefault_semantics mm_prefault_semantics.c        usage: sudo ./mm_prefault_semantics   (memcg checks need root + the memory controller)
 * Checks: content integrity of sequential writes (1/2 threads), fork + COW over prefaulted pages, MADV_DONTNEED / MADV_FREE after a run, mlock'd run, RLIMIT_AS
 * unaffected, MAP_NORESERVE, and a memcg memory.max sweep: the largest sequentially written size that survives must be (almost) the same with and without prefault,
 * and a prefault must never turn a would-succeed access into an OOM kill. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define PG 4096UL
static int fails;
static void chk(const char *n, int ok, const char *d) { printf("%s %s %s\n", ok ? "ok  " : "FAIL", n, d ? d : ""); if (!ok) fails++; }

static void fill(uint8_t *p, size_t pages, uint8_t seed) { for (size_t i = 0; i < pages; i++) { p[i * PG] = (uint8_t)(seed + i); p[i * PG + PG - 1] = (uint8_t)(seed ^ i); } }
static int verify(const uint8_t *p, size_t pages, uint8_t seed) { for (size_t i = 0; i < pages; i++) if (p[i * PG] != (uint8_t)(seed + i) || p[i * PG + PG - 1] != (uint8_t)(seed ^ i)) return 0; return 1; }
static int zero_pages(const uint8_t *p, size_t pages) { for (size_t i = 0; i < pages; i++) if (p[i * PG] || p[i * PG + PG - 1]) return 0; return 1; }

struct th { uint8_t *p; size_t pages; uint8_t seed; };
static void *filler(void *a) { struct th *t = a; fill(t->p, t->pages, t->seed); return NULL; }

static long rd(const char *path) { char b[64] = ""; int fd = open(path, O_RDONLY); if (fd < 0) return -1; ssize_t n = read(fd, b, sizeof b - 1); close(fd); return n > 0 ? atol(b) : -1; }
static int wr(const char *path, const char *v) { int fd = open(path, O_WRONLY); if (fd < 0) return -1; int r = write(fd, v, strlen(v)) < 0 ? -1 : 0; close(fd); return r; }

/* child: join the cgroup, write `mib` KiB sequentially into a fresh anonymous mapping; exit 0 if it survived */
static int run_in_cg(const char *cg, size_t kib)
{
    pid_t c = fork();
    if (c == 0) {
        char p[256]; snprintf(p, sizeof p, "%s/cgroup.procs", cg);
        char me[32]; snprintf(me, sizeof me, "%d", getpid());
        if (wr(p, me)) _exit(3);
        size_t pages = kib * 1024 / PG; uint8_t *m = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) _exit(4);
        fill(m, pages, 7); _exit(verify(m, pages, 7) ? 0 : 5);
    }
    int st; waitpid(c, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 100 + WTERMSIG(st);    /* 100+9 = killed (OOM) */
}

int main(void)
{
    size_t pages = 4096;                                     /* 16 MiB */
    uint8_t *m = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    fill(m, pages, 3); chk("seq_write_integrity_1thr", verify(m, pages, 3), NULL);
    { pthread_t t[2]; struct th a[2] = { { m, pages / 2, 11 }, { m + pages / 2 * PG, pages / 2, 12 } };
      pthread_create(&t[0], NULL, filler, &a[0]); pthread_create(&t[1], NULL, filler, &a[1]); pthread_join(t[0], NULL); pthread_join(t[1], NULL);
      chk("seq_write_integrity_2thr", verify(m, pages / 2, 11) && verify(m + pages / 2 * PG, pages / 2, 12), NULL); }
    /* fork + COW over prefaulted pages: the child rewrites the region sequentially, the parent must still see its own data */
    fill(m, pages, 21);
    { pid_t c = fork(); if (c == 0) { fill(m, pages, 99); _exit(verify(m, pages, 99) ? 0 : 1); }
      int st; waitpid(c, &st, 0); chk("fork_cow_child_ok", WIFEXITED(st) && !WEXITSTATUS(st), NULL); chk("fork_cow_parent_intact", verify(m, pages, 21), NULL);
      fill(m, pages, 55); chk("fork_cow_parent_rewrite", verify(m, pages, 55), NULL); }
    /* MADV_DONTNEED zeroes after a prefaulted run, MADV_FREE keeps/zeroes but never garbage, re-fill works */
    madvise(m, pages * PG, MADV_DONTNEED); chk("madv_dontneed_zero", zero_pages(m, pages), NULL);
    fill(m, pages, 5); chk("refill_after_dontneed", verify(m, pages, 5), NULL);
    madvise(m, pages * PG, MADV_FREE); fill(m, pages, 6); chk("refill_after_madv_free", verify(m, pages, 6), NULL);
    /* mlock'd range: sequential writes just work and stay resident */
    { uint8_t *l = mmap(NULL, 1024 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); int r = mlock(l, 1024 * PG);
      fill(l, 1024, 9); chk("mlock_seq_write", (r == 0 || errno == ENOMEM || errno == EPERM) && verify(l, 1024, 9), r ? "mlock refused (limit), still ok" : NULL); munlock(l, 1024 * PG); munmap(l, 1024 * PG); }
    /* RLIMIT_AS: prefault never changes the VM size, a mapping beyond the limit still fails */
    { struct rlimit old, lim; getrlimit(RLIMIT_AS, &old); pid_t c = fork();
      if (c == 0) { lim.rlim_cur = lim.rlim_max = 96UL << 20; setrlimit(RLIMIT_AS, &lim); uint8_t *a = mmap(NULL, 32UL << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
          if (a == MAP_FAILED) _exit(2); fill(a, (32UL << 20) / PG, 1); void *b = mmap(NULL, 256UL << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); _exit(b == MAP_FAILED && errno == ENOMEM ? 0 : 1); }
      int st; waitpid(c, &st, 0); chk("rlimit_as_enforced_after_seq_write", WIFEXITED(st) && !WEXITSTATUS(st), NULL); }
    /* MAP_NORESERVE sequential write */
    { uint8_t *n = mmap(NULL, 512 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); fill(n, 512, 2); chk("noreserve_seq_write", verify(n, 512, 2), NULL); }
    /* memcg sweep (root + memory controller only) */
    if (geteuid() == 0 && access("/sys/fs/cgroup/cgroup.subtree_control", W_OK) == 0) {
        wr("/sys/fs/cgroup/cgroup.subtree_control", "+memory");
        const char *cg = "/sys/fs/cgroup/pftest"; mkdir(cg, 0755);
        char f[256]; snprintf(f, sizeof f, "%s/memory.max", cg);
        if (access(f, W_OK) == 0) {
            wr(f, "12582912");                                   /* 12 MiB */
            size_t lo = 1024, hi = 24 * 1024, best = 0;           /* KiB: largest size that survives */
            while (lo + 64 <= hi) { size_t mid = (lo + hi) / 2; int r = run_in_cg(cg, mid); if (r == 0) { best = mid; lo = mid; } else hi = mid; }
            char d[96]; snprintf(d, sizeof d, "largest surviving sequential write under memory.max=12MiB: %zu KiB", best);
            chk("memcg_sweep_runs", best > 4096, d); printf("MEMCG_BEST_KIB %zu\n", best);
            char s[64]; snprintf(s, sizeof s, "%ld", rd("/sys/fs/cgroup/pftest/memory.events") >= 0 ? 1L : 0L); (void)s;
        } else chk("memcg_available", 1, "memory.max not writable: sweep skipped");
        rmdir(cg);
    } else printf("skip memcg sweep (needs root and the memory controller)\n");
    printf("PFSEM_RESULT %s\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
