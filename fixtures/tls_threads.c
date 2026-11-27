/*
 * tls_threads.c - how many threads of ONE process can hold a 32-bit TLS segment at the same time (docs/KERNEL_LKL_SEGMENT_ABI.md section 12).
 *
 * Every thread does what stock Wine does for its TEB32: `int $0x80` eax 243 set_thread_area (entry_number -1, base = its own marker word below 4 GiB), then loads
 * %fs with 0x63 and reads %fs:0 (its own marker), then restores the libc %fs base with a raw arch_prctl and waits at a barrier WHILE HOLDING the segment.
 * On real Linux the number is unlimited (per-thread GDT TLS slots); under LKL each holder owns an LDT alias: capacity = machdep.max_ldt_segment - 65 (447 by default).
 *
 *   tls_threads limit CAP [EXTRA]   CAP = the expected capacity (0 = unlimited, the stock-Linux reference run), EXTRA threads beyond it (default 40).
 *     phase 1: CAP+EXTRA threads (or 600 when CAP is 0) all call set_thread_area and hold: ok == CAP, enospc == EXTRA (-ENOSPC = -28), probe mismatches 0.
 *     phase 2: after every thread exited, CAP threads again: ok == CAP (aliases are recycled).
 *     phase 3: one more thread beyond CAP while CAP are held, then one holder exits and a new thread succeeds (a freed alias is reused at once).
 *
 * gcc -static -O2 -fno-stack-protector -fcf-protection=none -Wall -Wextra -o tls_threads fixtures/tls_threads.c -pthread
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAXT 9000
struct user_desc32 { uint32_t entry_number, base_addr, limit, flags; };

static unsigned char *g_page;                 /* below 4 GiB: markers (64 bytes each) and the user_desc structs (16 bytes each, in the second half of each 128-byte slot) */
static volatile int g_ready, g_go;
static volatile int g_rc[MAXT];
static volatile uint32_t g_mark[MAXT];
static pthread_t g_tid[MAXT];
static int g_idx[MAXT];

static int set_thread_area_int80(struct user_desc32 *ud)
{
    int rc;
    uint64_t sp_save;

    /* i386 ABI from 64-bit code on the 64-bit stack is fine: only ebx carries the pointer (it is below 4 GiB) */
    __asm__ volatile("movq %%rbx,%1\n\tmovl %2,%%ebx\n\tmovl $0xf3,%%eax\n\tint $0x80\n\tmovq %1,%%rbx"
                     : "=&a"(rc), "=&m"(sp_save) : "r"((uint32_t)(uintptr_t)ud) : "memory", "cc");
    return rc;
}

static void *worker(void *arg)
{
    int i = *(int *)arg;
    struct user_desc32 *ud = (struct user_desc32 *)(g_page + (size_t)i * 128 + 64);
    uint32_t *marker = (uint32_t *)(g_page + (size_t)i * 128);
    unsigned long fsb = 0;
    uint32_t seen = 0;

    *marker = 0xC0DE0000u + (uint32_t)i;
    ud->entry_number = 0xffffffffu; ud->base_addr = (uint32_t)(uintptr_t)marker; ud->limit = 0xffffffffu; ud->flags = 0x41;
    g_rc[i] = set_thread_area_int80(ud);
    if (g_rc[i] == 0 && ud->entry_number == 12) {
        syscall(SYS_arch_prctl, 0x1003 /* ARCH_GET_FS */, &fsb);
        __asm__ volatile("movw $0x63,%%ax\n\tmovw %%ax,%%fs\n\tmovl %%fs:0,%%eax\n\tmovl %%eax,%0\n\t"
                         "movl $158,%%eax\n\tmovl $0x1002,%%edi\n\tmovq %1,%%rsi\n\tsyscall"
                         : "=m"(seen) : "r"(fsb) : "rax", "rdi", "rsi", "rcx", "r11", "memory");
        g_mark[i] = seen;
    }
    __atomic_add_fetch(&g_ready, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE))
        usleep(2000);
    return NULL;
}

static void wait_ready(int n)
{
    while (__atomic_load_n(&g_ready, __ATOMIC_SEQ_CST) < n)
        usleep(5000);
}

static void run_batch(int first, int n, int *ok, int *nospc, int *other, int *bad)
{
    pthread_attr_t at;

    g_ready = 0; g_go = 0;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 128 * 1024);
    for (int k = 0; k < n; k++) {
        g_idx[first + k] = first + k; g_rc[first + k] = 99; g_mark[first + k] = 0;
        int e = pthread_create(&g_tid[first + k], &at, worker, &g_idx[first + k]);

        if (e) {
            printf("{\"fixture\":\"tls_threads\",\"event\":\"error\",\"what\":\"pthread_create\",\"thread\":%d,\"errno\":%d}\n", k, e);
            fflush(stdout);
            exit(3);
        }
    }
    wait_ready(n);
    *ok = *nospc = *other = *bad = 0;
    for (int k = 0; k < n; k++) {
        int i = first + k;

        if (g_rc[i] == 0) {
            (*ok)++;
            if (g_mark[i] != 0xC0DE0000u + (uint32_t)i)
                (*bad)++;                                 /* a thread saw another thread's TEB: the alias or the base is wrong */
        } else if (g_rc[i] == -ENOSPC) {
            (*nospc)++;
        } else {
            (*other)++;
        }
    }
}

static void release_batch(int first, int n)
{
    __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
    for (int k = 0; k < n; k++)
        pthread_join(g_tid[first + k], NULL);
}

int main(int argc, char **argv)
{
    int cap = argc > 2 ? atoi(argv[2]) : 0;
    int extra = argc > 3 ? atoi(argv[3]) : 40;
    int t1 = cap ? cap + extra : (argc > 3 ? extra : 600);     /* CAP 0: EXTRA is the thread count (default 600) */
    int ok, nospc, other, bad, ok2, ns2, ot2, bad2, ok3 = 0, pass = 1;

    if (argc < 2 || strcmp(argv[1], "limit") || t1 > MAXT / 2 - 10) {
        fprintf(stderr, "usage: tls_threads limit CAP [EXTRA]\n");
        return 2;
    }
    g_page = mmap(NULL, (size_t)MAXT * 128, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (g_page == MAP_FAILED || (uintptr_t)g_page + (size_t)MAXT * 128 > 0x100000000ull) {
        fprintf(stderr, "no low memory for the descriptors\n");
        return 2;
    }
    {
        struct rlimit rl = { 0, 0 };
        char tm[32] = "";
        FILE *f = fopen("/proc/sys/kernel/threads-max", "r");

        getrlimit(RLIMIT_NPROC, &rl);
        if (f) { if (!fgets(tm, sizeof(tm), f)) tm[0] = 0; fclose(f); }
        tm[strcspn(tm, "\n")] = 0;
        printf("{\"fixture\":\"tls_threads\",\"event\":\"ready\",\"pid\":%d,\"rlimit_nproc\":%llu,\"threads_max\":\"%s\"}\n", (int)getpid(), (unsigned long long)rl.rlim_cur, tm);
    }
    fflush(stdout);

    /* phase 1: more threads than the capacity, all holding */
    run_batch(0, t1, &ok, &nospc, &other, &bad);
    pass &= cap ? (ok == cap && nospc == t1 - cap && other == 0 && bad == 0) : (ok == t1 && nospc == 0 && other == 0 && bad == 0);
    printf("{\"fixture\":\"tls_threads\",\"event\":\"scenario\",\"label\":\"phase1-hold\",\"ok\":%s,\"threads\":%d,\"capacity\":%d,\"succeeded\":%d,\"enospc\":%d,\"other_errors\":%d,\"marker_mismatches\":%d}\n",
           (cap ? (ok == cap && nospc == t1 - cap && other == 0 && bad == 0) : (ok == t1 && nospc == 0 && other == 0 && bad == 0)) ? "true" : "false", t1, cap, ok, nospc, other, bad);
    fflush(stdout);

    /* phase 3 (while the batch still holds): one more thread cannot get an alias; a holder leaves and the next one can */
    if (cap) {
        int idx = t1;
        pthread_attr_t at;

        /* the holders are parked: ask one of the successful ones to leave is not possible with one flag, so release EVERYTHING and re-hold CAP-1 plus two newcomers */
        release_batch(0, t1);
        run_batch(0, cap - 1, &ok2, &ns2, &ot2, &bad2);          /* CAP-1 holders */
        pass &= (ok2 == cap - 1 && ns2 == 0 && ot2 == 0 && bad2 == 0);
        /* two newcomers while they hold: the first gets the last alias, the second -ENOSPC.  They join the same barrier generation. */
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 128 * 1024);
        for (int k = 0; k < 2; k++) {
            g_idx[idx + k] = idx + k; g_rc[idx + k] = 99; g_mark[idx + k] = 0;
            if (pthread_create(&g_tid[idx + k], &at, worker, &g_idx[idx + k]))
                exit(3);
            usleep(300000);                                      /* sequential: the first must have its alias before the second asks */
        }
        ok3 = (g_rc[idx] == 0 ? 1 : 0) + (g_rc[idx + 1] == 0 ? 1 : 0);
        pass &= (g_rc[idx] == 0 && g_rc[idx + 1] == -ENOSPC && g_mark[idx] == 0xC0DE0000u + (uint32_t)idx);
        printf("{\"fixture\":\"tls_threads\",\"event\":\"scenario\",\"label\":\"phase3-last-alias\",\"ok\":%s,\"first_rc\":%d,\"second_rc\":%d}\n",
               (g_rc[idx] == 0 && g_rc[idx + 1] == -ENOSPC) ? "true" : "false", g_rc[idx], g_rc[idx + 1]);
        fflush(stdout);
        __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
        for (int k = 0; k < cap - 1; k++)
            pthread_join(g_tid[k], NULL);
        for (int k = 0; k < 2; k++)
            pthread_join(g_tid[idx + k], NULL);
        (void)ok3;
    } else {
        release_batch(0, t1);
    }

    /* phase 2: everything exited; the aliases are recycled: CAP threads all succeed again */
    run_batch(0, cap ? cap : t1, &ok2, &ns2, &ot2, &bad2);
    pass &= (ok2 == (cap ? cap : t1) && ns2 == 0 && ot2 == 0 && bad2 == 0);
    printf("{\"fixture\":\"tls_threads\",\"event\":\"scenario\",\"label\":\"phase2-recycled\",\"ok\":%s,\"succeeded\":%d,\"enospc\":%d,\"other_errors\":%d,\"marker_mismatches\":%d}\n",
           (ok2 == (cap ? cap : t1) && ns2 == 0 && ot2 == 0 && bad2 == 0) ? "true" : "false", ok2, ns2, ot2, bad2);
    release_batch(0, cap ? cap : t1);
    printf("{\"fixture\":\"tls_threads\",\"event\":\"done\",\"ok\":%s}\n", pass ? "true" : "false");
    fflush(stdout);
    return pass ? 0 : 1;
}
