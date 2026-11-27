/*
 * mm_prot_matrix.c - every PROT combination x read/write/exec access x mmap type, fresh and after mprotect transitions, one result line per case.
 * Run on real Linux x86-64 (the reference) and in the guest and diff the outputs: every line must be identical.  Output is deterministic:
 *   D <type> <prot> <access> <result>              fresh mmap(prot), first access faults the page in (exec is skipped: nothing executable to run)
 *   T <type> <prot> <access> <mprotect> <result>   mmap RW, touch (ret byte written), mprotect(prot), access
 *   X <type> <p1> <p2> <access> <result>           mmap RW, touch, mprotect(p1), read access, mprotect(p2), access
 * result: ok | SEGV | BUS | ILL | mmap=<errno> | mprotect=<errno>.   The only legitimate difference is the execute-only READ result on hardware with PKU
 * (Linux then implements PROT_EXEC via a protection key and a read faults); the first output line prints whether this machine has it.
 *
 *   gcc -O1 -o mm_prot_matrix mm_prot_matrix.c && ./mm_prot_matrix
 */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static sigjmp_buf jb;
static volatile int sig;

static void handler(int s)
{
    sig = s;
    siglongjmp(jb, 1);
}

static int protv(int m)
{
    return (m & 1 ? PROT_READ : 0) | (m & 2 ? PROT_WRITE : 0) | (m & 4 ? PROT_EXEC : 0);
}

static const char *pn(int m)
{
    static char b[8][4];
    char *s = b[m];

    s[0] = m & 1 ? 'r' : '-'; s[1] = m & 2 ? 'w' : '-'; s[2] = m & 4 ? 'x' : '-'; s[3] = 0;
    return s;
}

static const char *an(int a) { return a == 0 ? "read" : a == 1 ? "write" : "exec"; }

/* 0 = read, 1 = write, 2 = exec (call the page; it holds a `ret`) */
static const char *access_page(unsigned char *p, int a)
{
    static char r[16];
    struct sigaction sa;
    volatile unsigned char sink;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL);
    sig = 0;
    if (sigsetjmp(jb, 1) == 0) {
        if (a == 0) sink = *(volatile unsigned char *)p;
        else if (a == 1) *(volatile unsigned char *)p = 0xC3;
        else ((void (*)(void))p)();
        (void)sink;
        return "ok";
    }
    snprintf(r, sizeof(r), "%s", sig == SIGSEGV ? "SEGV" : sig == SIGBUS ? "BUS" : sig == SIGILL ? "ILL" : "SIG?");
    return r;
}

static unsigned char *map(int shared, int prot, size_t pg)
{
    return mmap(NULL, pg, prot, (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANONYMOUS, -1, 0);
}

int main(void)
{
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    int shared, p1, p2, a;
    FILE *f = fopen("/proc/cpuinfo", "r");
    char line[512];
    int pku = 0;

    while (f && fgets(line, sizeof(line), f))
        if (strstr(line, " ospke")) { pku = 1; break; }
    if (f) fclose(f);
    printf("# pku=%d\n", pku);
    for (shared = 0; shared < 2; shared++) {
        const char *t = shared ? "shared" : "private";

        for (p1 = 0; p1 < 8; p1++)
            for (a = 0; a < 2; a++) {                         /* D: fresh mapping */
                unsigned char *p = map(shared, protv(p1), pg);

                if (p == MAP_FAILED) { printf("D %s %s %s mmap=%d\n", t, pn(p1), an(a), errno); continue; }
                printf("D %s %s %s %s\n", t, pn(p1), an(a), access_page(p, a));
                munmap(p, pg);
            }
        for (p1 = 0; p1 < 8; p1++)
            for (a = 0; a < 3; a++) {                         /* T: touched, then mprotect */
                unsigned char *p = map(shared, PROT_READ | PROT_WRITE, pg);
                int rc;

                if (p == MAP_FAILED) { printf("T %s %s %s mmap=%d\n", t, pn(p1), an(a), errno); continue; }
                p[0] = 0xC3;
                rc = mprotect(p, pg, protv(p1));
                if (rc) { printf("T %s %s %s mprotect=%d\n", t, pn(p1), an(a), errno); munmap(p, pg); continue; }
                printf("T %s %s %s %s\n", t, pn(p1), an(a), access_page(p, a));
                munmap(p, pg);
            }
        for (p1 = 0; p1 < 8; p1++)
            for (p2 = 0; p2 < 8; p2++)
                for (a = 0; a < 3; a++) {                     /* X: transitions */
                    unsigned char *p = map(shared, PROT_READ | PROT_WRITE, pg);
                    const char *first;

                    if (p == MAP_FAILED) { printf("X %s %s %s %s mmap=%d\n", t, pn(p1), pn(p2), an(a), errno); continue; }
                    p[0] = 0xC3;
                    if (mprotect(p, pg, protv(p1))) { printf("X %s %s %s %s mprotect=%d\n", t, pn(p1), pn(p2), an(a), errno); munmap(p, pg); continue; }
                    first = access_page(p, 0);                /* read under p1: projects the page where readable */
                    (void)first;
                    if (mprotect(p, pg, protv(p2))) { printf("X %s %s %s %s mprotect=%d\n", t, pn(p1), pn(p2), an(a), errno); munmap(p, pg); continue; }
                    printf("X %s %s %s %s %s\n", t, pn(p1), pn(p2), an(a), access_page(p, a));
                    munmap(p, pg);
                }
    }
    return 0;
}
