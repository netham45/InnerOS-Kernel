/* Host test of the window-boundary heartbeat formatter (ps5_ampr_diag_hb in core/target/ps5/ps5_ampr_diag.c): a fake kernel text image holds the
 * tidhash_lock, A53MM mutex, A53MM owner/TSC words and gbase lock; fake thread and proc structs sit at the kabi offsets.  The diag file is
 * included so its static helpers are covered.  Build with tests/ps5_ampr_hb_host.py (-DPS5_HOST_TEST=1). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "ps5_ampr_diag.c"

/* kernel_1060.bin: 0x3a12458 is the sx lock_object (name pointer); the lock word is +0x18. */
_Static_assert(HB_GBASE_OFF == 0x3a12458u + 0x18u, "gb must read the sx_lock word, not the lock_object name pointer");

struct lkl_kabi lkl_core_kabi;
struct lkl_kimports lkl_core_imports;

int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }

int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

ps5_u64 ps5_fw(enum ps5_fw_id id)
{
    switch (id) {
    case PS5_FW_PS5_FUNC_TDFIND: return 0xb8a5a0;
    case PS5_FW_PS5_OFF_PROC_P570: return 0x570;
    case PS5_FW_PS5_OFF_PROC_LOCK_WORD: return 0x148;
    case PS5_FW_KABI_OFFSET_PROC_P_PID: return 0xbc;
    case PS5_FW_KABI_OFFSET_THREAD_TD_PROC: return 8;
    default: return 0;
    }
}

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ampr hb host failed: %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)
#define ALIGN16 __attribute__((aligned(16)))

static void put32(void *p, unsigned long off, ps5_u32 v) { memcpy((ps5_u8 *)p + off, &v, sizeof(v)); }
static void put64(void *p, unsigned long off, ps5_u64 v) { memcpy((ps5_u8 *)p + off, &v, sizeof(v)); }

static void thread(ps5_u8 *td, ps5_u32 tid, ps5_u32 state, ps5_u32 cpu, ps5_u64 proc)
{
    put32(td, lkl_core_kabi.thread_td_tid, tid);
    put32(td, lkl_core_kabi.thread_td_state, state);
    put32(td, lkl_core_kabi.thread_td_oncpu, cpu);
    put64(td, lkl_core_kabi.thread_td_proc, proc);
}

static ps5_u8 owner[0x1000] ALIGN16, sampled[0x1000] ALIGN16, big_proc[0x1000] ALIGN16, samp_proc[0x1000] ALIGN16;
static ps5_u8 a53_owner[0x1000] ALIGN16, gb_owner[0x1000] ALIGN16;

int main(void)
{
    const unsigned long image = 0x3c00000ul;
    ps5_u8 *text = mmap(NULL, image, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    struct ps5_bases bases;
    char out[512];
    int n;

    CHECK(text != MAP_FAILED);
    lkl_core_kabi.thread_td_tid = 0x10;
    lkl_core_kabi.thread_td_state = 0x14;
    lkl_core_kabi.thread_td_oncpu = 0x18;
    lkl_core_kabi.thread_td_proc = 8;
    lkl_core_kabi.proc_p_pid = 0xbc;
    bases.text = (ps5_u64)(unsigned long)text;
    bases.data = bases.text;

    /* Not bound: nothing is printed. */
    CHECK(ps5_ampr_diag_hb(out, sizeof(out), 0) == 0);
    ps5_ampr_diag_bind(&bases);

    /* Everything free: tidhash rw word 1 = shared with no readers, mutexes unowned (4). */
    put64(text, HB_TIDHASH_OFF, 1);
    put64(text, AMPR_MUTEX_OFF, 4);
    put64(text, HB_GBASE_OFF, 1);
    n = ps5_ampr_diag_hb(out, sizeof(out), 0);
    CHECK(n > 0 && n == (int)strlen(out));
    CHECK(strstr(out, " th=1>R0") && strstr(out, " am=4>free") && strstr(out, " gb=1>R0") && strstr(out, " ao=0"));
    CHECK(!strstr(out, " pm=") && !strstr(out, " bm="));

    /* The sampled thread's proc mutex is owned by thread 4242 (state 3, cpu 7, contested bit set), tidhash is shared by two readers with a write
     * waiter, the A53MM mutex is owned by thread 77 (contested), the a53mm owner pid is 118, gbase is write-locked by thread 9 (oncpu -1). */
    thread(owner, 4242, 3, 7, 0);
    thread(a53_owner, 77, 1, 2, 0);
    thread(gb_owner, 9, 4, (ps5_u32)-1, 0);
    thread(sampled, 5000, 3, 3, (ps5_u64)(unsigned long)samp_proc);
    put32(samp_proc, 0xbc, 3051);
    put64(samp_proc, 0x148, (ps5_u64)(unsigned long)owner | 2);
    put64(big_proc, 0x148, 4);
    put64(text, HB_TIDHASH_OFF, (2u << 4) | 1 | 4);
    put64(text, AMPR_MUTEX_OFF, (ps5_u64)(unsigned long)a53_owner | 2);
    put32(text, HB_A53_OWNER_OFF, 118);
    put64(text, HB_A53_TSC_OFF, 0x1d3e6415b5ull);
    put64(text, HB_GBASE_OFF, (ps5_u64)(unsigned long)gb_owner);
    diag_proc = (ps5_u64)(unsigned long)big_proc;
    n = ps5_ampr_diag_hb(out, sizeof(out), (ps5_u64)(unsigned long)sampled);
    CHECK(n > 0);
    CHECK(strstr(out, " sp=3051"));
    CHECK(strstr(out, ">4242.3.7"));                 /* pm owner */
    CHECK(strstr(out, " bm=4>free"));
    CHECK(strstr(out, " th=25>R2"));                 /* shared by two readers; the write-waiter flag stays visible in the raw word */
    CHECK(strstr(out, ">77.1.2"));                   /* am owner */
    CHECK(strstr(out, " ao=118") && strstr(out, " at=1d3e6415b5"));
    CHECK(strstr(out, " gb=") && strstr(out, ">9.4.-1"));

    /* A buffer too small for the whole line is cut, never overrun, and stays NUL terminated. */
    memset(out, 'x', sizeof(out));
    n = ps5_ampr_diag_hb(out, 80, (ps5_u64)(unsigned long)sampled);
    CHECK(n > 0 && n < 80 && out[n] == '\0');

    puts("AMPR hb host: OK");
    return 0;
}
