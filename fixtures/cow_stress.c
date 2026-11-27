/*
 * cow_stress.c - fork-heavy multithreaded copy-on-write integrity (the Firefox / Wine pattern: threads keep writing the heap while other threads fork; the
 * child writes its pages immediately).  A native mapping that stays writable to a page Linux believes is write-protected corrupts one side or both.
 *
 * Heap: PAGES pages of anonymous private memory, one 64-bit word = (page_index << 32 | generation).  W writer threads each own the pages with index % W == id
 * and rewrite them with generation+1 (words in ascending order), verifying the WHOLE page against their shadow generation before every rewrite: any foreign
 * word (a child's marker, another page's index, an old generation) is a mismatch in the PARENT.  F forker threads loop: fork(), waitpid().
 * The child (single thread) immediately
 *   1. scans every page: index must match, generations along a page must be non-increasing (a writer fills ascending: a torn page is legitimate, a regressing one
 *      is not) and >= 1; it records a checksum per page;
 *   2. writes a private marker over a quarter of the pages (COW faults of every kind: read-then-write and write-only) plus a random subset's first word;
 *   3. sleeps 2 ms (the parent keeps writing) and re-checks: its marker pages are unchanged, and EVERY other page still has the checksum of step 1
 *      (a parent write leaking into the child = a shared writable physical page).
 * Mismatches are sent through a pipe to the parent for printing.  A value 0x3ff0000000000000 is tagged NOTE=double-1.0.
 *
 *   cow_stress [writers=6] [forkers=2] [seconds=30] [pages=4096]        (one argument "6:2" works too: lklctl spawn passes one mode + the duration)
 *   cow_stress W:F:LETTERS seconds     LETTERS (any of): f = the last 1024 pages are a MAP_PRIVATE FILE mapping (/mnt/cow_stress.dat; COW from page cache), x = every 3rd forker
 *       iteration is fork+exec of this binary (the exec tears the COW mm down while the parent keeps writing), v = every 3rd is posix_spawn (CLONE_VM|CLONE_VFORK + exec),
 *       c = a churn thread (mmap/touch/mprotect/madvise/munmap of its own regions during the forks), m = a memory-pressure thread (touches ~55% of RAM in a loop),
 *       p = the child flips its pages RO/RW (mprotect) between its writes.
 *
 * gcc -static -O2 -fno-stack-protector -fcf-protection=none -Wall -Wextra -o cow_stress fixtures/cow_stress.c -pthread
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef uint64_t u64;

static unsigned char *g_heap;
static unsigned g_pages = 4096, g_writers = 6, g_forkers = 2, g_seconds = 30;
static atomic_int g_stop;
static atomic_ulong g_forks, g_children_failed, g_parent_errors, g_writes;
static pthread_mutex_t g_print = PTHREAD_MUTEX_INITIALIZER;
extern char **environ;
static int g_opt_f, g_opt_x, g_opt_v, g_opt_c, g_opt_m, g_opt_p;
static unsigned g_file_pages = 1024;
static uint32_t *g_gen;     /* the writers' shadow generation per page (private to each page's owner) */

#define WORDS (4096 / 8)

struct rec { u64 kind, page, word, expected, got, serial; };
enum { K_SCAN_INDEX = 1, K_SCAN_REGRESS, K_SCAN_ZERO, K_MARKER_LOST, K_PARENT_LEAK, K_FIRST_WORD };
static const char *const kind_name[] = { "", "child-scan-index", "child-scan-generation-regress", "child-scan-gen0", "child-marker-lost(parent-write-leaked-into-child-page)",
                                         "child-page-changed-after-fork(parent-write-leaked)", "child-first-word" };

static u64 mix(u64 x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

static void say(const char *who, const char *kind, u64 page, u64 word, u64 exp, u64 got, u64 serial)
{
    pthread_mutex_lock(&g_print);
    printf("COWSTRESS MISMATCH who=%s kind=%s page=%llu word=%llu expected=0x%016llx got=0x%016llx serial=%llu%s\n", who, kind, (unsigned long long)page, (unsigned long long)word,
           (unsigned long long)exp, (unsigned long long)got, (unsigned long long)serial, got == 0x3ff0000000000000ull ? " NOTE=double-1.0" : "");
    fflush(stdout);
    pthread_mutex_unlock(&g_print);
}

static u64 *page_of(unsigned idx) { return (u64 *)(g_heap + (size_t)idx * 4096); }

/* ---- parent writers ---------------------------------------------------------------------------------------------------------------------------------------- */
static void *writer_main(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg, owned = 0, i, w;
    unsigned *list = malloc(g_pages * sizeof(*list));
    u64 rng = mix(id + 100);

    for (i = id; i < g_pages; i += g_writers)
        list[owned++] = i;
    while (!atomic_load(&g_stop)) {
        unsigned idx = list[(rng = mix(rng)) % owned];
        u64 *p = page_of(idx);
        uint32_t g = g_gen[idx];

        for (w = 0; w < WORDS; w++)
            if (p[w] != (((u64)idx << 32) | g)) {
                if (atomic_fetch_add(&g_parent_errors, 1) < 50)
                    say("parent", "parent-page-foreign-word", idx, w, ((u64)idx << 32) | g, p[w], 0);
                break;
            }
        g++;
        for (w = 0; w < WORDS; w++)
            p[w] = ((u64)idx << 32) | g;
        g_gen[idx] = g;
        atomic_fetch_add(&g_writes, 1);
        if ((rng & 63) == 0)
            sched_yield();
    }
    free(list);
    return NULL;
}

/* ---- the child ----------------------------------------------------------------------------------------------------------------------------------------------- */
static void child_report(int fd, u64 kind, u64 page, u64 word, u64 exp, u64 got, u64 serial)
{
    struct rec r = { kind, page, word, exp, got, serial };

    if (write(fd, &r, sizeof(r)) < 0)
        _exit(99);
}

static int child_body(int fd, u64 serial)
{
    unsigned idx, w, errors = 0;
    u64 *sum = mmap(NULL, g_pages * sizeof(u64), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    u64 rng = mix(serial);
    struct timespec ts = { 0, 2000000 };

    if (sum == MAP_FAILED)
        return 98;
    /* 1. scan */
    for (idx = 0; idx < g_pages; idx++) {
        u64 *p = page_of(idx), s = 0;
        uint32_t last = 0xffffffffu;

        for (w = 0; w < WORDS; w++) {
            u64 v = p[w];
            uint32_t g = (uint32_t)v;

            s = s * 1099511628211ull + v;
            if ((v >> 32) != idx) {
                if (errors++ < 20)
                    child_report(fd, K_SCAN_INDEX, idx, w, (u64)idx << 32, v, serial);
                break;
            }
            if (g == 0) {
                if (errors++ < 20)
                    child_report(fd, K_SCAN_ZERO, idx, w, (u64)idx << 32 | 1, v, serial);
                break;
            }
            if (last != 0xffffffffu && g > last) {
                if (errors++ < 20)
                    child_report(fd, K_SCAN_REGRESS, idx, w, last, g, serial);
                break;
            }
            last = g;
        }
        sum[idx] = s;
    }
    /* 2. private writes: a quarter of the pages in full, a random subset's first word only */
    for (idx = 0; idx < g_pages; idx++) {
        u64 *p = page_of(idx);

        if (idx % 4 == (serial & 3)) {
            for (w = 0; w < WORDS; w++)
                p[w] = 0x8000000000000000ull | (serial << 32) | idx;
            sum[idx] = 0;                                   /* verified against the marker below */
        } else if ((rng = mix(rng)) % 16 == 0) {
            p[0] = 0xc000000000000000ull | (serial << 32) | idx;
            sum[idx] = ~0ull;
        }
    }
    if (g_opt_p) {                                      /* RO/RW flips of the whole heap while the parent keeps writing its own copy */
        mprotect(g_heap, (size_t)g_pages * 4096, PROT_READ);
        mprotect(g_heap, (size_t)g_pages * 4096, PROT_READ | PROT_WRITE);
        for (idx = 0; idx < g_pages; idx += 8) {
            if (sum[idx] == 0)
                page_of(idx)[0] = 0x8000000000000000ull | (serial << 32) | idx;
        }
    }
    /* 3. the parent keeps writing meanwhile */
    nanosleep(&ts, NULL);
    for (idx = 0; idx < g_pages; idx++) {
        u64 *p = page_of(idx), s = 0;

        if (sum[idx] == 0) {
            for (w = 0; w < WORDS; w++)
                if (p[w] != (0x8000000000000000ull | (serial << 32) | idx)) {
                    if (errors++ < 20)
                        child_report(fd, K_MARKER_LOST, idx, w, 0x8000000000000000ull | (serial << 32) | idx, p[w], serial);
                    break;
                }
        } else if (sum[idx] == ~0ull) {
            if (p[0] != (0xc000000000000000ull | (serial << 32) | idx) && errors++ < 20)
                child_report(fd, K_FIRST_WORD, idx, 0, 0xc000000000000000ull | (serial << 32) | idx, p[0], serial);
        } else {
            for (w = 0; w < WORDS; w++)
                s = s * 1099511628211ull + p[w];
            if (s != sum[idx] && errors++ < 20)
                child_report(fd, K_PARENT_LEAK, idx, 0, sum[idx], s, serial);
        }
    }
    return errors ? 1 : 0;
}


static void *churn_main(void *arg)
{
    u64 rng = mix((u64)(uintptr_t)arg + 555);

    while (!atomic_load(&g_stop)) {
        size_t pages = 8 + (size_t)(mix(rng++) % 120), len = pages * 4096, i;
        unsigned char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (m == MAP_FAILED) {
            usleep(1000);
            continue;
        }
        for (i = 0; i < len; i += 4096)
            m[i] = (unsigned char)(i / 4096 + 1);
        mprotect(m, len, PROT_READ);
        for (i = 0; i < len; i += 4096)
            if (m[i] != (unsigned char)(i / 4096 + 1)) {
                say("churn", "churn-data-lost", i / 4096, 0, i / 4096 + 1, m[i], 0);
                atomic_fetch_add(&g_parent_errors, 1);
                break;
            }
        mprotect(m, len, PROT_READ | PROT_WRITE);
        madvise(m, len, MADV_DONTNEED);
        for (i = 0; i < len; i += 4096)
            if (m[i] != 0) {
                say("churn", "churn-dontneed-not-zero", i / 4096, 0, 0, m[i], 0);
                atomic_fetch_add(&g_parent_errors, 1);
                break;
            }
        munmap(m, len);
        if ((rng & 7) == 0)
            sched_yield();
    }
    return NULL;
}

static void *pressure_main(void *arg)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    unsigned long total_kb = 0;
    size_t want, i;

    (void)arg;
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "MemTotal: %lu kB", &total_kb) == 1)
            break;
    if (f)
        fclose(f);
    want = (size_t)(total_kb ? total_kb : 262144) * 1024 * 55 / 100;
    while (!atomic_load(&g_stop)) {
        unsigned char *m = mmap(NULL, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

        if (m == MAP_FAILED) {
            usleep(10000);
            continue;
        }
        for (i = 0; i < want && !atomic_load(&g_stop); i += 4096)
            m[i] = 1;
        usleep(20000);
        munmap(m, want);
    }
    return NULL;
}

static void *forker_main(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg;
    u64 serial = (u64)id * 1000000u;

    while (!atomic_load(&g_stop)) {
        int pfd[2], status = 0;
        pid_t c;
        struct rec r;
        ssize_t n;

        if (pipe(pfd))
            abort();
        serial++;
        if ((g_opt_x || g_opt_v) && serial % 3 == 0) {          /* spawn-only children: the exec tears the COW mm down */
            char *av[] = { "/mnt/cow_stress", "--exit", NULL };

            if (g_opt_v && (!g_opt_x || serial % 6 == 0)) {
                if (posix_spawn(&c, av[0], NULL, NULL, av, environ))
                    c = -1;
            } else {
                c = fork();
                if (c == 0) {
                    execv(av[0], av);
                    _exit(97);
                }
            }
            close(pfd[0]);
            close(pfd[1]);
            if (c > 0) {
                atomic_fetch_add(&g_forks, 1);
                if (waitpid(c, &status, 0) != c || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                    atomic_fetch_add(&g_children_failed, 1);
                    pthread_mutex_lock(&g_print);
                    printf("COWSTRESS SPAWN-CHILD-ABNORMAL status=0x%x serial=%llu\n", status, (unsigned long long)serial);
                    fflush(stdout);
                    pthread_mutex_unlock(&g_print);
                }
            } else {
                usleep(1000);
            }
            usleep(500 + (unsigned)(mix(serial) % 3000));
            continue;
        }
        c = fork();
        if (c == 0) {
            close(pfd[0]);
            _exit(child_body(pfd[1], serial & 0x7fffff));
        }
        close(pfd[1]);
        if (c < 0) {
            close(pfd[0]);
            usleep(1000);
            continue;
        }
        atomic_fetch_add(&g_forks, 1);
        if (waitpid(c, &status, 0) != c)
            status = 0xff00;
        while ((n = read(pfd[0], &r, sizeof(r))) == (ssize_t)sizeof(r))
            say("child", kind_name[r.kind], r.page, r.word, r.expected, r.got, r.serial);
        close(pfd[0]);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            atomic_fetch_add(&g_children_failed, 1);
            if (!WIFEXITED(status) || WEXITSTATUS(status) > 1) {
                pthread_mutex_lock(&g_print);
                printf("COWSTRESS CHILD-ABNORMAL status=0x%x serial=%llu\n", status, (unsigned long long)serial);
                fflush(stdout);
                pthread_mutex_unlock(&g_print);
            }
        }
        usleep(500 + (unsigned)(mix(serial) % 3000));
    }
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t th[64];
    unsigned i, n = 0;
    unsigned long last = 0;
    int stalled = 0, colon = argc > 1 && strchr(argv[1], ':');
    const char *letters = NULL;

    if (argc > 1 && !strcmp(argv[1], "--exit"))
        return 0;

    if (argc > 1)
        g_writers = (unsigned)atoi(argv[1]);
    if (colon) {
        g_forkers = (unsigned)atoi(strchr(argv[1], ':') + 1);
        letters = strchr(strchr(argv[1], ':') + 1, ':');
        if (letters) {
            letters++;
            g_opt_f = strchr(letters, 'f') != NULL;
            g_opt_x = strchr(letters, 'x') != NULL;
            g_opt_v = strchr(letters, 'v') != NULL;
            g_opt_c = strchr(letters, 'c') != NULL;
            g_opt_m = strchr(letters, 'm') != NULL;
            g_opt_p = strchr(letters, 'p') != NULL;
        }
    }
    if (argc > 2) {
        if (colon)
            g_seconds = (unsigned)atoi(argv[2]);          /* "W:F" + seconds (lklctl spawn) */
        else
            g_forkers = (unsigned)atoi(argv[2]);
    }
    if (argc > 3 && !colon)
        g_seconds = (unsigned)atoi(argv[3]);
    if (argc > 4)
        g_pages = (unsigned)atoi(argv[4]);
    if (g_writers < 1 || g_writers > 32)
        g_writers = 6;
    if (g_forkers < 1 || g_forkers > 16)
        g_forkers = 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_heap = mmap(NULL, (size_t)g_pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_gen = calloc(g_pages, sizeof(*g_gen));
    if (g_heap == MAP_FAILED || !g_gen)
        return 90;
    if (g_opt_f && g_pages > g_file_pages) {            /* the tail of the heap is a private file mapping: COW from the page cache */
        int fd = open("/mnt/cow_stress.dat", O_RDWR | O_CREAT | O_TRUNC, 0644);
        unsigned k, w;
        u64 buf[WORDS];

        if (fd < 0) {
            printf("COWSTRESS NOTE: cannot create /mnt/cow_stress.dat (%d): file region disabled\n", errno);
            g_opt_f = 0;
        } else {
            for (k = g_pages - g_file_pages; k < g_pages; k++) {
                for (w = 0; w < WORDS; w++)
                    buf[w] = ((u64)k << 32) | 1;
                if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf))
                    return 91;
            }
            fsync(fd);
            if (mmap(g_heap + (size_t)(g_pages - g_file_pages) * 4096, (size_t)g_file_pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) == MAP_FAILED)
                return 92;
            close(fd);
        }
    }
    for (i = 0; i < g_pages; i++) {
        unsigned w;

        for (w = 0; w < WORDS; w++)
            if (page_of(i)[w] != (((u64)i << 32) | 1))      /* (a file page already has it) */
                page_of(i)[w] = ((u64)i << 32) | 1;
        g_gen[i] = 1;
    }
    printf("COWSTRESS START writers=%u forkers=%u seconds=%u pages=%u opts=f%dx%dv%dc%dm%dp%d pid=%d\n", g_writers, g_forkers, g_seconds, g_pages, g_opt_f, g_opt_x, g_opt_v, g_opt_c, g_opt_m, g_opt_p, (int)getpid());
    for (i = 0; i < g_writers; i++)
        pthread_create(&th[n++], NULL, writer_main, (void *)(uintptr_t)i);
    for (i = 0; i < g_forkers; i++)
        pthread_create(&th[n++], NULL, forker_main, (void *)(uintptr_t)i);
    if (g_opt_c)
        pthread_create(&th[n++], NULL, churn_main, (void *)(uintptr_t)1);
    if (g_opt_m)
        pthread_create(&th[n++], NULL, pressure_main, NULL);
    for (i = 0; i < g_seconds * 2 && !stalled; i++) {
        struct timespec ts = { 0, 500000000 };

        nanosleep(&ts, NULL);
        if (i % 20 == 19) {
            unsigned long p = atomic_load(&g_forks) + atomic_load(&g_writes);

            if (p == last) {
                printf("COWSTRESS STALL: no progress for 10 s (forks=%lu writes=%lu)\n", atomic_load(&g_forks), atomic_load(&g_writes));
                stalled = 1;
            }
            last = p;
        }
    }
    atomic_store(&g_stop, 1);
    for (i = 0; i < n && !stalled; i++)
        pthread_join(th[i], NULL);
    printf("COWSTRESS RESULT %s forks=%lu children_failed=%lu parent_errors=%lu writes=%lu stalled=%d\n",
           atomic_load(&g_children_failed) || atomic_load(&g_parent_errors) || stalled ? "fail" : "pass", atomic_load(&g_forks), atomic_load(&g_children_failed),
           atomic_load(&g_parent_errors), atomic_load(&g_writes), stalled);
    fflush(stdout);
    return atomic_load(&g_children_failed) || atomic_load(&g_parent_errors) || stalled ? 1 : 0;
}
