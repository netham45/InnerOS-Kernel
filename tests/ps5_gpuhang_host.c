/* Host test of core/target/ps5_diag/ps5_gpuhang.c: fake kernel image (only the MMIO base slot is read from it) and fake MMIO register file with SQ_IND/GRBM_GFX_INDEX semantics.
 * Checks the trigger (no dump while moving, one dump after 1.5 s unchanged, re-arm), pointer validation, the wave select/restore order and the line formats. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "../core/target/ps5_diag/ps5_gpuhang.h"

#define IMAGE_BYTES 0x3a13000u
#define MMIO_DWORDS 0x10000u
static uint8_t image[IMAGE_BYTES];
static uint32_t mmio[MMIO_DWORDS];
static char logbuf[1 << 18];
#undef assert
#define assert(x) do { if (!(x)) { fprintf(stderr, "%s:%d: assertion failed: %s\nlog:\n%s\n", __FILE__, __LINE__, #x, logbuf); abort(); } } while (0)

int lkl_printf(const char *fmt, ...) __attribute__((visibility("hidden")));
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    char line[200];
    size_t n = strlen(logbuf);
    int r;

    va_start(ap, fmt);
    r = vsnprintf(line, sizeof(line), fmt, ap);                 /* the core's log line limit */
    va_end(ap);
    assert(r < 199);
    memcpy(logbuf + n, line, (size_t)r + 1);
    return r;
}

int host_snprintf(char *buf, unsigned long size, const char *fmt, ...) __attribute__((visibility("hidden")));
int host_snprintf(char *buf, unsigned long size, const char *fmt, ...)
{
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}

static char sinkbuf[1 << 16];
static void sink_stub(const char *s, int n)
{
    size_t len = strlen(sinkbuf);

    assert(n > 0 && n <= 480 && s[n - 1] == '\n' && len + (size_t)n < sizeof(sinkbuf));
    memcpy(sinkbuf + len, s, (size_t)n);
    sinkbuf[len + (size_t)n] = 0;
}

static unsigned count_in(const char *hay, const char *needle)
{
    unsigned n = 0;
    const char *p = hay;
    while ((p = strstr(p, needle))) { n++; p += strlen(needle); }
    return n;
}

static void put32(uint32_t off, uint32_t v) { memcpy(image + off, &v, 4); }
static void put64(uint32_t off, uint64_t v) { memcpy(image + off, &v, 8); }

/* register file: a wave slot table keyed by (gfx_index, wave) */
#define R_GFX_INDEX 0xc200u
#define R_SQ_IND_INDEX 0x2378u
#define R_SQ_IND_DATA 0x2379u
#define R_GRBM_STATUS 0x2004u
#define R_IB1_OFF 0xc092u

static uint64_t fake_now, clock_step;                         /* clock_step: every clock read moves time on, so the soft recovery's 10 ms burst ends */
static ps5_u64 clock_stub(void) { const uint64_t r = fake_now; fake_now += clock_step; return r; }

#define R_SQ_CMD 0x237bu
static uint64_t ctx_known, ctx_vmid;                          /* the one context the reader knows, and its VMID */
static unsigned ctx_reads, kill_moves_after, kills_seen;      /* a SQ_CMD write that is the kill_moves_after-th moves the CP (IB1 offset) */
static ps5_u64 ctx_stub(ps5_u64 ctx) { ctx_reads++; assert(ctx == ctx_known); return ctx_vmid; }

static unsigned reads_outside, writes_outside, nreads, nwrites;
static uint32_t ro_reg = 0xffffffffu;                                  /* a register that ignores writes (the DB_DEBUG "not taken" case) */
static uint32_t gfx_index = 0xe0000000u;
struct wslot { uint32_t gi, wave; uint32_t reg[0x300]; };
static struct wslot slots[16];
static unsigned nslots;
static int catch_all;                                         /* every wave slot of every unit holds the first template wave, with a full-width state */
#define WRITE_LOG 65536
static struct { uint32_t reg, v; } wlog[WRITE_LOG];
static unsigned nwlog;

static int in_mmio(ps5_u64 va) { return va >= (uint64_t)(uintptr_t)mmio && va + 4 <= (uint64_t)(uintptr_t)mmio + sizeof(mmio) && (va & 3) == 0; }

/* Sony's GC register mutex: every GRBM_GFX_INDEX / SQ_IND / SQ_CMD / DB_DEBUG access is made under it, and the index is broadcast whenever it is free. */
static unsigned lock_depth, lock_count;
static void lock_stub(void) { assert(lock_depth == 0); lock_depth = 1; lock_count++; }
static void unlock_stub(void) { assert(lock_depth == 1); assert(gfx_index == 0xe0000000u); lock_depth = 0; }

static ps5_u32 rd_stub(ps5_u64 va)
{
    uint32_t reg;
    nreads++;
    if (!in_mmio(va)) { reads_outside++; return 0xffffffffu; }
    reg = (uint32_t)((va - (uint64_t)(uintptr_t)mmio) / 4);
    if (reg == R_SQ_IND_DATA) {
        assert(lock_depth == 1);
        uint32_t idx = mmio[R_SQ_IND_INDEX], wave = idx & 0x1f, r = idx >> 16, i;
        if (catch_all && r < 0x300) return slots[0].reg[r];
        for (i = 0; i < nslots; i++)
            if (slots[i].gi == gfx_index && slots[i].wave == wave && r < 0x300)
                return slots[i].reg[r];
        return 0;
    }
    return mmio[reg];
}

static void wr_stub(ps5_u64 va, ps5_u32 v)
{
    uint32_t reg;
    nwrites++;
    if (!in_mmio(va)) { writes_outside++; return; }
    reg = (uint32_t)((va - (uint64_t)(uintptr_t)mmio) / 4);
    if (reg == R_GFX_INDEX || reg == R_SQ_IND_INDEX || reg == R_SQ_CMD || reg == 0x260cu) assert(lock_depth == 1);
    if (reg == R_GFX_INDEX) gfx_index = v;
    assert(nwlog < WRITE_LOG);
    wlog[nwlog].reg = reg; wlog[nwlog].v = v; nwlog++;
    if (reg == ro_reg) return;                                         /* recorded as a write above, never stored */
    mmio[reg] = v;
    if (reg == R_SQ_CMD && kill_moves_after && ++kills_seen == kill_moves_after) { mmio[R_IB1_OFF]++; kill_moves_after = 0; }
}

static void add_wave(uint32_t gi, uint32_t wave, uint32_t status, uint64_t pc, uint64_t exec)
{
    struct wslot *s = &slots[nslots++];
    memset(s, 0, sizeof(*s));
    s->gi = gi; s->wave = wave;
    s->reg[0x102] = status; s->reg[0x108] = (uint32_t)pc; s->reg[0x109] = (uint32_t)(pc >> 32);
    s->reg[0x27e] = (uint32_t)exec; s->reg[0x27f] = (uint32_t)(exec >> 32);
    s->reg[0x117] = 0x1100 | wave; s->reg[0x118] = 0x20; s->reg[0x103] = 0x7; s->reg[0x107] = 0x5; s->reg[0x10d] = 0x9; s->reg[0x10a] = 0xbf8c0000; s->reg[0x27c] = 0x1234;
    {
        uint32_t k;
        for (k = 0; k < 16; k++) s->reg[0x200 + k] = 0x5000 + (wave << 4) + k;       /* s0..s15 */
    }
}

static unsigned count(const char *needle)
{
    unsigned n = 0;
    const char *p = logbuf;
    while ((p = strstr(p, needle))) { n++; p += strlen(needle); }
    return n;
}

#define MS(n) ((uint64_t)(n) * 1596000ull)
static void poll_at(uint64_t ms) { fake_now = MS(ms); ps5_gpuhang_poll(); }

int main(void)
{
    struct ps5_bases b = { (uint64_t)(uintptr_t)image, (uint64_t)(uintptr_t)image };
    uint64_t base = (uint64_t)(uintptr_t)mmio;
    uint64_t t;
    unsigned i;

    assert(ps5_fw_bind_golden() == 0);
    ps5_gpuhang_set_clock(clock_stub);
    ps5_gpuhang_set_mmio(rd_stub, wr_stub);
    ps5_gpuhang_set_ctx_reader(ctx_stub);
    ps5_gpuhang_set_lock(lock_stub, unlock_stub);
    ps5_gpuhang_set_golden(0);                                   /* the golden check is section 13's; the sections above count every register access */
    ps5_gpuhang_set_va_min(0x1000);                              /* the fake region is a user address; the default floor is checked below */
    assert(ps5_gpuhang_install(&b) == 0);
    assert(strstr(logbuf, "ps5: gpuhang: installed"));

    /* 1. MMIO base 0: nothing is read, however long we wait */
    memset(image + 0x3a12538, 0, 8);
    for (t = 1000; t < 6000; t += 250) poll_at(t);
    assert(nreads == 0 && nwrites == 0 && count("ps5: gpuhang") == 1);

    /* 2. a non-kernel pointer under the default floor is rejected too */
    ps5_gpuhang_set_va_min(0xffff800000000000ull);
    memcpy(image + 0x3a12538, &base, 8);
    for (t = 6000; t < 9000; t += 250) poll_at(t);
    assert(nreads == 0 && nwrites == 0);
    {   /* a kernel-looking but misaligned pointer is rejected as well */
        uint64_t bad = 0xffff800000000002ull;
        memcpy(image + 0x3a12538, &bad, 8);
        for (t = 9000; t < 11000; t += 250) poll_at(t);
        assert(nreads == 0 && nwrites == 0);
    }
    ps5_gpuhang_set_va_min(0x1000);
    memcpy(image + 0x3a12538, &base, 8);

    /* waves: se0 sa0 wgp0 simd0 slot 3 valid; se1 sa1 wgp4 simd3 slot 19 halted; se0 sa1 wgp2 simd1 slot 0 empty-looking (0xbebebeef halted: skipped) and slot 1 STATUS==0 */
    nslots = 0;
    add_wave((0u << 16) | (0u << 8) | 0u, 3, 0x00010000u, 0x800123456ull, 0xffffffffffffffffull);
    add_wave((1u << 16) | (1u << 8) | ((4u << 2) | 3u), 19, 0x00002001u, 0xdeadbeef0ull, 0x00000000ffffull);
    add_wave((0u << 16) | (1u << 8) | ((2u << 2) | 1u), 0, 0xbebebeefu, 0x1000, 1);
    add_wave((0u << 16) | (1u << 8) | ((2u << 2) | 1u), 1, 0, 0x2000, 1);

    /* 3. moving values never dump; GUI idle never dumps; 4. unchanged >= 1.5 s with GUI active dumps once */
    mmio[R_GRBM_STATUS] = 0x80000000u | 0x1234;
    for (t = 20000, i = 0; t < 30000; t += 250, i++) { mmio[R_IB1_OFF] = i; poll_at(t); }      /* offset moves every sample */
    assert(count("ps5: gpuhang") == 1);                                                          /* only the install line */
    mmio[R_IB1_OFF] = 77;
    mmio[R_GRBM_STATUS] = 0x1234;                                                                /* GUI idle, values still */
    for (t = 30000; t < 40000; t += 250) poll_at(t);
    assert(count("ps5: gpuhang") == 1);
    mmio[R_GRBM_STATUS] = 0x80000000u | 0x1234;
    poll_at(40000);                                                                              /* first active sample: clock starts */
    for (t = 40250; t < 41500; t += 250) { mmio[0x21a1] = (uint32_t)t; poll_at(t); }            /* 1.25 s; the CP's ME header dump cycles every sample (the wedge: IB and offset fixed, me_hdr never the same twice) and must not re-arm the clock */
    mmio[0x21a1] = 0;                                                                            /* the register file back to what the report test below expects */
    assert(count("ps5: gpuhang") == 1);
    poll_at(41500);                                                                              /* exactly 1.5 s */
    assert(count("ps5: gpuhang regs") == 6 && count("ps5: gpuhang done n=1 ") == 1);
    assert(strstr(logbuf, "ps5: gpuhang regs mem ta=0 tcp=0 tcp_utcl0=0 rmi_utcl1=0 gcvm_l2=0 sqc_i_utcl0=0 sqc_d_utcl0=0\n"));
    assert(count("ps5: gpuhang wave ") == 2);
    assert(strstr(logbuf, "ps5: gpuhang wave se=0 sa=0 inst=0 w=3 status=10000 pc=0x800123456 exec=ffffffffffffffff hw1=1103 hw2=20 trapsts=7 ib_sts=5 ib_dbg1=9 inst_dw0=bf8c0000 m0=1234\n"));
    assert(strstr(logbuf, "ps5: gpuhang wave se=1 sa=1 inst=19 w=19 status=2001 pc=0xdeadbeef0 exec=ffff hw1=1113 hw2=20 "));
    assert(strstr(logbuf, "ps5: gpuhang sgpr se=0 sa=0 inst=0 w=3 s0=5030 s1=5031 s2=5032 s3=5033 s4=5034 s5=5035 s6=5036 s7=5037\n"));
    assert(strstr(logbuf, "ps5: gpuhang sgpr se=0 sa=0 inst=0 w=3 s8=5038 s9=5039 s10=503a s11=503b s12=503c s13=503d s14=503e s15=503f\n"));
    assert(count("ps5: gpuhang sgpr ") == 4);
    assert(strstr(logbuf, "ps5: gpuhang done n=1 slots=1600 nonzero=3 live=2 printed=2\n"));
    assert(strstr(logbuf, "ps5: gpuhang regs n=1 unchanged_ms=1500 grbm=80001234 "));
    assert(strstr(logbuf, "ps5: gpuhang regs ib1=0:0 bufsz=0 off=4d "));
    assert(strstr(logbuf, "ps5: gpuhang regs gcvm_fault_status=0 addr=0:0 cntl=0\n"));
    /* wave order in the log: se0 first */
    assert(strstr(logbuf, "se=0 sa=0 inst=0") < strstr(logbuf, "se=1 sa=1 inst=19"));

    /* select/restore order: one select per wave slot (the instance is re-selected under the mutex for each of the 20 slots), the sequence of selects is se-major, sa, wgp, simd (inst = wgp<<2|simd), every
     * select is followed by the restore to broadcast before the mutex is released, the last write restores broadcast */
    {
        unsigned seen = 0;
        uint32_t expect[2 * 2 * 5 * 4], e = 0;
        uint32_t se, sa, wgp, simd;
        for (se = 0; se < 2; se++) for (sa = 0; sa < 2; sa++) for (wgp = 0; wgp < 5; wgp++) for (simd = 0; simd < 4; simd++) expect[e++] = (se << 16) | (sa << 8) | (wgp << 2) | simd;
        for (i = 0; i < nwlog; i++)
            if (wlog[i].reg == R_GFX_INDEX && wlog[i].v != 0xe0000000u) {
                assert(seen < 1600 && wlog[i].v == expect[seen / 20]);
                assert(i + 1 < nwlog && wlog[i + 1].reg == R_SQ_IND_INDEX);
                seen++;
            }
        assert(seen == 1600);
        assert(wlog[0].reg == R_GFX_INDEX && wlog[0].v == 0);
        assert(wlog[nwlog - 1].reg == R_GFX_INDEX && wlog[nwlog - 1].v == 0xe0000000u);
        assert(gfx_index == 0xe0000000u);
        for (i = 0; i < nwlog; i++) assert(wlog[i].reg == R_GFX_INDEX || wlog[i].reg == R_SQ_IND_INDEX);      /* nothing else is ever written */
        assert(wlog[1].reg == R_SQ_IND_INDEX && wlog[1].v == (0u | (0x102u << 16)));                           /* wave 0, STATUS, SIMD_ID field 0 */
        assert(reads_outside == 0 && writes_outside == 0);
    }

    /* 5. unchanged for longer: no second dump */
    for (t = 41750; t < 50000; t += 250) poll_at(t);
    assert(count("ps5: gpuhang done") == 1);

    /* 6. re-arm: any change restarts the clock; a second hang dumps again as n=2 */
    mmio[R_IB1_OFF] = 78;
    poll_at(50000);
    poll_at(51000);
    assert(count("ps5: gpuhang done") == 1);
    poll_at(51500);
    assert(count("ps5: gpuhang done n=2 ") == 1);

    /* 7. sampling is rate limited: polls between samples read nothing */
    {
        unsigned r0 = nreads;
        fake_now = MS(51500) + MS(100);
        ps5_gpuhang_poll();
        assert(nreads == r0);
    }

    /* 8. wave cap: every slot live -> 48 lines printed, all 1600 counted, the line before "done" is the 48th */
    catch_all = 1;
    nwlog = 0;
    logbuf[0] = 0;
    mmio[R_IB1_OFF] = 79;
    poll_at(52000);
    poll_at(53500);
    assert(count("ps5: gpuhang wave ") == 48 && count("ps5: gpuhang done n=3 slots=1600 nonzero=1600 live=1600 printed=48\n") == 1);
    assert(strstr(logbuf, "ps5: gpuhang wave se=0 sa=0 inst=0 w=0 ") && strstr(logbuf, "ps5: gpuhang wave se=0 sa=0 inst=2 w=7 ") && !strstr(logbuf, "inst=2 w=8 "));
    assert(wlog[nwlog - 1].reg == R_GFX_INDEX && wlog[nwlog - 1].v == 0xe0000000u && gfx_index == 0xe0000000u);
    /* the widest line (64-bit exec, 8-digit everything) still fits the core's 200-byte line: lkl_printf above asserts r < 199 for every line printed */
    catch_all = 0;

    /* 10. the heartbeat report: kernel statics and registers in one `pf core gc` line, written when something changed or on the 1 s / 5 s clocks */
    {
        const uint32_t sc_off = 0x37c4590u;
        const uint64_t sc = (uint64_t)(uintptr_t)image + sc_off;
        const char fault[] = "# reason: GPU_FAULT_PAGE_FAULT_ASYNC, Protection fault addr(VA): 0x0000000200000000";
        size_t len;

        assert(ps5_gpuhang_report(NULL) == 0);
        nwlog = 0;
        put64(0x39dde00, sc);
        put32(0x3393140, 2);                                     /* resets since boot */
        put32(0x38058a4, 0);
        put32(0x3388f38, 100); put32(0x3388f40, 99); put32(0x3388f48, 3);
        put32(0x3393090, 0); put32(0x3393098, 0); put32(0x33930a0, 1);
        put64(sc_off + 0x41288, 0xffff800012345678ull);
        put32(sc_off + 0x41290, 4242);
        put32(sc_off + 0x41294, 1);
        put64(sc_off + 0x412a8, 0);
        put64(sc_off + 0x412b8, 0xffff800087654321ull);
        put32(sc_off + 0x412c0, 17);
        memcpy(image + 0x3324ab0, fault, sizeof(fault));
        mmio[R_GRBM_STATUS] = 0x80000001u;
        mmio[0x21a0] = 0x1234;                                   /* CP_STAT */
        mmio[0xc0cc] = 0xaabbccddu; mmio[0xc0cd] = 2; mmio[0xc0ce] = 0x100; mmio[R_IB1_OFF] = 0x44;
        mmio[0x284c] = 0; mmio[0x284d] = 0; mmio[0x284e] = 0;

        fake_now = MS(70000);
        assert(ps5_gpuhang_report(sink_stub) == 1);
        assert(count_in(sinkbuf, "pf core gc k=1 tsc=") == 1 && count_in(sinkbuf, "pf core gc k=1 msg=") == 1);
        assert(strstr(sinkbuf, " mmio=1 grbm=80000001 cp_stat=1234 me_hdr=0 pfp_hdr=0 ib1=2:aabbccdd+44/100 rb0_rptr=0 stalled1=0 gcvm=0@0:0 rst=2/0 irq=100/0 cmpl=99/0 pf=3/1 own=ffff800012345678/4242/1 use=ffff800087654321 wq=0 rel=17 susp=0\n"));
        assert(strstr(sinkbuf, "pf core gc k=1 msg=\"# reason: GPU_FAULT_PAGE_FAULT_ASYNC, Protection fault addr(VA): 0x0000000200000000\"\n"));
        len = strlen(sinkbuf);

        fake_now = MS(70100);                                    /* inside the 250 ms sample interval: not sampled at all */
        assert(ps5_gpuhang_report(sink_stub) == 0 && strlen(sinkbuf) == len);
        mmio[R_IB1_OFF]++;                                       /* the CP moves, nothing the report keys on does: sampled, no line, no second msg */
        fake_now = MS(70400);
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) == len);
        mmio[R_IB1_OFF]++;
        fake_now = MS(71100);                                    /* 1.1 s after the line, GPU busy: the 1 s clock writes k=2 without a msg line */
        assert(ps5_gpuhang_report(sink_stub) == 1);
        assert(count_in(sinkbuf, "pf core gc k=2 tsc=") == 1 && strstr(sinkbuf, " ib1=2:aabbccdd+46/100 ") && count_in(sinkbuf, "msg=") == 1);
        mmio[R_GRBM_STATUS] = 0x1;                               /* idle: the 5 s clock */
        len = strlen(sinkbuf);
        fake_now = MS(73000);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) == len);
        fake_now = MS(76200);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && count_in(sinkbuf, "pf core gc k=3 tsc=") == 1 && strstr(sinkbuf, " grbm=1 "));
        put32(0x3388f48, 4);                                     /* a page fault is counted: written at once */
        fake_now = MS(76500);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && count_in(sinkbuf, "pf core gc k=4 tsc=") == 1 && strstr(sinkbuf, " pf=4/1 "));
        put32(sc_off + 0x4116c, 1);                              /* the first failed suspend attempt: written at once ... */
        fake_now = MS(76800);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && count_in(sinkbuf, "pf core gc k=5 tsc=") == 1 && strstr(sinkbuf, " susp=1\n"));
        put32(sc_off + 0x4116c, 40);                             /* ... the counter moving inside a bucket of 64 is not a line ... */
        len = strlen(sinkbuf);
        fake_now = MS(77100);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) == len);
        put32(sc_off + 0x4116c, 70);                             /* ... crossing 64 is */
        fake_now = MS(77400);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && count_in(sinkbuf, "pf core gc k=6 tsc=") == 1 && strstr(sinkbuf, " susp=70\n"));
        mmio[0x284c] = 0x00600031u; mmio[0x284d] = 0x1000; mmio[0x284e] = 2;      /* a latched GCVM fault: written at once, with its address */
        fake_now = MS(77700);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && strstr(sinkbuf, " gcvm=600031@2:1000 "));
        put64(0x39dde00, 0x1000);                                /* a softc pointer outside the image is not followed */
        fake_now = MS(78000);
        mmio[R_IB1_OFF]++;
        assert(ps5_gpuhang_report(sink_stub) == 1 && strstr(sinkbuf, " own=0/0/0 use=0 wq=0 rel=0 susp=0\n"));
        put64(0x3a12538, 0);                                     /* no MMIO window: the line says so and reads no register */
        {
            const unsigned r0 = nreads;

            fake_now = MS(78300);
            assert(ps5_gpuhang_report(sink_stub) == 1 && nreads == r0 && strstr(sinkbuf, " mmio=0 grbm=0 cp_stat=0 me_hdr=0 pfp_hdr=0 ib1=0:0+0/0 "));
        }
        assert(nwlog == 0 && reads_outside == 0 && writes_outside == 0);                          /* the report never writes a register */
        put64(0x3a12538, (uint64_t)(uintptr_t)mmio);

        /* A stall: busy, and no interrupt or completion counted for a second: sampled every 100 ms, every sample a line; a counter that moves ends it. */
        put64(0x39dde00, sc);
        mmio[R_GRBM_STATUS] = 0x80000001u;
        put32(0x3388f40, 100);                                   /* cmpl_a moves (progress at 79000): a line for the change */
        fake_now = MS(79000);
        assert(ps5_gpuhang_report(sink_stub) == 1);
        len = strlen(sinkbuf);
        fake_now = MS(79500);                                    /* 0.5 s without progress: not a stall, nothing changed, no line */
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) == len);
        fake_now = MS(80100);                                    /* 1.1 s: a stall, 1.1 s since the last line */
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) > len);
        len = strlen(sinkbuf);
        fake_now = MS(80150);                                    /* sampled every 100 ms now: 50 ms is too soon */
        assert(ps5_gpuhang_report(sink_stub) == 0 && strlen(sinkbuf) == len);
        fake_now = MS(80200);                                    /* and every sample is a line, nothing changed */
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) > len);
        len = strlen(sinkbuf);
        put32(0x3388f40, 101);                                   /* the GPU completes something: back to the ordinary clocks */
        fake_now = MS(80300);
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) > len);
        len = strlen(sinkbuf);
        fake_now = MS(80400);                                    /* the 250 ms interval again */
        assert(ps5_gpuhang_report(sink_stub) == 0 && strlen(sinkbuf) == len);
        fake_now = MS(80600);
        assert(ps5_gpuhang_report(sink_stub) == 1 && strlen(sinkbuf) == len);
    }

    /* 11. soft recovery: amdgpu_ring_soft_recovery()'s burst of SQ_CMD kills of the job's VMID -- only after the 1.5 s dump and 2 s of an unmoved CP, only for a VMID with a live wave in the dump,
     * ended by progress, repeated at the next sample, and never touching the waves of another VMID */
    {
        const uint32_t sc_off = 0x37c4590u;
        const uint64_t job_ctx = 0xffff800087654320ull;
        const uint32_t kill5 = 0x3u | (1u << 4) | (1u << 7) | (5u << 28);                         /* gfx_v10_0_ring_soft_recovery's SQ_CMD for VMID 5 */
        unsigned sq0, sq1, c, total_kills;
        char want[96];

        put64(0x39dde00, (uint64_t)(uintptr_t)image + sc_off);
        put64(sc_off + 0x41288, 0);
        put64(sc_off + 0x412b8, job_ctx);                                                         /* the gfx ring is granted to the job's context */
        ctx_known = job_ctx; ctx_vmid = 5; clock_step = MS(1);
        nslots = 0;
        add_wave(0, 3, 0x00010000u, 0x800, ~0ull); slots[0].reg[0x118] = (5u << 24) | 0x20;                       /* the job's wave: VMID 5 */
        add_wave((1u << 16) | (1u << 8) | 1u, 2, 0x00010000u, 0x900, ~0ull); slots[1].reg[0x118] = (9u << 24) | 0x30;   /* another VMID's wave: Sony's compositor */
        nwlog = 0;
        logbuf[0] = 0;
        mmio[R_GRBM_STATUS] = 0x80000001u;
        mmio[R_IB1_OFF] = 200;
#define SQ_WRITES() ({ unsigned n_ = 0, j_; for (j_ = 0; j_ < nwlog; j_++) if (wlog[j_].reg == R_SQ_CMD) n_++; n_; })
        poll_at(100000);                                                                          /* the change: the clock starts */
        poll_at(101500);                                                                          /* 1.5 s: the capture, no kill */
        assert(count("ps5: gpuhang done") == 1 && strstr(logbuf, " live=2 printed=2\n") && SQ_WRITES() == 0 && count("ps5: gpuhang recover") == 0);
        poll_at(101750);                                                                          /* 1.75 s: still no kill */
        assert(SQ_WRITES() == 0 && count("ps5: gpuhang recover") == 0 && ctx_reads == 0);
        poll_at(102000);                                                                          /* 2 s: the first burst */
        sq1 = SQ_WRITES();
        assert(sq1 >= 5 && sq1 <= 12 && count("ps5: gpuhang recover n=") == 1 && strstr(logbuf, " vmid=5 live_vmids=220 unchanged_ms=2000\n") && !strstr(logbuf, "soft recovered"));
        poll_at(102250);                                                                          /* not moved: the next sample repeats it */
        assert(SQ_WRITES() > sq1 && count("ps5: gpuhang recover n=") == 1);
        kill_moves_after = 3; kills_seen = 0;                                                     /* the third kill of the third burst lets the CP go on */
        poll_at(102500);
        total_kills = SQ_WRITES();
        snprintf(want, sizeof(want), " vmid=5 bursts=3 kills=%u after_ms=", total_kills);
        assert(strstr(logbuf, "ps5: gpuhang soft recovered n=") && strstr(logbuf, want) && strstr(logbuf, " total=1\n"));
        for (c = 0; c < nwlog; c++) {
            assert(wlog[c].reg == R_GFX_INDEX || wlog[c].reg == R_SQ_IND_INDEX || wlog[c].reg == R_SQ_CMD);
            if (wlog[c].reg == R_SQ_CMD) { assert(wlog[c].v == kill5 && c > 0 && wlog[c - 1].reg == R_GFX_INDEX && wlog[c - 1].v == 0xe0000000u); }
        }
        assert(gfx_index == 0xe0000000u && reads_outside == 0 && writes_outside == 0);
        mmio[R_GRBM_STATUS] = 0x1;                                                                /* the GUI idles: nothing more is written */
        for (t = 102750; t < 106000; t += 250) poll_at(t);
        assert(SQ_WRITES() == total_kills);

        /* a VMID without a live wave in the dump, VMID 0 / out of range, and no context at all: no kill, one "skipped" line per hang */
        ctx_vmid = 6;
        mmio[R_GRBM_STATUS] = 0x80000001u; mmio[R_IB1_OFF] = 300;
        for (t = 110000; t <= 113000; t += 250) poll_at(t);
        assert(SQ_WRITES() == total_kills && count("skipped: job vmid=6 live_vmids=220\n") == 1);
        ctx_vmid = 16;
        mmio[R_IB1_OFF] = 301;
        for (t = 120000; t <= 123000; t += 250) poll_at(t);
        assert(SQ_WRITES() == total_kills && count("skipped: job vmid=0 live_vmids=220\n") == 1);
        ctx_vmid = 0;                                                                             /* VMID 0 is the kernel's: never a target, even with a live wave of its own */
        add_wave((0u << 16) | (0u << 8) | 2u, 4, 0x00010000u, 0xa00, ~0ull);
        mmio[R_IB1_OFF] = 302;
        for (t = 130000; t <= 133000; t += 250) poll_at(t);
        assert(SQ_WRITES() == total_kills && count("skipped: job vmid=0 live_vmids=221\n") == 1);
        put64(sc_off + 0x412b8, 0);                                                               /* nobody on the ring: the context is not even read */
        c = ctx_reads;
        mmio[R_IB1_OFF] = 303;
        for (t = 140000; t <= 143000; t += 250) poll_at(t);
        assert(SQ_WRITES() == total_kills && ctx_reads == c && count("skipped: job vmid=0 live_vmids=221\n") == 2);
        put64(sc_off + 0x412b8, 0xffff800087654321ull);                                           /* a misaligned context pointer is not followed */
        mmio[R_IB1_OFF] = 304;
        for (t = 150000; t <= 153000; t += 250) poll_at(t);
        assert(SQ_WRITES() == total_kills && ctx_reads == c);

        /* the owner is the job's context when the ring is not granted to anyone; the burst ends at once when the kill moves the CP */
        put64(sc_off + 0x412b8, 0);
        put64(sc_off + 0x41288, job_ctx);
        ctx_vmid = 5;
        mmio[R_IB1_OFF] = 305;
        kill_moves_after = 1; kills_seen = 0;
        sq0 = SQ_WRITES();
        for (t = 160000; t <= 162000; t += 250) poll_at(t);
        assert(SQ_WRITES() == sq0 + 1 && strstr(logbuf, " vmid=5 bursts=1 kills=1 after_ms=") && strstr(logbuf, " total=2\n"));

        /* the CP moves on its own between two bursts: the next sample ends the hang as recovered */
        mmio[R_IB1_OFF] = 400;
        sq0 = SQ_WRITES();
        for (t = 170000; t <= 172000; t += 250) poll_at(t);
        assert(SQ_WRITES() > sq0 && !strstr(logbuf, " total=3\n"));
        mmio[R_IB1_OFF]++;
        poll_at(172250);
        assert(strstr(logbuf, " total=3\n"));
        sq0 = SQ_WRITES();
        mmio[R_GRBM_STATUS] = 0x1;
        for (t = 172500; t < 180000; t += 250) poll_at(t);
        assert(SQ_WRITES() == sq0);
        clock_step = 0;
#undef SQ_WRITES
    }

    /* 12. a clock a fraction of a millisecond behind the stamp another sampler stored (TSC skew between CPUs, a sampler reading its clock before it owns the sampler lock) is no elapsed time:
     * unsigned it wrapped to ~2^64 and Warframe 20261218T082336Z got a capture of a working GPU (`unchanged_ms=11558110321873`) */
    {
        const uint64_t behind = 243616;                                                           /* the 0.15 ms of that capture, in TSC ticks */
        unsigned r0;
        const uint64_t sc = (uint64_t)(uintptr_t)image + 0x37c4590u;

        put64(0x39dde00, sc);
        put64(0x37c4590u + 0x412b8, 0);
        mmio[R_GRBM_STATUS] = 0x80000001u;
        mmio[R_IB1_OFF] = 500;
        poll_at(200000);                                                                          /* the change: the clock starts */
        logbuf[0] = 0;
        r0 = nreads;
        fake_now = MS(200000) - behind;
        ps5_gpuhang_poll();                                                                       /* behind the last sample: inside the 250 ms limit, reads nothing */
        assert(nreads == r0 && count("ps5: gpuhang") == 0);
        fake_now = MS(200100) - behind;                                                           /* still inside the limit, still no read */
        ps5_gpuhang_poll();
        assert(nreads == r0 && count("ps5: gpuhang") == 0);
        fake_now = MS(200000);                                                                    /* (the report path shares the rule) */
        assert(ps5_gpuhang_report(sink_stub) == 1);
        fake_now = MS(200000) - behind;
        assert(ps5_gpuhang_report(sink_stub) == 0);
        poll_at(201500);                                                                          /* and the genuine 1.5 s still dumps */
        assert(count("ps5: gpuhang done") == 1);
    }

    /* 13. golden: DB_DEBUG.FORCE_MISS_IF_NOT_INFLIGHT (bit 29, amdgpu's golden_settings_gc_10_1 / cyan_skillfish) is set once, on an idle GUI with GRBM_GFX_INDEX already in broadcast, by a read-modify-write
     * of that one bit (the index is never written), logged with the registers the golden tables set, and put back by remove; a register that already has it is left alone, one that ignores the write
     * is reported and never restored */
    {
        unsigned w0, k, db_writes;
#define DB_WRITES(from) ({ unsigned n_ = 0, j_; for (j_ = (from); j_ < nwlog; j_++) if (wlog[j_].reg == 0x260cu) n_++; n_; })
        ps5_gpuhang_set_golden(1);
        logbuf[0] = 0;
        mmio[0x260c] = 0x10; mmio[0x260d] = 0x2; mmio[0x260e] = 0x3; mmio[0x260f] = 0x4; mmio[0x2542] = 0x5; mmio[0x27e8] = 0x6; mmio[0x2248] = 0x7;
        mmio[0x2264] = 0x8; mmio[0x226d] = 0x9; mmio[0x2300] = 0xa; mmio[0x2418] = 0xb; mmio[0x244f] = 0xc; mmio[0x2683] = 0xd; mmio[0x2682] = 0xe;
        mmio[0x31c0] = 0x11; mmio[0x31c1] = 0x12; mmio[0x31c2] = 0x13; mmio[0x31c7] = 0x64; mmio[0x31c8] = 0x65;                       /* SPI_ARB_PRIORITY, SPI_ARB_CYCLES_0/1, SPI_WCL_PIPE_PERCENT_GFX, _HP3D */
        mmio[0x31c9] = 0x21; mmio[0x31ca] = 0x22; mmio[0x31cb] = 0x23; mmio[0x31cc] = 0x24; mmio[0x31cd] = 0x25; mmio[0x31ce] = 0x26; mmio[0x31cf] = 0x27; mmio[0x31d0] = 0x28;     /* _CS0.._CS7 */
        w0 = nwlog;
        mmio[R_GRBM_STATUS] = 0x80000001u;                                                         /* GUI active: nothing */
        mmio[R_GFX_INDEX] = 0xe0000000u;
        mmio[R_IB1_OFF] = 900;
        poll_at(300000);
        assert(count("ps5: gpuhang golden") == 0 && mmio[0x260c] == 0x10 && nwlog == w0);
        mmio[R_GRBM_STATUS] = 0x1u;                                                                /* idle, but another thread has an SE selected: deferred, not done */
        mmio[R_GFX_INDEX] = 0x00010000u;
        poll_at(300250);
        assert(count("ps5: gpuhang golden") == 0 && mmio[0x260c] == 0x10 && nwlog == w0);
        mmio[R_GFX_INDEX] = 0xe0000000u;
        poll_at(300500);                                                                           /* idle and broadcast: the check runs */
        assert(mmio[0x260c] == 0x20000010u && DB_WRITES(w0) == 1 && nwlog == w0 + 1);              /* one write, to DB_DEBUG only (no GRBM_GFX_INDEX, no SQ_CMD) */
        assert(strstr(logbuf, "ps5: gpuhang golden db_debug=10 db_debug2=2 db_debug3=3 db_debug4=4 ta_cntl_aux=5 utcl1_ctrl=6 ge_fast_clks=7\n"));
        assert(strstr(logbuf, "ps5: gpuhang golden ge_priv=8 gfx_pipe=9 sq_config=a sx_debug_1=b spi_config_cntl_1=c cb_hw_3=d cb_hw_4=e\n"));
        assert(strstr(logbuf, "ps5: gpuhang golden spi_arb_prio=11 arb_cyc0=12 arb_cyc1=13 wcl_gfx=64 wcl_hp3d=65 wcl_cs=21/22/23/24/25/26/27/28\n"));
        assert(strstr(logbuf, "ps5: gpuhang golden db_debug set old=10 new=20000010 read_back=20000010\n"));
        for (k = 1; k < 8; k++) poll_at(300500 + 250 * k);                                          /* once: later samples read the GPU's state but write nothing */
        assert(DB_WRITES(w0) == 1 && count("ps5: gpuhang golden db_debug set") == 1 && count("ps5: gpuhang golden ge_priv") == 1);
        ps5_gpuhang_remove();                                                                      /* the register goes back to what Sony's init left */
        assert(mmio[0x260c] == 0x10 && DB_WRITES(w0) == 2 && strstr(logbuf, "ps5: gpuhang golden db_debug restored to 10 read_back=10\n"));
        db_writes = DB_WRITES(0);
        ps5_gpuhang_remove();                                                                      /* a second remove writes nothing */
        assert(DB_WRITES(0) == db_writes);

        /* Sony's init already set it: read, logged, never written, never restored */
        assert(ps5_gpuhang_install(&b) == 0);
        logbuf[0] = 0;
        mmio[0x260c] = 0x20000000u;
        w0 = nwlog;
        poll_at(310000);
        assert(strstr(logbuf, "ps5: gpuhang golden db_debug already has FORCE_MISS_IF_NOT_INFLIGHT\n") && DB_WRITES(w0) == 0);
        ps5_gpuhang_remove();
        assert(DB_WRITES(w0) == 0 && mmio[0x260c] == 0x20000000u);

        /* a register that ignores the write: reported, so not restored */
        assert(ps5_gpuhang_install(&b) == 0);
        logbuf[0] = 0;
        mmio[0x260c] = 0;
        ro_reg = 0x260cu;
        w0 = nwlog;
        poll_at(320000);
        assert(strstr(logbuf, "ps5: gpuhang golden db_debug set old=0 new=20000000 read_back=0 (not taken)\n") && DB_WRITES(w0) == 1);
        ps5_gpuhang_remove();
        assert(DB_WRITES(w0) == 1);
        ro_reg = 0xffffffffu;

        /* the register changed under us (someone else cleared our bit): the restore leaves it alone */
        assert(ps5_gpuhang_install(&b) == 0);
        mmio[0x260c] = 0x30;
        w0 = nwlog;
        poll_at(330000);
        assert(mmio[0x260c] == 0x20000030u);
        mmio[0x260c] = 0x40;
        ps5_gpuhang_remove();
        assert(mmio[0x260c] == 0x40 && DB_WRITES(w0) == 1);
#undef DB_WRITES
        ps5_gpuhang_set_golden(0);
        assert(ps5_gpuhang_install(&b) == 0);                                                      /* the sections below expect an installed poller */
    }

    /* 8b. while Sony's GPU reset sequence runs (u32 flag at text+0x38058a4) nothing is read or written, however long the GPU looks stuck; the samplers go on after it ends */
    {
        unsigned r0 = nreads, w0 = nwrites;

        put32(0x38058a4, 1);
        for (t = 400000; t < 410000; t += 250) poll_at(t);
        assert(nreads == r0 && nwrites == w0);
        sinkbuf[0] = 0;
        fake_now = MS(406000);
        assert(ps5_gpuhang_report(sink_stub) == 1 && strstr(sinkbuf, " mmio=0 grbm=0 ") && nreads == r0 && nwrites == w0);
        put32(0x38058a4, 0);
        poll_at(411000);
        assert(nreads > r0);
    }

    /* 9. remove stops the poller */
    ps5_gpuhang_remove();
    {
        unsigned r0 = nreads;
        poll_at(60000);
        assert(nreads == r0);
    }
    assert(lock_depth == 0 && lock_count > 100);                                                /* the wave walk locks once per slot, the kills and the DB_DEBUG sequences once each */
    printf("ps5_gpuhang_host ok\n");
    return 0;
}
