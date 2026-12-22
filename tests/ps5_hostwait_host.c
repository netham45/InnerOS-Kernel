/* Host test of core/target/ps5/ps5_hostwait.c (the blk host-call wait sampler): fake struct thread, pcb and kernel-stack memory laid out with the registry's offsets, the frame walk, the
 * bounds rejections (every pointer the sampler must NOT follow points into a PROT_NONE page: a stray dereference is a SIGSEGV, i.e. a failed test), the histogram lines, the lock-free
 * publish protocol and the sampler thread body driven through scripted pf windows. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include "ps5_fw_golden.h"
#include "ps5_hostwait.c"                       /* the file under test, statics included */

struct lkl_keep lkl_keep;
struct lkl_host_operations lkl_core_host_ops;
char __core_text_start[64] = "core_lock";
char __core_data_end[1];

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- mocks of the core ---- */
static char ring[1 << 20];
static int ring_lines, longest;
static void ring_clear(void) { ring[0] = 0; ring_lines = 0; longest = 0; }
int lkl_printf(const char *fmt, ...)
{
    char rec[1024];
    va_list ap;
    size_t l;

    va_start(ap, fmt);
    vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    l = strlen(rec);
    ring_lines++;
    CHECK(l > 0 && rec[l - 1] == '\n');
    if ((int)l - 1 > longest)
        longest = (int)l - 1;
    strncat(ring, rec, sizeof(ring) - strlen(ring) - 1);
    return 0;
}

static uint64_t now_ns_v;
static int pf_on_script[64], pf_script_n, pf_tick;
static unsigned core_enabled = LKL_PF_CORE_HOSTWAIT;
static unsigned long long mock_text_base;
uint64_t lkl_pf_now_ns(void) { return now_ns_v; }
int lkl_pf_on(uint64_t t) { int k = pf_tick - 1; (void)t; return k >= 0 && k < pf_script_n ? pf_on_script[k] : 0; }   /* the wait that just returned is tick pf_tick - 1 */
int lkl_pf_core_enabled(unsigned bit) { return (core_enabled & bit) != 0; }
int ps5_pf_priority(const char *role, unsigned priority) { (void)role; CHECK(priority == 767u); return 1; }
unsigned long long ps5_pri_text_base(void) { return mock_text_base; }
static void (*scan_hook)(int tick);
int host_wait_ne_timed(u32 *word, u32 val, u64 timeout_ns)
{
    (void)val;
    now_ns_v += timeout_ns;
    if (pf_tick >= pf_script_n) {
        *word = 1;
        return 0;
    }
    if (scan_hook)
        scan_hook(pf_tick);
    pf_tick++;
    return 2;
}
static int wakes, joins;
void lkl_host_wake(const void *w) { (void)w; wakes++; }
int lkl_host_thread_join_bounded(lkl_thread_t tid, lkl_u32 ms) { (void)tid; (void)ms; joins++; return 0; }
static void (*created_fn)(void *);
static lkl_thread_t mock_thread_create(void (*f)(void *), void *arg) { (void)arg; created_fn = f; return 77; }

/* ---- fake kernel memory ---- */
#define PAGE 4096u
#define KSTACK_PAGES 4u
#define KSTACK_BYTES (KSTACK_PAGES * 16384u)
static unsigned char *text, *kstack_mem, *heap;     /* each is followed by a PROT_NONE page */
static unsigned char *guard_text, *guard_kstack;
static struct hw_env env;
static unsigned O_STATE, O_ONCPU, O_PCB, O_KSTACK, O_KPAGES, O_INH, O_WCHAN, O_WMESG, O_BLOCKED, O_LOCKNAME, O_RBP, O_RIP;
#define TEXT_BYTES PAGE
#define RODATA_OFF 0xc00u                       /* where the fake rodata begins: wmesg strings live above the fake text end */
#define TD_BYTES 0x800u

static void *map_guarded(size_t bytes, unsigned char **guard)
{
    unsigned char *p = mmap(NULL, bytes + PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED)
        exit(3);
    if (mprotect(p + bytes, PAGE, PROT_NONE))
        exit(3);
    *guard = p + bytes;
    memset(p, 0, bytes);
    return p;
}
static void w32(unsigned char *td, unsigned off, uint32_t v) { memcpy(td + off, &v, 4); }
static void w64(unsigned char *td, unsigned off, uint64_t v) { memcpy(td + off, &v, 8); }
static uint64_t TXT(unsigned off) { return (uint64_t)(uintptr_t)text + off; }
/* every fake thread has its own pcb and frame chain inside the one fake kstack */
static uint64_t ktop(void) { return (uint64_t)(uintptr_t)kstack_mem + KSTACK_BYTES; }
static uint64_t pcb_addr(unsigned idx) { return ktop() - 0x200ull * (idx + 1u); }
static uint64_t frame_addr(unsigned idx, unsigned i) { return ktop() - 0x8000ull - 0x300ull * (idx + 1u) + 0x40ull * i; }
static unsigned char *P(uint64_t a) { return (unsigned char *)(uintptr_t)a; }

/* a thread in `state` with a pcb at the top of its stack and a frame chain: the two scheduler frames every wait has (mi_switch, sleepq_wait) and then `n` return addresses (text offsets in ret[]) */
static unsigned char *new_td(unsigned idx, uint32_t state, uint32_t inh, unsigned nframes, const unsigned *ret)
{
    unsigned char *td = heap + idx * TD_BYTES;
    uint64_t pcb = pcb_addr(idx), fp = frame_addr(idx, 0);
    unsigned i, total = nframes + 2u;

    memset(td, 0, TD_BYTES);
    w32(td, O_STATE, state);
    w32(td, O_INH, inh);
    w64(td, O_KSTACK, (uint64_t)(uintptr_t)kstack_mem);
    w32(td, O_KPAGES, KSTACK_PAGES);
    w64(td, O_PCB, pcb);
    w64(td, O_WCHAN, 0xffffffff82a4c3d0ull);
    w64(td, O_WMESG, TXT(0x100));            /* "vmwait" */
    w64(td, O_BLOCKED, 0xfffff800deadb000ull);
    w64(td, O_LOCKNAME, TXT(0x120));         /* "bfs_node_lock_long" */
    w64((unsigned char *)(uintptr_t)pcb, O_RBP, fp);
    w64((unsigned char *)(uintptr_t)pcb, O_RIP, TXT(0x40));
    for (i = 0; i < total; i++) {
        unsigned char *f = P(frame_addr(idx, i));

        w64(f, 0, i + 1 < total ? frame_addr(idx, i + 1) : 0);
        w64(f, 8, TXT(i < 2 ? 0x10u * (i + 1u) : ret[i - 2u]));
    }
    return td;
}
static uint64_t TD(unsigned char *td) { return (uint64_t)(uintptr_t)td; }

static void setup(void)
{
    text = map_guarded(TEXT_BYTES, &guard_text);
    kstack_mem = map_guarded(KSTACK_BYTES, &guard_kstack);
    {
        unsigned char *g;
        heap = map_guarded(64 * TD_BYTES, &g);
    }
    memcpy(text + 0x100, "vmwait", 7);
    memcpy(text + 0x120, "bfs_node_lock_long", 19);
    memcpy(text + TEXT_BYTES - 3, "abc", 3);           /* unterminated at the very end of the text range, followed by the guard page */
    CHECK(hw_env_bind(&env, 0x1000) == 0);
    O_STATE = env.o_state; O_ONCPU = env.o_oncpu; O_PCB = env.o_pcb; O_KSTACK = env.o_kstack; O_KPAGES = env.o_kpages; O_INH = env.o_inhib;
    O_WCHAN = env.o_wchan; O_WMESG = env.o_wmesg; O_BLOCKED = env.o_blocked; O_LOCKNAME = env.o_lockname; O_RBP = env.o_pcb_rbp; O_RIP = env.o_pcb_rip;
    /* the registry values proven from kernel_1060.bin's disassembly */
    CHECK(env.o_inhib == 0xe8 && env.o_wchan == 0xf8 && env.o_wmesg == 0x100 && env.o_blocked == 0x118 && env.o_lockname == 0x120);
    CHECK(env.o_pcb_rbp == 0x20 && env.o_pcb_rip == 0x38 && ps5_fw(PS5_FW_PS5_OFF_HOST_PCB_RSP) == 0x28);
    CHECK(env.tdi_sleeping == 2 && env.tdi_lock == 8 && env.tds_running == 4 && env.tds_inhib == 1 && env.tds_can_run == 2 && env.tds_runq == 3);
    CHECK(env.text_hi - env.text_lo == 0xcc0000 && env.kstack_unit == 16384 && env.kva_min == 0xffff800000000000ull);
    env.text_lo = (uint64_t)(uintptr_t)text;
    CHECK(env.img_hi - 0x1000 == ps5_fw(PS5_FW_PS5_CONST_KERNEL_IMAGE_BYTES) && env.img_hi - 0x1000 == 0x3c8c000 && env.img_hi > env.text_hi);      /* names are accepted up to the image end, above the text */
    env.text_hi = env.text_lo + RODATA_OFF;               /* the fake image: text [0, RODATA_OFF) and rodata [RODATA_OFF, TEXT_BYTES) in one mapping */
    env.img_hi = env.text_lo + TEXT_BYTES;
    env.core_lo = (uint64_t)(uintptr_t)__core_text_start;
    env.core_hi = env.core_lo + 10;
    env.kva_min = 0x100000;
}

static const unsigned RET4[] = { 0x210, 0x330, 0x450, 0x570 };

static void test_walk_and_states(void)
{
    struct hw_sample s;
    unsigned char *td;
    unsigned ret8[8] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80 };

    /* a sleeping thread: wmesg, wchan, four frames */
    td = new_td(0, 1, 2, 4, RET4);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_WRITE, &s) == HW_OK);
    CHECK(s.state == HW_ST_SLEEP && s.op == LKL_HW_WRITE && s.inhib == 2 && s.cpu == -1);
    CHECK(!strcmp(s.wmesg, "vmwait") && !strcmp(s.lock, "-") && s.wchan == 0xffffffff82a4c3d0ull);
    CHECK(s.nframes == 6 && s.frame[0] == TXT(0x10) && s.frame[1] == TXT(0x20) && s.frame[2] == TXT(0x210) && s.frame[3] == TXT(0x330) && s.frame[4] == TXT(0x450) && s.frame[5] == TXT(0x570));
    /* the walk stops at HW_FRAMES */
    td = new_td(1, 1, 2, 8, ret8);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == HW_FRAMES && s.frame[HW_FRAMES - 1] == TXT(0x60));
    /* it stops at a return address outside the kernel text (the pointer is never followed) */
    td = new_td(2, 1, 2, 4, RET4);
    w64(P(frame_addr(2, 1)), 8, (uint64_t)(uintptr_t)guard_text);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == 1 && s.frame[0] == TXT(0x10));
    /* it stops at a frame pointer outside the thread's kstack (here: the guard page above it) and at a non-increasing one (a loop) */
    td = new_td(3, 1, 2, 4, RET4);
    w64(P(frame_addr(3, 1)), 0, (uint64_t)(uintptr_t)guard_kstack);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == 2);
    td = new_td(4, 1, 2, 4, RET4);
    w64(P(frame_addr(4, 0)), 0, frame_addr(4, 0));
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == 1);
    /* a frame whose 16 bytes would cross the end of the stack is not read */
    td = new_td(5, 1, 2, 1, RET4);
    w64(P(pcb_addr(5)), O_RBP, ktop() - 8);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == 0);
    /* blocked on a lock: the lock name, the turnstile as wchan, no wmesg */
    td = new_td(6, 1, 8, 4, RET4);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_FSYNC, &s) == HW_OK && s.state == HW_ST_LOCK);
    CHECK(!strcmp(s.lock, "bfs_node") && !strcmp(s.wmesg, "-") && s.wchan == 0xfffff800deadb000ull);
    /* running on a CPU: no stack is read at all (its pcb is garbage and its kstack pointer is the guard page) */
    td = new_td(7, 4, 0, 4, RET4);
    w32(td, O_ONCPU, 0x300 | 5u);
    w64(td, O_KSTACK, (uint64_t)(uintptr_t)guard_kstack);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_WRITE, &s) == HW_OK && s.state == HW_ST_RUN && s.cpu == 5 && s.nframes == 0);
    w32(td, O_ONCPU, 0xff);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_WRITE, &s) == HW_OK && s.state == HW_ST_RUN && s.cpu == -1);
    /* runnable states */
    td = new_td(8, 2, 0, 2, RET4);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.state == HW_ST_CANRUN && s.nframes == 4);
    w32(td, O_STATE, 3);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.state == HW_ST_RUNQ);
    w32(td, O_STATE, 0);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.state == HW_ST_INACT);
    w32(td, O_STATE, 9);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.state == HW_ST_OTHER);
    /* inhibited with neither bit */
    td = new_td(9, 1, 1, 2, RET4);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.state == HW_ST_INHIB);
}

/* The wmesg / lock name strings are in the rodata above the text: names resolve there (up to the image end, never past it); return addresses stay text-only */
static void test_rodata_names(void)
{
    static const struct { const char *name; unsigned off; } names[] = {
        { "nsid1_wait", 0xe98 }, { "BfsClSs2", 0xd58 }, { "bfstmpbuf", 0xf4f }, { "getblk", 0xcf8 }, { "BfsGrabFbc", 0xebf }, { "a53iowcmp", 0xd73 },
    };
    struct hw_sample s;
    unsigned char *td;
    unsigned i;
    char buf[HW_NAME + 1];

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        memcpy(text + names[i].off, names[i].name, strlen(names[i].name) + 1);
        td = new_td(i, 1, 2, 4, RET4);
        w64(td, O_WMESG, TXT(names[i].off));
        CHECK(hw_read_thread(&env, TD(td), LKL_HW_WRITE, &s) == HW_OK);
        snprintf(buf, sizeof(buf), "%.*s", (int)HW_NAME, names[i].name);
        CHECK(!strcmp(s.wmesg, buf));
        td = new_td(8 + i, 1, 8, 4, RET4);
        w64(td, O_LOCKNAME, TXT(names[i].off));
        CHECK(hw_read_thread(&env, TD(td), LKL_HW_WRITE, &s) == HW_OK && !strcmp(s.lock, buf));
    }
    /* the first byte past the image is "?" and is never read (the guard page follows) */
    td = new_td(36, 1, 2, 2, RET4);
    w64(td, O_WMESG, TXT(TEXT_BYTES));
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && !strcmp(s.wmesg, "?"));
    /* a pointer below the image is "?" too */
    w64(td, O_WMESG, TXT(0) - 1);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && !strcmp(s.wmesg, "?"));
    /* a rodata address is not a return address: the walk stops at it and a saved rip there is refused */
    td = new_td(37, 1, 2, 4, RET4);
    w64(P(frame_addr(37, 1)), 8, TXT(0xe98));
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == 1);
    td = new_td(38, 1, 2, 4, RET4);
    w64(P(pcb_addr(38)), O_RIP, TXT(0xe98));
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_RIP);
    /* an image end at or below the text end never narrows the name range: hw_env_bind clamps it */
    {
        struct hw_env e2 = env;

        e2.img_hi = e2.text_hi;
        td = new_td(39, 1, 2, 2, RET4);
        w64(td, O_WMESG, TXT(0xe98));
        CHECK(hw_read_thread(&e2, TD(td), LKL_HW_READ, &s) == HW_OK && !strcmp(s.wmesg, "?"));
    }
}

static void test_bounds(void)
{
    struct hw_sample s;
    unsigned char *td;

    /* names: a pointer in neither range is "?", never read; a name at the very end of the text range stops at the range end */
    td = new_td(10, 1, 2, 2, RET4);
    w64(td, O_WMESG, (uint64_t)(uintptr_t)guard_text);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && !strcmp(s.wmesg, "?"));
    w64(td, O_WMESG, TXT(TEXT_BYTES - 3));
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && !strcmp(s.wmesg, "abc"));
    w64(td, O_WMESG, 0);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && !strcmp(s.wmesg, "-"));
    w64(td, O_WMESG, (uint64_t)(uintptr_t)__core_text_start);                 /* inside the core blob */
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && !strcmp(s.wmesg, "core_loc"));
    /* thread pointer: below the kernel range, misaligned, all-ones */
    CHECK(hw_read_thread(&env, 0x10, LKL_HW_READ, &s) == HW_REJ_TD);
    CHECK(hw_read_thread(&env, TD(td) + 4, LKL_HW_READ, &s) == HW_REJ_TD);
    CHECK(hw_read_thread(&env, ~0ull, LKL_HW_READ, &s) == HW_REJ_TD);
    /* stack bounds: zero / absurd pages, a stack pointer below the kernel range */
    td = new_td(11, 1, 2, 2, RET4);
    w32(td, O_KPAGES, 0);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_STACK);
    w32(td, O_KPAGES, 65);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_STACK);
    w32(td, O_KPAGES, KSTACK_PAGES);
    w64(td, O_KSTACK, 0x10);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_STACK);
    /* pcb outside the stack (the guard page above it; below it), straddling its end, misaligned */
    td = new_td(12, 1, 2, 2, RET4);
    w64(td, O_PCB, (uint64_t)(uintptr_t)guard_kstack);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_PCB);
    w64(td, O_PCB, (uint64_t)(uintptr_t)kstack_mem - 0x100);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_PCB);
    w64(td, O_PCB, (uint64_t)(uintptr_t)kstack_mem + KSTACK_BYTES - 0x30);        /* rbp (+0x20) fits, rip (+0x38) does not */
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_PCB);
    w64(td, O_PCB, (uint64_t)(uintptr_t)kstack_mem + KSTACK_BYTES - 0x401);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_PCB);
    /* a pcb whose saved return address is not kernel text is not a switched-out pcb */
    td = new_td(13, 1, 2, 2, RET4);
    w64(P(pcb_addr(13)), O_RIP, 0x1234);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_REJ_RIP);
    /* a saved rbp that is not in the stack yields no frames, and nothing is read through it */
    td = new_td(14, 1, 2, 2, RET4);
    w64(P(pcb_addr(14)), O_RBP, (uint64_t)(uintptr_t)guard_kstack);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == 0);
    w64(P(pcb_addr(14)), O_RBP, 0x20);
    CHECK(hw_read_thread(&env, TD(td), LKL_HW_READ, &s) == HW_OK && s.nframes == 0);
}

/* a thread flipping between two wait states while the sampler reads it: every result is a consistent sample or a RACED refusal */
static volatile int flip_stop;
static void *flipper(void *arg)
{
    unsigned char *td = arg;
    uint64_t a = 0xffffffff82a4c3d0ull, b = 0xffffffff82a4c3e0ull;
    unsigned i = 0;

    while (!flip_stop) {
        __atomic_store_n((uint64_t *)(td + O_WCHAN), (i & 1) ? a : b, __ATOMIC_RELAXED);
        __atomic_store_n((uint32_t *)(td + O_STATE), (i % 3) ? 1u : 2u, __ATOMIC_RELAXED);
        i++;
    }
    return NULL;
}
static void test_race(void)
{
    unsigned char *td = new_td(15, 1, 2, 3, RET4);
    pthread_t t;
    struct hw_sample s;
    unsigned ok = 0, raced = 0, other = 0, i;

    pthread_create(&t, NULL, flipper, td);
    for (i = 0; i < 200000; i++) {
        unsigned why = hw_read_thread(&env, TD(td), LKL_HW_READ, &s);

        if (why == HW_OK) {
            ok++;
            if (s.state == HW_ST_SLEEP)
                CHECK(s.wchan == 0xffffffff82a4c3d0ull || s.wchan == 0xffffffff82a4c3e0ull);
        } else if (why == HW_RACED)
            raced++;
        else
            other++;
    }
    flip_stop = 1;
    pthread_join(t, NULL);
    CHECK(other == 0 && ok + raced == 200000);
    printf("race stress: ok=%u raced=%u\n", ok, raced);
}

/* ---- the two records of a wait that went long ---- */
static void *pinned_owner;
static int pins, unpins;
void *lkl_host_thread_pin(void *td) { pins++; pinned_owner = td; return (void *)1; }
void lkl_host_thread_unpin(void *proc) { (void)proc; unpins++; }
static int has_line(const char *needle);
static void test_long_waits(void)
{
    unsigned char *td = new_td(25, 1, 2, 4, RET4);       /* asleep on vmwait */
    const lkl_u64 ms = PF_TSC_KHZ;
    lkl_u64 reported = 0, now;
    int slot, blk;

    memset(&lkl_hw_pub, 0, sizeof(lkl_hw_pub));
    lkl_hw_pub.on = 1;
    slot = lkl_hw_enter(LKL_HW_GPUSEND, td);
    blk = lkl_hw_enter(LKL_HW_READ, new_td(26, 1, 2, 4, RET4));
    now = lkl_hw_pub.slot[slot].tsc;
    ring_clear();
    hw_long_send(&env, now + 100 * ms, &reported);
    CHECK(ring_lines == 0);                                 /* a send this young is normal */
    hw_long_send(&env, now + 3300 * ms, &reported);
    printf("%s", ring);
    CHECK(ring_lines == 1 && has_line("ps5: gpu-send-long ms=3300 state=sleep wmesg=vmwait lock=- f0=+0x210 f1=+0x330 f2=+0x450 f3=+0x570 f4=-\n"));
    hw_long_send(&env, now + 3400 * ms, &reported);
    CHECK(ring_lines == 1);                                 /* at most one a second */
    hw_long_send(&env, now + 4400 * ms, &reported);
    CHECK(ring_lines == 2);
    lkl_hw_leave(slot);
    lkl_hw_leave(blk);                                      /* a long blk call alone is the histogram's business */
    blk = lkl_hw_enter(LKL_HW_READ, td);
    hw_long_send(&env, now + 100000 * ms, &reported);
    CHECK(ring_lines == 2);
    lkl_hw_leave(blk);

    ring_clear();
    lease_env = env;                                        /* the fake kernel's ranges instead of the bound ones */
    lease_env_state = 1;
    lkl_target_lease_wait_report(3, (lkl_u64)(unsigned long)td);
    printf("%s", ring);
    CHECK(pins == 1 && unpins == 1 && pinned_owner == (void *)td);
    CHECK(ring_lines == 1 && has_line("ps5: lease-long-wait cpu=3 owner="));
    CHECK(has_line(" state=sleep wmesg=vmwait lock=- f0=+0x210 f1=+0x330 f2=+0x450 f3=+0x570 f4=-\n"));
    memset(&lkl_hw_pub, 0, sizeof(lkl_hw_pub));
}

/* ---- histogram and lines ---- */
static void feed(unsigned char *td, unsigned n, unsigned op)
{
    struct hw_sample s;

    while (n--) {
        CHECK(hw_read_thread(&env, TD(td), op, &s) == HW_OK);
        hw_account(&env, &s);
    }
}
static int has_line(const char *needle) { return strstr(ring, needle) != NULL; }

static void test_histogram(void)
{
    static const unsigned RETB[] = { 0x210, 0x330, 0x999 };
    unsigned char *a = new_td(20, 1, 2, 4, RET4), *b = new_td(21, 1, 2, 3, RETB), *c = new_td(22, 4, 0, 0, RET4), *d = new_td(23, 1, 8, 4, RET4), *e = new_td(24, 4, 0, 0, RET4);
    char *first, *second;
    unsigned i;

    hw_window_reset();
    ring_clear();
    w32(c, O_ONCPU, 3);
    w32(e, O_ONCPU, 6);
    feed(a, 5, LKL_HW_WRITE);          /* A: sleep vmwait, frames 210 330 450 (570 beyond the key) */
    feed(b, 3, LKL_HW_WRITE);          /* B: same wait, different third frame */
    feed(c, 2, LKL_HW_WRITE);          /* on CPU 3 */
    feed(e, 1, LKL_HW_WRITE);          /* on CPU 6: its own bucket */
    feed(d, 1, LKL_HW_READ);           /* lock */
    CHECK(hw.samples == 12 && hw.state_n[HW_ST_SLEEP] == 8 && hw.state_n[HW_ST_RUN] == 3 && hw.state_n[HW_ST_LOCK] == 1);
    lkl_hw_pub.calls[LKL_HW_WRITE] = 11;
    lkl_hw_pub.calls[LKL_HW_READ] = 1;
    lkl_hw_pub.host_tsc[LKL_HW_WRITE] = (unsigned long long)PF_TSC_KHZ * 250 / 1000 * 12;  /* kHz * ms: 250 us * 12 */
    hw_emit(&env, 7, 40, 12, 250000);
    printf("%s", ring);
    first = strstr(ring, "ps5: blk hostwait op=write state=sleep wmesg=vmwait lock=- wchan=0xffffffff82a4c3d0 f0=+0x210 f1=+0x330 f2=+0x450 f3=+0x570 f4=- n=5 pct=41.6 inh=2 cpu=-1\n");
    second = strstr(ring, "ps5: blk hostwait op=write state=sleep wmesg=vmwait lock=- wchan=0xffffffff82a4c3d0 f0=+0x210 f1=+0x330 f2=+0x999 f3=- f4=- n=3 pct=25.0 inh=2 cpu=-1\n");
    CHECK(first != NULL && second != NULL && first < second);
    CHECK(has_line("op=write state=run wmesg=- lock=- wchan=- f0=- f1=- f2=- f3=- f4=- n=2 pct=16.6 inh=0 cpu=3\n"));
    CHECK(has_line("op=write state=run wmesg=- lock=- wchan=- f0=- f1=- f2=- f3=- f4=- n=1 pct=8.3 inh=0 cpu=6\n"));
    CHECK(has_line("op=read state=lock wmesg=- lock=bfs_node wchan=0xfffff800deadb000 f0=+0x210 f1=+0x330 f2=+0x450 f3=+0x570 f4=- n=1 pct=8.3 inh=8 cpu=-1\n"));
    CHECK(has_line("ps5: blk hostwait states run=3 sleep=8 lock=1 rej=0 td=0 stk=0 pcb=0 rip=0 race=0 full=0 lost=0\n"));
    CHECK(has_line("ps5: blk hostwait total win=7 ticks=40 busy=12 samples=12 cov=100.0% host_us=3000 tick_us=250 calls=r:1/w:11/f:0/g:0 us=r:0/w:3000/f:0/g:0\n"));
    CHECK(ring_lines == 7);
    CHECK(lkl_hw_pub.calls[LKL_HW_WRITE] == 0 && lkl_hw_pub.host_tsc[LKL_HW_WRITE] == 0);       /* the window's publish counters were consumed */

    /* more than HW_TOP distinct keys: exactly HW_TOP entries + states + total; the table fills without overrun */
    hw_window_reset();
    ring_clear();
    for (i = 0; i < 300; i++) {
        struct hw_sample s;
        memset(&s, 0, sizeof(s));
        s.op = LKL_HW_READ; s.state = HW_ST_SLEEP; s.nframes = HW_SKIP + 1; s.frame[HW_SKIP] = TXT(0x10 + i); s.wmesg[0] = 'w';
        hw_account(&env, &s);
    }
    CHECK(hw.samples == HW_TAB && hw.full == 300 - HW_TAB);
    lkl_hw_pub.calls[LKL_HW_READ] = 300;
    hw_emit(&env, 8, 1, 1, 1000);
    CHECK(ring_lines == (int)HW_TOP + 2);
    /* nothing went through the host and nothing was sampled: stay quiet */
    hw_window_reset();
    ring_clear();
    hw_emit(&env, 9, 5, 0, 1000);
    CHECK(ring_lines == 0);
    /* worst-case line lengths: 8 character names, the widest wchan, the largest text offsets and counters */
    hw_window_reset();
    ring_clear();
    {
        struct hw_sample s;
        memset(&s, 0, sizeof(s));
        s.op = LKL_HW_FSYNC; s.state = HW_ST_CANRUN; s.inhib = 0xffu; s.cpu = -1; s.wchan = 0xffffffffffffffffull; s.nframes = 3;
        memcpy(s.wmesg, "wwwwwwww", 8); memcpy(s.lock, "llllllll", 8);
        s.nframes = HW_SKIP + 3; s.frame[HW_SKIP] = TXT(0xcbfff0); s.frame[HW_SKIP + 1] = TXT(0xcbfff8); s.frame[HW_SKIP + 2] = TXT(0xcbffff);
        s.nframes = HW_SKIP + 5; s.frame[HW_SKIP + 3] = TXT(0xcbfff0); s.frame[HW_SKIP + 4] = TXT(0xcbfff8);
        for (i = 0; i < 100; i++)
            hw_account(&env, &s);
        for (i = 0; i < HW_TAB; i++)
            if (hw.e[i].used)
                hw.e[i].n = 999999u;                    /* a window holds at most ticks x LKL_HW_SLOTS samples: six digits is generous */
        hw.samples = 999999u;
        lkl_hw_pub.calls[LKL_HW_READ] = lkl_hw_pub.calls[LKL_HW_WRITE] = lkl_hw_pub.calls[LKL_HW_FSYNC] = 999999u;      /* a 125 ms window: far fewer calls than that */
        lkl_hw_pub.host_tsc[LKL_HW_FSYNC] = 100000ull * PF_TSC_KHZ;
        lkl_hw_pub.lost = 1ull << 40;
        hw_emit(&env, 4294967295u, 4294967295u, 4294967295u, 125000000ull);
    }
    printf("%s", ring);
    CHECK(longest <= 198);
    CHECK(has_line("wmesg=wwwwwwww lock=llllllll wchan=0xffffffffffffffff f0=+0xcbfff0 f1=+0xcbfff8 f2=+0xcbffff f3=+0xcbfff0 f4=+0xcbfff8"));
    printf("longest ring line: %d bytes (record buffer 200)\n", longest);
    hw_window_reset();
}

/* ---- the lock-free publish protocol ---- */
struct pub_arg { unsigned char *ta, *tb; volatile int stop; unsigned long iters; };
static void *publisher(void *p)
{
    struct pub_arg *a = p;

    while (!a->stop) {
        int s = lkl_hw_enter(LKL_HW_READ, a->ta);
        lkl_hw_leave(s);
        s = lkl_hw_enter(LKL_HW_WRITE, a->tb);
        lkl_hw_leave(s);
        a->iters++;
    }
    return NULL;
}

static void test_publish(void)
{
    struct pub_arg arg = { 0 };
    unsigned char *ta = new_td(30, 1, 2, 3, RET4), *tb = new_td(31, 1, 8, 3, RET4);
    int slots[LKL_HW_SLOTS + 1], i, n;
    pthread_t t;
    unsigned seen_a = 0, seen_b = 0;

    memset(&lkl_hw_pub, 0, sizeof(lkl_hw_pub));
    hw_window_reset();
    CHECK(lkl_hw_enter(LKL_HW_READ, ta) == -1);                  /* the sampler is off: nothing is claimed */
    CHECK(lkl_hw_pub.slot[0].claim == 0 && lkl_hw_pub.calls[LKL_HW_READ] == 0);
    lkl_hw_pub.on = 1;
    CHECK(hw_scan(&env) == 0);
    n = lkl_hw_enter(LKL_HW_WRITE, ta);
    CHECK(n >= 0 && (lkl_hw_pub.slot[n].seq & 1) && lkl_hw_pub.slot[n].claim == 1 && lkl_hw_pub.slot[n].td == TD(ta) && lkl_hw_pub.slot[n].op == LKL_HW_WRITE);
    CHECK(hw_scan(&env) == 1 && hw.samples == 1 && hw.state_n[HW_ST_SLEEP] == 1);
    lkl_hw_leave(n);
    CHECK(!(lkl_hw_pub.slot[n].seq & 1) && lkl_hw_pub.slot[n].claim == 0 && lkl_hw_pub.host_tsc[LKL_HW_WRITE] != 0 && lkl_hw_pub.calls[LKL_HW_WRITE] == 1);
    CHECK(hw_scan(&env) == 0 && hw.samples == 1);                /* left: not sampled any more */
    /* every slot taken: the 33rd entry is refused and counted, never blocks or corrupts */
    for (i = 0; i < (int)LKL_HW_SLOTS; i++) {
        slots[i] = lkl_hw_enter(LKL_HW_READ, ta);
        CHECK(slots[i] >= 0);
    }
    slots[LKL_HW_SLOTS] = lkl_hw_enter(LKL_HW_READ, tb);
    CHECK(slots[LKL_HW_SLOTS] == -1 && lkl_hw_pub.lost == 1);
    CHECK(hw_scan(&env) == LKL_HW_SLOTS);
    for (i = 0; i < (int)LKL_HW_SLOTS; i++)
        lkl_hw_leave(slots[i]);
    lkl_hw_leave(-1);                                            /* leave of a refused entry is a no-op */
    CHECK(hw_scan(&env) == 0);
    /* a slot with a bad thread pointer is counted as a rejection, not read */
    n = lkl_hw_enter(LKL_HW_READ, (void *)0x10);
    CHECK(hw_scan(&env) == 1 && hw.rej[HW_REJ_TD] == 1);
    lkl_hw_leave(n);
    /* concurrent publisher vs scanner: every sample belongs to exactly one of the two published (td, op) pairs */
    hw_window_reset();
    arg.ta = ta; arg.tb = tb;
    pthread_create(&t, NULL, publisher, &arg);
    for (i = 0; i < 300000; i++) {
        struct hw_ent *e;
        unsigned j;

        hw_scan(&env);
        for (j = 0; j < HW_TAB; j++) {
            e = &hw.e[j];
            if (!e->used)
                continue;
            if (e->op == LKL_HW_READ) {
                CHECK(e->state == HW_ST_SLEEP);
                seen_a += e->n;
            } else {
                CHECK(e->op == LKL_HW_WRITE && e->state == HW_ST_LOCK);
                seen_b += e->n;
            }
        }
        hw_window_reset();
    }
    arg.stop = 1;
    pthread_join(t, NULL);
    printf("publish stress: %lu publications, scanner saw read=%u write=%u\n", arg.iters, seen_a, seen_b);
    memset(&lkl_hw_pub, 0, sizeof(lkl_hw_pub));
}

/* ---- the sampler thread body through scripted pf windows ---- */
static unsigned char *hook_td;
static int hook_slot = -1;
static void window_hook(int tick)
{
    /* ticks 2..5 are in the window; a worker is inside a host call for ticks 3..5 */
    if (tick == 3)
        hook_slot = lkl_hw_enter(LKL_HW_READ, hook_td);
    if (tick == 6 && hook_slot >= 0) {
        lkl_hw_leave(hook_slot);
        hook_slot = -1;
    }
}

static void test_thread(void)
{
    unsigned char *td = new_td(40, 1, 2, 4, RET4);
    static const int script[] = { 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, 0 };

    hook_td = td;
    memset(&lkl_hw_pub, 0, sizeof(lkl_hw_pub));
    lkl_hw_pub.on = 1;
    memcpy(pf_on_script, script, sizeof(script));
    pf_script_n = (int)(sizeof(script) / sizeof(script[0]));
    pf_tick = 0;
    scan_hook = window_hook;
    hwt.stop = 0;
    hwt.windows = 0;
    hwt.env = env;
    now_ns_v = 5000000000ull;
    hw_window_reset();
    ring_clear();
    hw_thread(NULL);
    printf("%s", ring);
    /* window 1 is ticks 2..5 (4 ticks): the worker entered at tick 3, so 3 sampled ticks of it; window 2 saw no host call at all: quiet */
    CHECK(hwt.windows == 2);
    CHECK(has_line("ps5: blk hostwait op=read state=sleep wmesg=vmwait lock=- wchan=0xffffffff82a4c3d0 f0=+0x210 f1=+0x330 f2=+0x450 f3=+0x570 f4=- n=3 pct=100.0 inh=2 cpu=-1\n"));
    CHECK(has_line("total win=1 ticks=4 busy=3 samples=3 cov="));
    CHECK(!has_line("total win=2"));
    CHECK(ring_lines == 3);
    scan_hook = NULL;
    pf_script_n = 0;
    memset(&lkl_hw_pub, 0, sizeof(lkl_hw_pub));
}

static void test_start_stop(void)
{
    memset(&lkl_hw_pub, 0, sizeof(lkl_hw_pub));
    hwt.tid = 0;
    lkl_core_host_ops.thread_create = mock_thread_create;
    ring_clear();
    core_enabled = 0;
    mock_text_base = 0x4000;
    CHECK(lkl_target_hostwait_start() == 0 && hwt.tid == 0 && lkl_hw_pub.on == 0);       /* pf= without core_hostwait: off */
    core_enabled = LKL_PF_CORE_HOSTWAIT;
    mock_text_base = 0;
    CHECK(lkl_target_hostwait_start() == 0 && hwt.tid == 0 && lkl_hw_pub.on == 0 && has_line("unavailable"));   /* the kernel text base was never bound */
    mock_text_base = 0xffffffff9bc50000ull;
    ring_clear();
    CHECK(lkl_target_hostwait_start() == 0 && hwt.tid == 77 && lkl_hw_pub.on == 1 && created_fn == hw_thread);
    CHECK(hwt.env.text_lo == mock_text_base && hwt.env.text_hi == mock_text_base + 0xcc0000ull && hwt.env.kva_min == 0xffff800000000000ull);
    CHECK(has_line("ps5: blk hostwait on tick_us=250 top=12 frames=8 skip=2\n"));
    CHECK(lkl_target_hostwait_start() == 0 && ring_lines == 1);                          /* idempotent */
    CHECK(lkl_target_hostwait_stop() == 0 && lkl_hw_pub.on == 0 && hwt.tid == 0 && hwt.stop == 1 && wakes == 1 && joins == 1);
    CHECK(lkl_target_hostwait_stop() == 0 && joins == 1);                                /* idempotent */
}

int main(void)
{
    if (ps5_fw_bind_golden() != 0) {
        printf("no golden firmware table (PS5_FW_GOLDEN_TABLE)\n");
        return 2;
    }
    lkl_keep.state = LKL_STATE_RUNNING;
    setup();
    test_walk_and_states();
    test_bounds();
    test_rodata_names();
    test_race();
    test_histogram();
    test_long_waits();
    test_publish();
    test_thread();
    test_start_stop();
    printf("ps5_hostwait_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
