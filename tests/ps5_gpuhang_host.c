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

/* register file: a wave slot table keyed by (gfx_index, wave) */
#define R_GFX_INDEX 0xc200u
#define R_SQ_IND_INDEX 0x2378u
#define R_SQ_IND_DATA 0x2379u
#define R_GRBM_STATUS 0x2004u
#define R_IB1_OFF 0xc092u

static uint64_t fake_now;
static uint64_t clock_stub(void) { return fake_now; }

static unsigned reads_outside, writes_outside, nreads, nwrites;
static uint32_t gfx_index = 0xe0000000u;
struct wslot { uint32_t gi, wave; uint32_t reg[0x300]; };
static struct wslot slots[16];
static unsigned nslots;
static int catch_all;                                         /* every wave slot of every unit holds the first template wave, with a full-width state */
#define WRITE_LOG 8192
static struct { uint32_t reg, v; } wlog[WRITE_LOG];
static unsigned nwlog;

static int in_mmio(uint64_t va) { return va >= (uint64_t)(uintptr_t)mmio && va + 4 <= (uint64_t)(uintptr_t)mmio + sizeof(mmio) && (va & 3) == 0; }

static uint32_t rd_stub(uint64_t va)
{
    uint32_t reg;
    nreads++;
    if (!in_mmio(va)) { reads_outside++; return 0xffffffffu; }
    reg = (uint32_t)((va - (uint64_t)(uintptr_t)mmio) / 4);
    if (reg == R_SQ_IND_DATA) {
        uint32_t idx = mmio[R_SQ_IND_INDEX], wave = idx & 0x1f, r = idx >> 16, i;
        if (catch_all && r < 0x300) return slots[0].reg[r];
        for (i = 0; i < nslots; i++)
            if (slots[i].gi == gfx_index && slots[i].wave == wave && r < 0x300)
                return slots[i].reg[r];
        return 0;
    }
    return mmio[reg];
}

static void wr_stub(uint64_t va, uint32_t v)
{
    uint32_t reg;
    nwrites++;
    if (!in_mmio(va)) { writes_outside++; return; }
    reg = (uint32_t)((va - (uint64_t)(uintptr_t)mmio) / 4);
    if (reg == R_GFX_INDEX) gfx_index = v;
    assert(nwlog < WRITE_LOG);
    wlog[nwlog].reg = reg; wlog[nwlog].v = v; nwlog++;
    mmio[reg] = v;
}

static void add_wave(uint32_t gi, uint32_t wave, uint32_t status, uint64_t pc, uint64_t exec)
{
    struct wslot *s = &slots[nslots++];
    memset(s, 0, sizeof(*s));
    s->gi = gi; s->wave = wave;
    s->reg[0x102] = status; s->reg[0x108] = (uint32_t)pc; s->reg[0x109] = (uint32_t)(pc >> 32);
    s->reg[0x27e] = (uint32_t)exec; s->reg[0x27f] = (uint32_t)(exec >> 32);
    s->reg[0x117] = 0x1100 | wave; s->reg[0x118] = 0x20; s->reg[0x103] = 0x7; s->reg[0x107] = 0x5; s->reg[0x10d] = 0x9; s->reg[0x10a] = 0xbf8c0000; s->reg[0x27c] = 0x1234;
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
    for (t = 40250; t < 41500; t += 250) poll_at(t);                                             /* 1.25 s */
    assert(count("ps5: gpuhang") == 1);
    poll_at(41500);                                                                              /* exactly 1.5 s */
    assert(count("ps5: gpuhang regs") == 5 && count("ps5: gpuhang done n=1 ") == 1);
    assert(count("ps5: gpuhang wave ") == 2);
    assert(strstr(logbuf, "ps5: gpuhang wave se=0 sa=0 inst=0 w=3 status=10000 pc=0x800123456 exec=ffffffffffffffff hw1=1103 hw2=20 trapsts=7 ib_sts=5 ib_dbg1=9 inst_dw0=bf8c0000 m0=1234\n"));
    assert(strstr(logbuf, "ps5: gpuhang wave se=1 sa=1 inst=19 w=19 status=2001 pc=0xdeadbeef0 exec=ffff hw1=1113 hw2=20 "));
    assert(strstr(logbuf, "ps5: gpuhang done n=1 slots=1600 nonzero=3 live=2 printed=2\n"));
    assert(strstr(logbuf, "ps5: gpuhang regs n=1 unchanged_ms=1500 grbm=80001234 "));
    assert(strstr(logbuf, "ps5: gpuhang regs ib1=0:0 bufsz=0 off=4d "));
    assert(strstr(logbuf, "ps5: gpuhang regs gcvm_fault_status=0 addr=0:0 cntl=0\n"));
    /* wave order in the log: se0 first */
    assert(strstr(logbuf, "se=0 sa=0 inst=0") < strstr(logbuf, "se=1 sa=1 inst=19"));

    /* select/restore order: the first write selects se0/sa0/inst0, the sequence of selects is se-major, sa, wgp, simd (inst = wgp<<2|simd), the last write restores broadcast */
    {
        unsigned seen = 0;
        uint32_t expect[2 * 2 * 5 * 4], e = 0;
        uint32_t se, sa, wgp, simd;
        for (se = 0; se < 2; se++) for (sa = 0; sa < 2; sa++) for (wgp = 0; wgp < 5; wgp++) for (simd = 0; simd < 4; simd++) expect[e++] = (se << 16) | (sa << 8) | (wgp << 2) | simd;
        for (i = 0; i < nwlog; i++)
            if (wlog[i].reg == R_GFX_INDEX && wlog[i].v != 0xe0000000u) { assert(seen < 80 && wlog[i].v == expect[seen]); seen++; }
        assert(seen == 80);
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

    /* 9. remove stops the poller */
    ps5_gpuhang_remove();
    {
        unsigned r0 = nreads;
        poll_at(60000);
        assert(nreads == r0);
    }
    printf("ps5_gpuhang_host ok\n");
    return 0;
}
