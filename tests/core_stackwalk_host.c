/* core_stackwalk_host.c - host test of kernel/arch/lkl/include/asm/lkl_stackwalk.h (the bounded frame-pointer walk behind show_stack).
 *
 * The walker must never dereference a frame outside the window it was given: on the real system an out-of-window frame is unmapped KVA in a NOFAULT map entry and
 * the FreeBSD host PANICS (found by the Windows Steam run: OOM -> dump_stack -> show_stack, "vm_fault_lookup: fault on nofault entry").  Here the window is one RW page
 * between two PROT_NONE guard pages; every bogus chain must end without a fault.  The OLD walker (upstream: "stack && stack - frame <= THREAD_SIZE", no range check)
 * runs in a forked child on the same chains and MUST die of SIGSEGV: it proves the chains really reach the guard and the test can fail.
 * Exit 0 = all passed.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../kernel/arch/lkl/include/asm/lkl_stackwalk.h"

static int g_checks, g_failed;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static unsigned long g_seen[64];
static int g_nseen;
static int visit(void *ctx, unsigned long ret) { (void)ctx; if (g_nseen < 64) g_seen[g_nseen++] = ret; return 0; }
static int visit_stop2(void *ctx, unsigned long ret) { (void)ctx; g_seen[g_nseen++] = ret; return g_nseen >= 2; }

static unsigned char *win;      /* the RW page */
#define PGSZ 4096ul

static struct lkl_stack_frame *F(unsigned long off) { return (struct lkl_stack_frame *)(win + off); }
static void clear(void) { memset(win, 0, PGSZ); g_nseen = 0; }

static int scan_visit(void *ctx, unsigned long w) { *(unsigned long *)ctx += w & 1; return 0; }
static unsigned long g_stop3;
static int scan_stop3(void *ctx, unsigned long w) { (void)ctx; (void)w; return ++g_stop3 >= 3; }
/* the old upstream no-FP scan: runs until the address is thread_size-aligned (reads through an unaligned window end) */
__attribute__((no_sanitize("undefined", "address"))) static void old_scan(unsigned long start, unsigned long thread_size)
{
    volatile unsigned long sink = 0;
    unsigned long *stack = (unsigned long *)start;
    while (((long)stack & (long)(thread_size - 1)) != 0)
        sink += *stack++;
}

/* the old upstream walk, for the mutant proof */
__attribute__((no_sanitize("undefined", "address"))) static void old_walk(unsigned long fp)
{
    struct lkl_stack_frame *frame = (struct lkl_stack_frame *)fp, *stack = frame;
    while (stack && stack - frame <= 4096) {
        volatile unsigned long addr = stack->return_address;
        (void)addr;
        if (stack == stack->next_frame)
            break;
        stack = stack->next_frame;
    }
}

static int old_walk_dies(unsigned long fp)
{
    pid_t p = fork();
    int st = 0;
    if (p == 0) { signal(SIGSEGV, SIG_DFL); signal(SIGBUS, SIG_DFL); old_walk(fp); _exit(0); }
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) && (WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
}

int main(void)
{
    unsigned char *base = mmap(NULL, 3 * PGSZ, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned long lo, hi;
    int n;

    if (base == MAP_FAILED) { perror("mmap"); return 2; }
    win = base + PGSZ;
    if (mprotect(win, PGSZ, PROT_READ | PROT_WRITE)) { perror("mprotect"); return 2; }
    lo = (unsigned long)win; hi = lo + PGSZ;

    /* 1. a good chain: 4 frames, the last one's next = 0 */
    clear();
    F(0x100)->next_frame = F(0x200); F(0x100)->return_address = 0xa1;
    F(0x200)->next_frame = F(0x300); F(0x200)->return_address = 0xa2;
    F(0x300)->next_frame = F(0x400); F(0x300)->return_address = 0xa3;
    F(0x400)->next_frame = NULL;     F(0x400)->return_address = 0xa4;
    n = lkl_stack_walk(lo + 0x100, lo, hi, visit, NULL);
    CHECK(n == 4 && g_nseen == 4 && g_seen[0] == 0xa1 && g_seen[3] == 0xa4);

    /* 2. next frame in the guard page above the window: the last in-window frame is visited, the guard is never touched */
    clear();
    F(0x100)->next_frame = F(0xff0); F(0x100)->return_address = 0xb1;      /* 0xff0 + 16 == hi: fits */
    F(0xff0)->next_frame = (struct lkl_stack_frame *)(hi + 0x10); F(0xff0)->return_address = 0xb2;
    n = lkl_stack_walk(lo + 0x100, lo, hi, visit, NULL);
    CHECK(n == 2 && g_seen[1] == 0xb2);
    CHECK(old_walk_dies(lo + 0x100));                                      /* mutant: the unbounded walk faults on the same chain */

    /* 3. the exact bug: a frame pointer one page past the window end + 10 bytes (fault addr 0xfffffe010000000a in the crash) */
    clear();
    F(0x200)->next_frame = (struct lkl_stack_frame *)(hi + 10); F(0x200)->return_address = 0xc1;
    n = lkl_stack_walk(lo + 0x200, lo, hi, visit, NULL);
    CHECK(n == 1 && g_seen[0] == 0xc1);
    CHECK(old_walk_dies(lo + 0x200));

    /* 4. a frame that starts inside but straddles the end is not dereferenced */
    clear();
    F(0x100)->next_frame = F(0xff8); F(0x100)->return_address = 0xd1;      /* 0xff8 + 16 > hi */
    n = lkl_stack_walk(lo + 0x100, lo, hi, visit, NULL);
    CHECK(n == 1 && g_seen[0] == 0xd1);

    /* 5. below the window, unaligned, descending, cycle, zero, huge garbage */
    clear(); F(0x200)->next_frame = (struct lkl_stack_frame *)(lo - 0x20); F(0x200)->return_address = 0xe1;
    CHECK(lkl_stack_walk(lo + 0x200, lo, hi, visit, NULL) == 1);
    clear(); F(0x200)->next_frame = (struct lkl_stack_frame *)(lo + 0x301); F(0x200)->return_address = 0xe2;
    CHECK(lkl_stack_walk(lo + 0x200, lo, hi, visit, NULL) == 1);           /* unaligned next: never dereferenced */
    clear(); F(0x200)->next_frame = F(0x100); F(0x200)->return_address = 0xe3;
    CHECK(lkl_stack_walk(lo + 0x200, lo, hi, visit, NULL) == 1);           /* descending chain stops */
    clear(); F(0x200)->next_frame = F(0x200); F(0x200)->return_address = 0xe4;
    CHECK(lkl_stack_walk(lo + 0x200, lo, hi, visit, NULL) == 1);           /* self loop */
    clear(); F(0x200)->next_frame = (struct lkl_stack_frame *)0xfffffe0100000000ul; F(0x200)->return_address = 0xe5;
    CHECK(lkl_stack_walk(lo + 0x200, lo, hi, visit, NULL) == 1);
    CHECK(lkl_stack_walk(0, lo, hi, visit, NULL) == 0);
    CHECK(lkl_stack_walk(lo - 16, lo, hi, visit, NULL) == 0);              /* a start frame outside the window is not read either */
    CHECK(lkl_stack_walk(hi, lo, hi, visit, NULL) == 0);
    CHECK(lkl_stack_walk(hi - 8, lo, hi, visit, NULL) == 0);               /* aligned but straddling */

    /* 6. visit() can stop the walk */
    clear();
    F(0x100)->next_frame = F(0x200); F(0x100)->return_address = 0xf1;
    F(0x200)->next_frame = F(0x300); F(0x200)->return_address = 0xf2;
    F(0x300)->next_frame = NULL;     F(0x300)->return_address = 0xf3;
    n = lkl_stack_walk(lo + 0x100, lo, hi, visit_stop2, NULL);
    CHECK(n == 1 && g_nseen == 2);

    /* 7. the window policy (lkl_stack_window): trust a registered window only when the frame is inside it; otherwise the page of the frame */
    {
        unsigned long l, h, fr = 0x7000f00ul;                          /* a frame near the end of its page */
        lkl_stack_window(fr, 0x7000000ul, 0x4000, &l, &h);           /* valid 16 KiB window containing fr */
        CHECK(l == 0x7000000ul && h == 0x7004000ul);
        lkl_stack_window(fr, 0x6000000ul, 0x4000, &l, &h);           /* stale window: fr is outside it -> page of fr */
        CHECK(l == fr && h == 0x7001000ul);
        lkl_stack_window(fr, 0, 0, &l, &h);                          /* nothing registered */
        CHECK(l == fr && h == 0x7001000ul);
        lkl_stack_window(fr, 0x7000000ul, 0, &l, &h);                /* zero size */
        CHECK(l == fr && h == 0x7001000ul);
        lkl_stack_window(fr, 0x7000000ul, 1ul << 40, &l, &h);        /* absurd size is not trusted */
        CHECK(l == fr && h == 0x7001000ul);
        lkl_stack_window(0x7000000ul, 0x7000000ul, 0x4000, &l, &h);  /* frame at the very base */
        CHECK(l == 0x7000000ul && h == 0x7004000ul);
        lkl_stack_window(0x7003ff8ul, 0x7000000ul, 0x4000, &l, &h);  /* last word of the window: inside, nothing fits (walk visits 0) */
        CHECK(h == 0x7004000ul);
        lkl_stack_window(0x7004000ul, 0x7000000ul, 0x4000, &l, &h);  /* one past the end: outside -> page of the frame */
        CHECK(l == 0x7004000ul && h == 0x7005000ul);
        /* a walk confined to the fallback page: a chain heading for the next page is cut at the boundary (the RW page here is a whole page) */
        clear();
        F(0x100)->next_frame = F(0xff0); F(0x100)->return_address = 0x91;
        F(0xff0)->next_frame = (struct lkl_stack_frame *)(hi + 16); F(0xff0)->return_address = 0x92;
        lkl_stack_window(lo + 0x100, 0, 0, &l, &h);
        n = lkl_stack_walk(lo + 0x100, l, h, visit, NULL);
        CHECK(n == 2 && h == hi);
    }

    /* 8. the no-frame-pointer scan helper (shared with stacktrace.c): confined to [lo, hi); the upstream scan ("until the address is THREAD_SIZE-aligned", here with
     * the usual 16 KiB THREAD_SIZE) runs past the end of a 4 KiB private window into the guard page and faults - proven in a forked child on the same buffer. */
    {
        static unsigned long count_sum;
        unsigned long examined;

        clear();
        for (int i = 0; i < (int)(PGSZ / 8); i++) ((unsigned long *)win)[i] = 0x1000 + i;
        count_sum = 0;
        examined = lkl_stack_scan(lo + 0x800, lo, hi, scan_visit, &count_sum);
        CHECK(examined == (hi - (lo + 0x800)) / 8);                    /* stops exactly at the window end: the guard page is never read */
        CHECK(count_sum > 0);
        CHECK(lkl_stack_scan(lo + 0x803, lo, hi, scan_visit, &count_sum) == (hi - ((lo + 0x808))) / 8);   /* an unaligned start is rounded up */
        CHECK(lkl_stack_scan(hi - 4, lo, hi, scan_visit, &count_sum) == 0);       /* less than a word left */
        CHECK(lkl_stack_scan(hi, lo, hi, scan_visit, &count_sum) == 0);
        CHECK(lkl_stack_scan(lo - 8, lo, hi, scan_visit, &count_sum) == 0);       /* a start below the window is not read */
        g_stop3 = 0;
        CHECK(lkl_stack_scan(lo + 0x100, lo, hi, scan_stop3, NULL) == 3);        /* visit() stops the scan */
        {
            pid_t p;
            int st = 0;
            unsigned long thread_size = 1ul << 14;

            /* The old scan stops at the first thread_size-aligned address, so it only crosses into the guard page when hi is NOT thread_size-aligned
             * (hi follows a random mmap base). Pick the smallest size that hi is not aligned to: no ASLR draw can make the child exit cleanly. */
            while ((hi & (thread_size - 1)) == 0)
                thread_size <<= 1;
            p = fork();
            if (p == 0) { signal(SIGSEGV, SIG_DFL); old_scan(lo + 0x800, thread_size); _exit(0); }
            waitpid(p, &st, 0);
            CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);            /* the old scan really faults on this window */
        }
    }

    printf("core_stackwalk_host: %d checks, %d failed\n", g_checks, g_failed);
    puts(g_failed ? "FAIL" : "OK");
    return g_failed ? 1 : 0;
}
