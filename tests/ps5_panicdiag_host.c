/* Host test of core/target/ps5_diag/ps5_panicdiag.c: the 10.60 panic diagnostic on a fake kernel text (a flat array: kernel text is written directly).
 * Stock bytes here are copied from kernel_1060.bin by the Python harness's own check; the expected patched bytes are checked by DECODING them (jump targets), not by comparing with the table. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_fw_golden.h"
#include "../core/target/ps5_diag/ps5_panicdiag.h"
#include "../core/target/ps5_diag/ps5_panicdump.h"
#define PD_PAD_WANT_CODE 1
#include "../core/target/ps5_diag/ps5_panicdump_pad.inc"

#define IMAGE_BYTES 0x38b8000u
static uint8_t image[IMAGE_BYTES], snapshot[IMAGE_BYTES];
static char logbuf[1 << 16];
static unsigned syncs;
#undef assert
#define assert(x) do { if (!(x)) { fprintf(stderr, "%s:%d: assertion failed: %s\nlog:\n%s\n", __FILE__, __LINE__, #x, logbuf); abort(); } } while (0)

int lkl_printf(const char *fmt, ...) __attribute__((visibility("hidden")));
int lkl_printf(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(logbuf);
    int r;

    va_start(ap, fmt);
    r = vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);
    va_end(ap);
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
static unsigned sink_lines;
static void sink(const char *s, int n)
{
    size_t at = strlen(sinkbuf);

    assert(n > 0 && s[n - 1] == '\n' && at + (size_t)n < sizeof(sinkbuf));
    memcpy(sinkbuf + at, s, (size_t)n);
    sinkbuf[at + (size_t)n] = 0;
    sink_lines++;
}

static ps5_u64 fake_now;
static ps5_u64 clock_stub(void) { return fake_now; }

static void sync_stub(ps5_u64 text) { assert(text == (ps5_u64)(uintptr_t)image); ++syncs; }

/* ps5_panicdiag_install arms the panic dump and remove disarms it first; that module has its own test (ps5_panicdump_host.c), here it is replaced by counting stubs. */
static unsigned arms, disarms, leaves;
int ps5_panicdump_arm(const struct ps5_bases *b) { (void)b; ++arms; return 1; }
void ps5_panicdump_disarm(const struct ps5_bases *b) { (void)b; ++disarms; }
void ps5_panicdump_leave(void) { ++leaves; }

struct stock { uint32_t off; unsigned len; const char *hex; };
static const struct stock stocks[] = {
    { 0x80333f, 7, "e86ce4ffff0f0b" },
    { 0xaff5e0, 11, "554889e5beff0000005de9" },
    { 0x802be0, 13, "554889e541574156535089f3e8" },
    { 0x42ce46, 5, "e855838600" },
    { 0x802ffe, 5, "e85dfa2300" },
    { 0x8030c2, 5, "e85957adff" },
    { 0x8030cc, 5, "e8bf56adff" },
};

static void put_hex(uint32_t off, const char *hex)
{
    for (; hex[0] && hex[1]; hex += 2, off++) {
        unsigned v;
        sscanf(hex, "%2x", &v);
        image[off] = (uint8_t)v;
    }
}

static void fresh(void)
{
    unsigned i;
    memset(image, 0x90, sizeof(image));
    memset(image + 0x24030, 0xcc, 0x480);                      /* the stripped hole: landing pad + slot */
    memset(image + 0x38b4000, 0, 0x4000);                      /* panicstr, panic buffer, crash record, owner word */
    memset(image + 0x33e9000, 0, 0x1000);                      /* msgbuftrigger */
    for (i = 0; i < sizeof(stocks) / sizeof(stocks[0]); i++) put_hex(stocks[i].off, stocks[i].hex);
    logbuf[0] = 0;
    syncs = 0;
}

static int32_t rel32(uint32_t off) { int32_t v; memcpy(&v, image + off, 4); return v; }
static uint32_t jmp_target(uint32_t at, unsigned insn_len) { return (uint32_t)(at + insn_len + rel32(at + 1)); }

int main(void)
{
    struct ps5_bases b = { (ps5_u64)(uintptr_t)image, (ps5_u64)(uintptr_t)image };
    unsigned i;

    assert(ps5_fw_bind_golden() == 0);
    ps5_panicdiag_set_sync(sync_stub);
    ps5_panicdiag_set_clock(clock_stub);

    /* 1. install: patched bytes decode to the intended targets, everything else untouched, one sync pass at least */
    fresh();
    memcpy(snapshot, image, sizeof(image));
    assert(ps5_panicdiag_install(&b) == 0);
    assert(strstr(logbuf, "ps5: panicdiag: installed"));
    assert(syncs >= 1);
    assert(arms == 1);
    assert(image[0x802be0] == 0xe9 && jmp_target(0x802be0, 5) == 0x24030 && image[0x802be5] == 0x57);   /* P3 -> pad_vpanic; the tail of the 13 verified bytes is untouched */
    assert(image[0x42ce46] == 0xe8 && jmp_target(0x42ce46, 5) == 0x24038);          /* P4 -> pad_df */
    assert(image[0x80333f] == 0x50 && image[0x803340] == 0x9d && image[0x803341] == 0xe9 && jmp_target(0x803341, 5) == 0x802f98);   /* P1 -> the routine's epilogue */
    assert(image[0xaff5e0] == 0x55 && image[0xaff5e1] == 0x48);                      /* P2 is NOT installed: ps5_panicdump_set_mode owns it */
    {   /* N1-N3: the three ICC calls of 0x802f70 are five-byte nops */
        static const uint32_t nops[] = { 0x802ffe, 0x8030c2, 0x8030cc };
        for (i = 0; i < 3; i++)
            assert(!memcmp(image + nops[i], "\x0f\x1f\x44\x00\x00", 5));
    }
    assert(!memcmp(image + 0x24030, pd_pad_code, PD_PAD_CODE_LEN));                                                     /* the pad, byte for byte */
    assert(!memcmp(image + 0x240e0, "\0\0\0\0\0\0\0\0", 8) && image[0x240e8] == 0xcc);
    for (i = 0; i < IMAGE_BYTES; i++) {
        const int inside = (i >= 0x24030 && i < 0x240e8) || (i >= 0x80333f && i < 0x803346) || (i >= 0x802be0 && i < 0x802be5) || (i >= 0x42ce46 && i < 0x42ce4b) ||
                           (i >= 0x802ffe && i < 0x803003) || (i >= 0x8030c2 && i < 0x8030c7) || (i >= 0x8030cc && i < 0x8030d1);
        if (!inside) assert(image[i] == snapshot[i]);
    }
    {   /* P2 on request, read back, and back to stock */
        assert(ps5_panicdiag_set_stop_cpus(&b, 0) == 0 && image[0xaff5e0] == 0x31 && image[0xaff5e1] == 0xc0 && image[0xaff5e2] == 0xc3 && image[0xaff5e3] == 0xe5);
        assert(ps5_panicdiag_set_stop_cpus(&b, 0) == 0);
        assert(ps5_panicdiag_set_stop_cpus(&b, 1) == 0 && !memcmp(image + 0xaff5e0, "\x55\x48\x89\xe5\xbe\xff\x00\x00\x00\x5d\xe9", 11));
        image[0xaff5e0 + 6] ^= 1;
        assert(ps5_panicdiag_set_stop_cpus(&b, 0) == 2 && image[0xaff5e0] == 0x55);
        image[0xaff5e0 + 6] ^= 1;
    }

    /* 2. idempotent: the patched state is success and writes nothing */
    memcpy(snapshot, image, sizeof(image));
    logbuf[0] = 0; syncs = 0;
    assert(ps5_panicdiag_install(&b) == 0 && memcmp(snapshot, image, sizeof(image)) == 0 && syncs == 0);

    /* 3. the reader: silent until panicstr is set */
    logbuf[0] = 0;
    ps5_panicdiag_poll();
    assert(logbuf[0] == 0);
    {
        uint64_t ptr = 0xffffffff9d0b5060ULL;
        memcpy(image + 0x38b5170, &ptr, 8);
        strcpy((char *)image + 0x38b5060, "page fault\nwith\x01" "control");
        uint64_t rip = b.text + 0x42c000, rsp = 0xffffff8000001000ULL;
        memcpy(image + 0x38b5418, &rip, 8);
        memcpy(image + 0x38b53f8, &rsp, 8);
        fake_now = 1000;
        ps5_panicdiag_poll();
        assert(strstr(logbuf, "ps5: panicdiag: PANIC n=1 "));
        assert(strstr(logbuf, "PANIC n=1 msg[0]=\"page fault with control\""));     /* newline and control bytes become blanks */
        assert(strstr(logbuf, "rip=") && strstr(logbuf, "rsp=ffffff8000001000 "));   /* the site is on the FIRST line */
        assert(strstr(logbuf, "regs rip=") && strstr(logbuf, "rec+000 ") && strstr(logbuf, "text+42c000"));
        assert(image[0x33e9e38] == 1);                                   /* msgbuftrigger */
        {   /* rate limit: nothing between emissions, the next one after 80 ms of TSC; the panic text is chunked */
            logbuf[0] = 0;
            fake_now += 1000;
            ps5_panicdiag_poll();
            assert(logbuf[0] == 0);
            fake_now += 80ull * 1596000ull;
            memset(image + 0x38b5060, 'A', 230);
            image[0x38b5060 + 230] = 0;
            ps5_panicdiag_poll();
            assert(strstr(logbuf, "PANIC n=2 ") && strstr(logbuf, "msg[0]=") && strstr(logbuf, "msg[100]=") && strstr(logbuf, "msg[200]=") && strstr(logbuf, "rec+000 "));
        }
    }

    /* 4. remove restores the stock bytes exactly; the reader goes quiet; removing twice is fine */
    fresh();
    memcpy(snapshot, image, sizeof(image));
    assert(ps5_panicdiag_install(&b) == 0);
    assert(ps5_panicdiag_remove(&b) == 0);
    assert(memcmp(snapshot, image, sizeof(image)) == 0);
    assert(strstr(logbuf, "removed (stock bytes verified)") && disarms >= 1);
    assert(ps5_panicdiag_remove(&b) == 0 && memcmp(snapshot, image, sizeof(image)) == 0);
    {
        uint64_t ptr = 1;
        memcpy(image + 0x38b5170, &ptr, 8);
        logbuf[0] = 0;
        ps5_panicdiag_poll();
        assert(logbuf[0] == 0);
    }

    /* 5. a stock mismatch at any site writes NOTHING */
    {
        static const uint32_t bad[] = { 0x80333f + 2, 0x802be0 + 12, 0x42ce46 + 1, 0x802ffe + 4, 0x8030c2 + 2, 0x8030cc + 3, 0x24030 + 0xaf, 0x24030 + 0 };
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            fresh();
            image[bad[i]] ^= 0x55;
            memcpy(snapshot, image, sizeof(image));
            assert(ps5_panicdiag_install(&b) == 2);
            assert(memcmp(snapshot, image, sizeof(image)) == 0 && syncs == 0);
            assert(strstr(logbuf, "NOT installed"));
        }
    }

    /* 6. a mixed state (one site already patched, the rest stock) is refused untouched */
    fresh();
    memcpy(image + 0x802ffe, "\x0f\x1f\x44\x00\x00", 5);                                /* N1 already patched, everything else stock */
    memcpy(snapshot, image, sizeof(image));
    assert(ps5_panicdiag_install(&b) == 2 && memcmp(snapshot, image, sizeof(image)) == 0);
    assert(strstr(logbuf, "mixed"));

    /* 7. the crash report the pf heartbeat thread runs: silent on a quiet kernel, cheap, independent of the reader's panicstr trigger */
    fresh();
    sinkbuf[0] = 0; sink_lines = 0;
    assert(ps5_panicdiag_crash_report(sink) == 0);                      /* not installed: nothing, even with a record present */
    assert(ps5_panicdiag_install(&b) == 0);
    fake_now = 5000000;
    assert(ps5_panicdiag_crash_report(sink) == 0 && sink_lines == 0);   /* installed, quiet */
    {   /* a double fault: P4 parks before panic() sets panicstr, but Sony's record was written, so only the record hash differs (state 2) */
        uint64_t rip = b.text + 0x4f0a10, rsp = 0xffffff8000002000ULL, rbp = 0xffffff8000002040ULL, rax = 0x1234;
        memcpy(image + 0x38b5418, &rip, 8);
        memcpy(image + 0x38b53f8, &rsp, 8);
        memcpy(image + 0x38b5400, &rbp, 8);
        memcpy(image + 0x38b53d8, &rax, 8);
        assert(ps5_panicdiag_crash_report(sink) == 2);
        assert(strstr(sinkbuf, "pf core crash n=1 state=2 panicstr=0 owner=0 "));
        assert(strstr(sinkbuf, "pf core crash n=1 rip=") && strstr(sinkbuf, "rsp=ffffff8000002000 rbp=ffffff8000002040 rax=1234 "));
        assert(strstr(sinkbuf, "rip_text=4f0a10 "));                    /* the faulting rip as a kernel-text offset, ready to look up */
        assert(strstr(sinkbuf, "pf core crash n=1 rec+0 ") && strstr(sinkbuf, "pf core crash n=1 tx rec+"));
        assert(!strstr(sinkbuf, "msg["));                               /* no panic text without panicstr */
        assert(sink_lines >= 3 + 9);
        /* rate limit: nothing new until 20 ms of TSC, but the state is still reported (the heartbeat thread shortens its wait) */
        sinkbuf[0] = 0; sink_lines = 0;
        fake_now += 1000;
        assert(ps5_panicdiag_crash_report(sink) == 2 && sink_lines == 0);
        fake_now += 20ull * 1596000ull;
        assert(ps5_panicdiag_crash_report(sink) == 2 && strstr(sinkbuf, "pf core crash n=2 state=2 "));
        assert(strstr(sinkbuf, "pf core crash n=2 rec+0 "));            /* the first three emissions dump the whole record */
    }
    {   /* a panic with text, a quote in it, and the owner word held */
        uint64_t ptr = 0xffffffff9d0b5060ULL, owner = 3;
        memcpy(image + 0x38b5170, &ptr, 8);
        memcpy(image + 0x38b62e0, &owner, 8);
        strcpy((char *)image + 0x38b5060, "Fatal trap 9: \"general protection\" while in kernel mode");
        fake_now += 20ull * 1596000ull;
        sinkbuf[0] = 0; sink_lines = 0;
        assert(ps5_panicdiag_crash_report(sink) == 7);
        assert(strstr(sinkbuf, "state=7 "));
        assert(strstr(sinkbuf, "msg[0]=\"Fatal trap 9:  general protection  while in kernel mode\""));
        assert(strstr(sinkbuf, "pf core crash n=3 rec+0 "));            /* the third emission still dumps the record */
        fake_now += 20ull * 1596000ull;
        sinkbuf[0] = 0; sink_lines = 0;
        assert(ps5_panicdiag_crash_report(sink) == 7 && strstr(sinkbuf, "n=4 state=7 ") && !strstr(sinkbuf, "rec+0 "));   /* from the fourth on: registers and text only */
    }
    /* a newer core's patches survive the older one leaving, which reads nothing any more */
    memcpy(snapshot, image, sizeof(image));
    ps5_panicdiag_leave(&b);
    ps5_panicdiag_leave(&b);
    assert(leaves == 1 && memcmp(snapshot, image, sizeof(image)) == 0);
    /* after remove the detector is silent again */
    assert(ps5_panicdiag_remove(&b) == 0);
    sinkbuf[0] = 0; sink_lines = 0;
    fake_now += 100ull * 1596000ull;
    assert(ps5_panicdiag_crash_report(sink) == 0 && sink_lines == 0);
    /* a re-install baselines the record again: an old record is not a new crash */
    fresh();
    {
        uint64_t stale = 0x1111;
        memcpy(image + 0x38b5418, &stale, 8);
    }
    assert(ps5_panicdiag_install(&b) == 0 && ps5_panicdiag_crash_report(sink) == 0);

    printf("ps5_panicdiag_host ok\n");
    return 0;
}
