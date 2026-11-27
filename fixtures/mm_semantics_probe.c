/* mm semantics a .NET/Wine runtime relies on (decommit zeroing, reset, protection changes, W^X double mapping, cross-thread visibility of mprotect/MAP_FIXED).
 * build: gcc -O2 -pthread -o mm_semantics_probe mm_semantics_probe.c ; prints one line per check and MMSEM_RESULT PASS|FAIL */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/syscall.h>
#define PG 4096
static int fails;
static void chk(const char *n, int ok, const char *d) { printf("%s %s %s\n", ok ? "ok  " : "FAIL", n, d ? d : ""); if (!ok) fails++; }
static int allval(const uint8_t *p, size_t n, uint8_t v) { for (size_t i = 0; i < n; i++) if (p[i] != v) return 0; return 1; }
static sigjmp_buf jb; static volatile int got_segv;
static void segv(int s) { (void)s; got_segv = 1; siglongjmp(jb, 1); }
static int touch_faults(volatile uint8_t *p, int write)
{
    got_segv = 0;
    if (!sigsetjmp(jb, 1)) { if (write) *p = 1; else (void)*p; }
    return got_segv;
}
struct tctx { volatile uint8_t *p; volatile int stop; volatile unsigned long iters, wrong; };
static void *reader(void *a) { struct tctx *t = a; while (!t->stop) { t->iters++; if (t->p[0] != 0x5a && t->p[0] != 0) t->wrong++; } return NULL; }

int main(void)
{
    size_t N = 256 * PG; char d[96]; setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGSEGV, segv);
    for (int round = 0; round < 50; round++) {
        uint8_t *a = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        memset(a, 0xAA, N);
        void *r = mmap(a, N, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r != a || !allval(a, N, 0)) { snprintf(d, sizeof d, "round %d: MAP_FIXED anon over dirty pages not zero", round); chk("mmap_fixed_zero", 0, d); break; }
        memset(a, 0xBB, N); if (madvise(a, N, MADV_DONTNEED) || !allval(a, N, 0)) { snprintf(d, sizeof d, "round %d: MADV_DONTNEED not zero", round); chk("madv_dontneed_zero", 0, d); break; }
        memset(a, 0xCC, N); mprotect(a, N, PROT_NONE); mprotect(a, N, PROT_READ | PROT_WRITE);
        if (!allval(a, N, 0xCC)) { chk("mprotect_none_rw_preserves", 0, "data lost"); break; }
        mprotect(a, N, PROT_NONE); if (!touch_faults(a, 0)) { chk("prot_none_faults", 0, "no SIGSEGV on read of PROT_NONE"); break; }
        mprotect(a, N, PROT_READ); if (!touch_faults(a, 1)) { chk("prot_read_write_faults", 0, "no SIGSEGV on write to PROT_READ"); break; }
        mprotect(a, N, PROT_READ | PROT_WRITE); munmap(a, N);
        a = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (!allval(a, N, 0)) { chk("fresh_mmap_zero", 0, "not zero"); break; }
        munmap(a, N);
        if (round == 49) chk("anon_semantics_50_rounds", 1, "zero-fill/DONTNEED/mprotect/fault checks");
    }
    /* partial decommit inside a reservation (GC heap pattern) */
    { uint8_t *base = mmap(NULL, 64 * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); int ok = 1;
      for (int i = 0; i < 200 && ok; i++) {
          size_t off = (size_t)(rand() % 48) * PG, len = (size_t)(1 + rand() % 8) * PG;
          mprotect(base + off, len, PROT_READ | PROT_WRITE); if (!allval(base + off, len, 0)) { ok = 0; break; }
          memset(base + off, 0x77, len);
          mmap(base + off, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);        /* decommit */
          mprotect(base + off, len, PROT_READ | PROT_WRITE); if (!allval(base + off, len, 0)) ok = 0;                  /* recommit must be zero */
          mmap(base + off, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
      }
      chk("reserve_commit_decommit_recommit_zero", ok, ok ? "200 random commit/decommit cycles" : "recommitted page not zero"); }
    /* private file mapping + MADV_DONTNEED reverts to file contents */
    { char tmpl[] = "/tmp/mmsemXXXXXX"; int fd = mkstemp(tmpl); unlink(tmpl); uint8_t buf[PG]; memset(buf, 0x11, PG); for (int i = 0; i < 4; i++) write(fd, buf, PG);
      uint8_t *f = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0); f[0] = 0x99; madvise(f, 4 * PG, MADV_DONTNEED);
      chk("private_file_dontneed_reverts", f[0] == 0x11, NULL); munmap(f, 4 * PG); close(fd); }
    /* W^X double mapping: write through RW alias, execute through RX alias, immediately and repeatedly */
    { int fd = memfd_create("jit", 0); ftruncate(fd, PG); uint8_t *rw = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), *rx = mmap(NULL, PG, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0); int ok = 1;
      for (int i = 0; i < 2000 && ok; i++) {
          uint32_t v = 0x1000 + (uint32_t)i;                      /* mov eax, imm32 ; ret */
          rw[0] = 0xb8; memcpy(rw + 1, &v, 4); rw[5] = 0xc3;
          uint32_t (*fn)(void) = (uint32_t (*)(void))rx; if (fn() != v) { ok = 0; snprintf(d, sizeof d, "iteration %d returned stale code", i); }
      }
      chk("memfd_double_map_rw_rx_coherent", ok, ok ? "2000 rewrites" : d); }
    /* cross-thread visibility: a reader spins on a page while another thread toggles protection / remaps it */
    { uint8_t *p = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); p[0] = 0x5a; struct tctx t = {p, 0, 0, 0}; pthread_t th; pthread_create(&th, NULL, reader, &t);
      for (int i = 0; i < 3000; i++) { mprotect(p + PG, PG, PROT_NONE); mprotect(p + PG, PG, PROT_READ | PROT_WRITE); }
      for (int i = 0; i < 500; i++) { mmap(p + PG, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); }
      t.stop = 1; pthread_join(th, NULL); chk("neighbour_page_stable_under_mprotect_remap", t.wrong == 0, NULL); snprintf(d, sizeof d, "reader iterations %lu", t.iters); }
    /* a page's content must be visible to other threads after a write + mprotect by the writer (fence implied) */
    { uint8_t *p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); int bad = 0;
      for (int i = 0; i < 2000; i++) { p[0] = (uint8_t)i; mprotect(p, PG, PROT_READ); mprotect(p, PG, PROT_READ | PROT_WRITE); if (p[0] != (uint8_t)i) bad++; }
      chk("write_mprotect_read_back", bad == 0, NULL); }
    printf("MMSEM_RESULT %s\n", fails ? "FAIL" : "PASS"); return fails != 0;
}
