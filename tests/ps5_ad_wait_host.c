/*
 * ps5_ad_wait_host.c - host test of core/target/ps5/ps5_ad_wait.c against a scripted model of the Sony 10.60 kern_wait6 (0xbd90b0) and vm_map_remove (0x31d7f0).
 * The model enforces what the disassembly proves (docs/ps5_ad/wait.md) and counts a violation for every request that leaves it:
 *   kern_wait6   td == curthread; pid stored at td+0x408 (64 bit); EINVAL for option bits outside 0x3f or without an event bit; ECHILD (10) when no child matches;
 *                P_PID matches proc+0xbc, P_ALL skips procdesc children; WNOHANG with a live child answers 0 with td+0x408 = 0; WNOWAIT leaves the zombie; wrusage
 *                and the unproven events (WUNTRACED/WCONTINUED/WTRAPPED) and idtypes never reach it; id 0 with P_PID (own process group) never reaches it.
 *   vm_map_remove  both bounds 16 KiB aligned, start < end, map non-NULL.
 * The core's own reaper loop (core/proc/proc_core.c reap_main, the two kern_wait6 calls and the td_retval read) is replayed through the installed import table.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_ad_wait.h"
#include "ps5_fw.h"
#include "ps5_fw_golden.h"
#define PS5_P_PID ((int)ps5_fw(PS5_FW_PS5_CONST_P_PID))
#define PS5_P_ALL ((int)ps5_fw(PS5_FW_PS5_CONST_P_ALL))
#define PS5_WEXITED ps5_fw(PS5_FW_PS5_CONST_WEXITED)
#define PS5_WNOHANG ps5_fw(PS5_FW_PS5_CONST_WNOHANG)
#define PS5_WNOWAIT ps5_fw(PS5_FW_PS5_CONST_WNOWAIT)
#define PS5_ECHILD ((int)ps5_fw(PS5_FW_PS5_CONST_ECHILD))
#define PS5_KERN_INVALID_ARGUMENT ((int)ps5_fw(PS5_FW_PS5_CONST_KERN_INVALID_ARGUMENT))
#include "lkl_keep.h"

static char ring_last[256];
static int ring_lines;
int lkl_printf(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(ring_last, sizeof(ring_last), fmt, ap);
    va_end(ap);
    ring_lines++;
    return 0;
}
void *ps5_host_curthread;

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---------------------------------------------------------------- model: kern_wait6 */
#define TD_PROC 0x8
#define TD_RETVAL 0x408
#define NKIDS 8
struct mchild { int used, pid, procdesc, zombie, status; };
static struct mchild kids[NKIDS];
static unsigned char td_main[0x600] __attribute__((aligned(16)));
static unsigned char td_other[0x600] __attribute__((aligned(16)));
static int w_entered, w_violations, w_sleeps, w_reaped;
static int sleep_errno;                 /* nonzero: a would-be sleep ends with this errno; zero: the first live child matching the request exits and the scan repeats */
static long long NORETVAL = 0x5a5a5a5a5a5a5a5all;

static long long *retval(void *td) { return (long long *)((char *)td + TD_RETVAL); }

static int kid_matches(const struct mchild *k, int idtype, long long id)
{
    if (!k->used)
        return 0;
    if (idtype == PS5_P_PID)
        return k->pid == (int)id;
    return k->procdesc == 0;            /* P_ALL: the jump-table entry 7 compares proc+0x3c0 with 0 (0xbd9d57) */
}

static int m_wait6(void *td, int idtype, long long id, int *status, int options, void *wrusage, void *siginfo)
{
    int i, nfound;

    w_entered++;
    if (td != ps5_host_curthread)
        w_violations++;
    if (wrusage != NULL)
        w_violations++;
    if (idtype != PS5_P_PID && idtype != PS5_P_ALL)
        w_violations++;
    if (idtype == PS5_P_PID && (id <= 0 || id > 0x7fffffffll))
        w_violations++;
    if ((options & ~0x3f) != 0 || (options & 0x36) == 0) {         /* 0xbd916b-0xbd917e: Sony's own EINVAL; nothing may reach it */
        w_violations++;
        return 22;
    }
    if ((options & 0x26) != 0 || (options & PS5_WEXITED) == 0)      /* WUNTRACED | WTRAPPED | WCONTINUED, or no WEXITED: paths not proven */
        w_violations++;
    for (;;) {
        nfound = 0;
        for (i = 0; i < NKIDS; i++) {
            if (!kid_matches(&kids[i], idtype, id))
                continue;
            nfound++;
            if (kids[i].zombie && (options & PS5_WEXITED)) {
                if (status != NULL)
                    *status = kids[i].status;
                if (siginfo != NULL) {
                    unsigned char *si = siginfo;

                    memset(si, 0, 0x50);
                    *(long long *)si = 20;                              /* SIGCHLD */
                    *(int *)(si + 8) = 1;                               /* CLD_EXITED */
                    *(int *)(si + 0xc) = kids[i].pid;
                    *(int *)(si + 0x10) = 0;
                    *(int *)(si + 0x14) = (kids[i].status >> 8) & 0xff;
                }
                *retval(td) = kids[i].pid;
                if (!(options & PS5_WNOWAIT)) {
                    kids[i].used = 0;
                    w_reaped++;
                }
                return 0;
            }
        }
        if (nfound == 0)
            return PS5_ECHILD;
        if (options & PS5_WNOHANG) {
            *retval(td) = 0;
            return 0;
        }
        w_sleeps++;
        if (sleep_errno != 0)
            return sleep_errno;
        for (i = 0; i < NKIDS; i++)
            if (kid_matches(&kids[i], idtype, id) && !kids[i].zombie) {
                kids[i].zombie = 1;
                break;
            }
    }
}

/* ---------------------------------------------------------------- model: vm_map_remove */
struct ment { unsigned long long start, end; int live; };
static struct ment ents[8];
static unsigned char model_map[0x400] __attribute__((aligned(16)));
static int v_entered, v_violations, v_ret;
static unsigned long long v_last_start, v_last_end;

static int m_vm_map_remove(void *map, ps5_u64 start, ps5_u64 end)
{
    int i, n = 0;

    v_entered++;
    v_last_start = start;
    v_last_end = end;
    if (map != model_map)
        v_violations++;
    if ((start | end) & 0x3fff)
        v_violations++;                 /* the deletion engine's pmap range call overruns on an unaligned end */
    if (start >= end)
        v_violations++;
    for (i = 0; i < 8; i++) {
        struct ment *e = &ents[i];

        if (!e->live || e->end <= start || e->start >= end)
            continue;
        if (e->start < start && e->end > end) {                         /* middle clip: the entry splits in two */
            for (n = 0; n < 8 && ents[n].live; n++)
                ;
            if (n < 8) {
                ents[n].live = 1;
                ents[n].start = end;
                ents[n].end = e->end;
            }
            e->end = start;
        } else if (e->start < start) {
            e->end = start;
        } else if (e->end > end) {
            e->start = end;
        } else {
            e->live = 0;
        }
    }
    return v_ret;
}

static int ent_count(void)
{
    int i, n = 0;

    for (i = 0; i < 8; i++)
        n += ents[i].live;
    return n;
}

/* ---------------------------------------------------------------- helpers */
static void model_reset(void)
{
    struct ps5_ad_wait_raw r = { m_wait6, m_vm_map_remove };

    memset(kids, 0, sizeof(kids));
    memset(ents, 0, sizeof(ents));
    memset(td_main, 0, sizeof(td_main));
    memset(td_other, 0, sizeof(td_other));
    w_entered = w_violations = w_sleeps = w_reaped = 0;
    v_entered = v_violations = v_ret = 0;
    sleep_errno = 0;
    ps5_host_curthread = td_main;
    *retval(td_main) = NORETVAL;
    ps5_ad_wait_bind_raw(&r);
}

static void add_kid(int slot, int pid, int zombie, int status, int procdesc)
{
    kids[slot].used = 1;
    kids[slot].pid = pid;
    kids[slot].zombie = zombie;
    kids[slot].status = status;
    kids[slot].procdesc = procdesc;
}

static int live_kids(void)
{
    int i, n = 0;

    for (i = 0; i < NKIDS; i++)
        n += kids[i].used;
    return n;
}

#define WAIT(td, it, id, st, opt, wr, si) ps5_ki_kern_wait6((td), (it), (id), (st), (opt), (wr), (si))
#define POLL (PS5_WEXITED | PS5_WNOWAIT)

/* ---------------------------------------------------------------- tests */
static void test_install_bind(void)
{
    struct lkl_kimports imp;
    struct ps5_bases b;
    const struct ps5_ad_wait_raw *r;

    memset(&imp, 0, sizeof(imp));
    ps5_ad_wait_install(&imp);
    CHECK(imp.kern_wait6 == (void *)ps5_ki_kern_wait6);
    CHECK(imp.vm_map_remove == (void *)ps5_ki_vm_map_remove);
    CHECK(imp.kern_wait6 != NULL && imp.vm_map_remove != NULL);
    memset(&b, 0, sizeof(b));
    b.text = 0x1000000000ull;
    b.data = b.text;
    ps5_ad_wait_bind(&b);
    r = ps5_ad_wait_raw_get();
    CHECK((unsigned long long)r->kern_wait6 == ps5_fw_text(PS5_FW_KIMPORTS_KERN_WAIT6, &b));
    CHECK((unsigned long long)r->vm_map_remove == ps5_fw_text(PS5_FW_KIMPORTS_VM_MAP_REMOVE, &b));
    CHECK(ps5_fw(PS5_FW_KIMPORTS_KERN_WAIT6) == 0xbd90b0ull &&
          ps5_fw(PS5_FW_KIMPORTS_VM_MAP_REMOVE) == 0x31d7f0ull);
}

static void test_wait_basic(void)
{
    int status = 0x1234, rc;
    struct ps5_ad_wait_stats st;
    unsigned char si[0x50 + 16];

    model_reset();
    /* no child at all: ECHILD (the core's dead-mode reconcile relies on exactly 10), status and td_retval untouched */
    rc = WAIT(td_main, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == PS5_ECHILD && status == 0x1234 && *retval(td_main) == NORETVAL);
    rc = WAIT(td_main, PS5_P_PID, 4242, &status, PS5_WEXITED, NULL, NULL);
    CHECK(rc == PS5_ECHILD && status == 0x1234 && *retval(td_main) == NORETVAL);

    /* a zombie: WNOWAIT looks, then P_PID frees it */
    add_kid(0, 4242, 1, 0x0700, 0);
    add_kid(1, 4243, 0, 0, 0);
    rc = WAIT(td_main, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == 0 && status == 0x0700 && *retval(td_main) == 4242 && live_kids() == 2);
    *retval(td_main) = NORETVAL;
    rc = WAIT(td_main, PS5_P_PID, 4242, &status, PS5_WEXITED, NULL, NULL);
    CHECK(rc == 0 && *retval(td_main) == 4242 && live_kids() == 1 && w_reaped == 1);
    rc = WAIT(td_main, PS5_P_PID, 4242, &status, PS5_WEXITED, NULL, NULL);
    CHECK(rc == PS5_ECHILD);

    /* WNOHANG with a live child: success, nobody reaped, td_retval = 0 */
    *retval(td_main) = NORETVAL;
    rc = WAIT(td_main, PS5_P_ALL, 0, NULL, PS5_WEXITED | PS5_WNOHANG, NULL, NULL);
    CHECK(rc == 0 && *retval(td_main) == 0 && live_kids() == 1);
    rc = WAIT(td_main, PS5_P_PID, 4243, NULL, PS5_WEXITED | PS5_WNOHANG | PS5_WNOWAIT, NULL, NULL);
    CHECK(rc == 0 && *retval(td_main) == 0);

    /* an interrupted sleep passes the errno through, EINTR (4) and ERESTART (-1), and the child stays */
    sleep_errno = 4;
    rc = WAIT(td_main, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == 4 && live_kids() == 1 && w_sleeps == 1);
    sleep_errno = -1;
    rc = WAIT(td_main, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == -1 && live_kids() == 1 && w_sleeps == 2);
    /* the sleep ends with the child's exit */
    sleep_errno = 0;
    kids[1].status = 0x0300;
    rc = WAIT(td_main, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == 0 && status == 0x0300 && *retval(td_main) == 4243 && kids[1].zombie && w_sleeps == 3);

    /* siginfo: a kernel buffer of 0x50 bytes is filled, nothing beyond it */
    memset(si, 0xee, sizeof(si));
    rc = WAIT(td_main, PS5_P_PID, 4243, NULL, PS5_WEXITED, NULL, si);
    CHECK(rc == 0 && *(long long *)si == 20 && *(int *)(si + 0xc) == 4243 && *(int *)(si + 0x14) == 3 && si[0x50] == 0xee && si[0x5f] == 0xee);

    /* P_ALL ignores the id, P_ALL skips a procdesc child, P_PID does not */
    model_reset();
    add_kid(0, 77, 1, 0x0100, 1);
    rc = WAIT(td_main, PS5_P_ALL, 0x123456789ll, &status, POLL, NULL, NULL);
    CHECK(rc == PS5_ECHILD);
    rc = WAIT(td_main, PS5_P_PID, 77, &status, PS5_WEXITED, NULL, NULL);
    CHECK(rc == 0 && *retval(td_main) == 77 && live_kids() == 0);
    CHECK(w_violations == 0);
    ps5_ad_wait_stats(&st);
    CHECK(st.wait6_calls >= 10 && st.wait6_refused == 0);          /* only valid requests so far: the counters are cumulative over the process */
}

static void test_wait_refusals(void)
{
    int status = 0x1234, rc, calls;
    struct ps5_ad_wait_stats a, b;
    unsigned char wr[0x120];
    const int bad_opts[] = { 0, PS5_WNOHANG, PS5_WNOWAIT, PS5_WNOHANG | PS5_WNOWAIT, 0x2, 0x4, 0x20, PS5_WEXITED | 0x2, PS5_WEXITED | 0x4, PS5_WEXITED | 0x20,
                                    PS5_WEXITED | 0x40, PS5_WEXITED | 0x80, PS5_WEXITED | 0x40000000, (int)0x80000010, -1, 0x1000 | PS5_WEXITED, 0x2 | PS5_WNOHANG };
    static const int bad_types[] = { 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, -1, 0x100 };
    unsigned i;

    model_reset();
    add_kid(0, 100, 1, 0x0100, 0);
    ps5_ad_wait_stats(&a);
    calls = w_entered;
    CHECK(WAIT(td_main, PS5_P_ALL, 0, &status, POLL, NULL, NULL) == 0);
    CHECK(w_entered == calls + 1);

    /* every refusal answers EINVAL (never ECHILD: the reaper reconciles on ECHILD), writes exactly one ring line, calls nothing, touches nothing */
    calls = w_entered;
    *retval(td_main) = NORETVAL;
    for (i = 0; i < sizeof(bad_opts) / sizeof(bad_opts[0]); i++) {
        int before = ring_lines;

        status = 0x1234;
        rc = WAIT(td_main, PS5_P_ALL, 0, &status, bad_opts[i], NULL, NULL);
        CHECK(rc == PS5_EINVAL && status == 0x1234 && *retval(td_main) == NORETVAL && ring_lines == before + 1);
        rc = WAIT(td_main, PS5_P_PID, 100, &status, bad_opts[i], NULL, NULL);
        CHECK(rc == PS5_EINVAL && ring_lines == before + 2);
    }
    for (i = 0; i < sizeof(bad_types) / sizeof(bad_types[0]); i++) {
        int before = ring_lines;

        rc = WAIT(td_main, bad_types[i], 100, &status, POLL, NULL, NULL);
        CHECK(rc == PS5_EINVAL && ring_lines == before + 1);
    }
    {
        static const long long bad_ids[] = { 0, -1, -100, 0x80000000ll, 0x100000064ll, 0x7fffffffffffffffll, (long long)0x8000000000000000ull };

        for (i = 0; i < sizeof(bad_ids) / sizeof(bad_ids[0]); i++) {
            int before = ring_lines;

            rc = WAIT(td_main, PS5_P_PID, bad_ids[i], &status, PS5_WEXITED, NULL, NULL);
            CHECK(rc == PS5_EINVAL && ring_lines == before + 1);
        }
    }
    CHECK(WAIT(td_main, PS5_P_PID, 0x7fffffffll, &status, PS5_WEXITED | PS5_WNOHANG, NULL, NULL) == PS5_ECHILD);     /* the largest pid goes through (no such child) */
    calls++;
    /* td */
    rc = WAIT(NULL, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == PS5_EINVAL);
    rc = WAIT(td_other, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == PS5_EINVAL && *retval(td_other) == 0);
    ps5_host_curthread = NULL;
    rc = WAIT(td_main, PS5_P_ALL, 0, &status, POLL, NULL, NULL);
    CHECK(rc == PS5_EINVAL);
    ps5_host_curthread = NULL;
    rc = WAIT(NULL, PS5_P_ALL, 0, &status, POLL, NULL, NULL);       /* both NULL: still refused */
    CHECK(rc == PS5_EINVAL);
    ps5_host_curthread = td_main;
    /* wrusage */
    memset(wr, 0, sizeof(wr));
    rc = WAIT(td_main, PS5_P_ALL, 0, &status, POLL, wr, NULL);
    CHECK(rc == PS5_EINVAL);
    CHECK(w_entered == calls && w_violations == 0 && live_kids() == 1 && status == 0x1234);
    ps5_ad_wait_stats(&b);
    CHECK(b.wait6_refused > a.wait6_refused + 40 && b.wait6_calls == a.wait6_calls + 1 + 1);
    CHECK(strstr(ring_last, "kern_wait6 refused") != NULL);
}

/* core/proc/proc_core.c reap_main, the two calls and the retval read, replayed through the installed import table */
static int reap_one(struct lkl_kimports *imp, void *td, int *pid_out)
{
    int status = 0, err, pid;

    err = imp->kern_wait6(td, 7 /* P_WALL_IDTYPE */, 0, &status, 16 | 8 /* P_WEXITED | P_WNOWAIT */, NULL, NULL);
    if (err != 0)
        return err;
    pid = (int)*(long long *)((char *)td + TD_RETVAL);
    *pid_out = pid;
    return imp->kern_wait6(td, 0 /* P_PID_IDTYPE */, pid, &status, 16 /* P_WEXITED */, NULL, NULL);
}

static void test_reaper_replay(void)
{
    struct lkl_kimports imp;
    int pid = 0, err, n = 0;

    model_reset();
    memset(&imp, 0, sizeof(imp));
    ps5_ad_wait_install(&imp);
    add_kid(0, 501, 1, 0x0000, 0);
    add_kid(1, 502, 0, 0x0900, 0);
    add_kid(2, 503, 1, 0x0b00, 0);
    sleep_errno = 0;
    while ((err = reap_one(&imp, td_main, &pid)) == 0)
        n++;
    CHECK(n == 3 && err == PS5_ECHILD && live_kids() == 0 && w_reaped == 3 && w_sleeps == 1 && w_violations == 0);
    /* an interrupted blocking poll is the core's EINTR/ERESTART retry, not a failure of the adapter */
    add_kid(0, 600, 0, 0, 0);
    sleep_errno = 4;
    CHECK(reap_one(&imp, td_main, &pid) == 4 && live_kids() == 1);
    sleep_errno = -1;
    CHECK(reap_one(&imp, td_main, &pid) == -1 && live_kids() == 1);
    CHECK(w_violations == 0);
}

static void test_vm_map_remove(void)
{
    const unsigned long long A = 0x300000000000ull, PG = 4096, N = 64;      /* core/mm/mm_selftest.c: base, LKL_TEST_MM_PAGES * 4 KiB */
    int rc, calls, before;
    struct ps5_ad_wait_stats a, b;

    model_reset();
    ents[0].live = 1;
    ents[0].start = A;
    ents[0].end = A + N * PG;
    ps5_ad_wait_stats(&a);
    /* the selftest's exact request: whole placeholder window */
    rc = ps5_ki_vm_map_remove(model_map, A, A + N * PG);
    CHECK(rc == 0 && v_entered == 1 && v_last_start == A && v_last_end == A + N * PG && ent_count() == 0 && v_violations == 0);

    /* middle clip on 16 KiB bounds */
    model_reset();
    ents[0].live = 1;
    ents[0].start = A;
    ents[0].end = A + 0x10000;
    rc = ps5_ki_vm_map_remove(model_map, A + 0x4000, A + 0x8000);
    CHECK(rc == 0 && ent_count() == 2 && v_violations == 0);
    rc = ps5_ki_vm_map_remove(model_map, A, A + 0x4000);
    CHECK(rc == 0 && ent_count() == 1 && ents[0].live == 0);
    rc = ps5_ki_vm_map_remove(model_map, A + 0x8000, A + 0x10000);
    CHECK(rc == 0 && ent_count() == 0 && v_violations == 0);

    /* the Sony failure value is passed through */
    v_ret = 4;
    CHECK(ps5_ki_vm_map_remove(model_map, A, A + 0x4000) == 4 && v_entered == 4);
    v_ret = 0;

    /* unaligned: refused with KERN_INVALID_ARGUMENT, one ring line, nothing called */
    model_reset();
    ents[0].live = 1;
    ents[0].start = A;
    ents[0].end = A + 0x10000;
    calls = v_entered;
    {
        static const unsigned long long off[][2] = { { 0x1000, 0x4000 }, { 0, 0x5000 }, { 0x1000, 0x5000 }, { 0x3fff, 0x8000 }, { 0, 0x7fff }, { 0x4000, 0x4001 },
                                                      { 0x2000, 0x2000 }, { 0x4000 + 0x1000, 0x4000 }, { 1, 1 } };
        unsigned i;

        for (i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
            before = ring_lines;
            rc = ps5_ki_vm_map_remove(model_map, A + off[i][0], A + off[i][1]);
            CHECK(rc == PS5_KERN_INVALID_ARGUMENT && ring_lines == before + 1);
        }
        before = ring_lines;
        CHECK(ps5_ki_vm_map_remove(model_map, 0x1000, 0x3000) == 4 && ring_lines == before + 1);
        CHECK(ps5_ki_vm_map_remove(model_map, 0, 0x7fffff) == 4);
        CHECK(ps5_ki_vm_map_remove(NULL, A, A + 0x4000) == 4);
    }
    CHECK(v_entered == calls && ent_count() == 1 && v_violations == 0);
    CHECK(strstr(ring_last, "vm_map_remove refused") != NULL);

    /* aligned empty ranges are a no-op that never enters Sony (0x3162fa) */
    before = ring_lines;
    CHECK(ps5_ki_vm_map_remove(model_map, A + 0x4000, A + 0x4000) == 0);
    CHECK(ps5_ki_vm_map_remove(model_map, A + 0x8000, A + 0x4000) == 0);
    CHECK(ps5_ki_vm_map_remove(model_map, 0, 0) == 0);
    CHECK(v_entered == calls && ent_count() == 1 && ring_lines == before && v_violations == 0);

    /* whole address space, aligned (the map clamps it inside Sony) */
    rc = ps5_ki_vm_map_remove(model_map, 0, 1ull << 47);
    CHECK(rc == 0 && v_entered == calls + 1 && ent_count() == 0 && v_violations == 0);
    ps5_ad_wait_stats(&b);
    CHECK(b.vmrm_refused >= a.vmrm_refused + 12 && b.vmrm_calls > a.vmrm_calls);
}

int main(void)
{
    if (ps5_fw_bind_golden() != 0) return 2;
    test_install_bind();
    test_wait_basic();
    test_wait_refusals();
    test_reaper_replay();
    test_vm_map_remove();
    printf("ps5_ad_wait_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
