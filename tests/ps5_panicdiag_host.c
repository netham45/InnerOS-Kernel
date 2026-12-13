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

static ps5_u64 fake_now;
static ps5_u64 clock_stub(void) { return fake_now; }

static void sync_stub(ps5_u64 text) { assert(text == (ps5_u64)(uintptr_t)image); ++syncs; }

struct stock { uint32_t off; unsigned len; const char *hex; };
static const struct stock stocks[] = {
    { 0x80333f, 7, "e86ce4ffff0f0b" },
    { 0xaff5e0, 11, "554889e5beff0000005de9" },
    { 0x802be0, 13, "554889e541574156535089f3e8" },
    { 0x42ce46, 5, "e855838600" },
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
    memset(image + 0x24230, 0xcc, 0x80);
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
    assert(image[0x802be0] == 0xe9 && jmp_target(0x802be0, 5) == 0x24230);          /* P3 -> PARK */
    assert(image[0x42ce46] == 0xe8 && jmp_target(0x42ce46, 5) == 0x24260);          /* P4 -> DFPARK */
    assert(image[0x80333f] == 0x50 && image[0x803340] == 0x9d && image[0x803341] == 0xe9 && jmp_target(0x803341, 5) == 0x802f98);   /* P1 -> the routine's epilogue */
    assert(image[0xaff5e0] == 0x31 && image[0xaff5e1] == 0xc0 && image[0xaff5e2] == 0xc3 && image[0xaff5e3] == 0xe5);                 /* P2 xor eax,eax; ret, stock tail kept */
    assert(image[0x24230] == 0x31 && image[0x24231] == 0xc0 && image[0x24232] == 0x48 && image[0x24233] == 0x89 && image[0x24234] == 0x05);
    {   /* the park stub clears the dump-owner word: rip-relative store to 0x38b62e0 */
        int32_t disp = rel32(0x24235);
        assert((uint32_t)(0x24230 + 2 + 7 + disp) == 0x38b62e0);
    }
    assert(image[0x24239] == 0xfb && image[0x2423a] == 0xf4 && image[0x2423b] == 0xeb && image[0x2423c] == 0xfd);       /* sti; hlt; jmp .-1 */
    assert(image[0x24260] == 0xfa && image[0x24261] == 0xf4 && image[0x24262] == 0xeb && image[0x24263] == 0xfd);                       /* cli; hlt; jmp .-1 */
    for (i = 0; i < IMAGE_BYTES; i++) {
        const int inside = (i >= 0x24230 && i < 0x2423d) || (i >= 0x24260 && i < 0x24264) || (i >= 0x80333f && i < 0x803346) || (i >= 0xaff5e0 && i < 0xaff5e3) ||
                           (i >= 0x802be0 && i < 0x802be5) || (i >= 0x42ce46 && i < 0x42ce4b);
        if (!inside) assert(image[i] == snapshot[i]);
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
    assert(strstr(logbuf, "removed (stock bytes verified)"));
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
        static const uint32_t bad[] = { 0x80333f + 2, 0xaff5e0 + 4, 0x802be0 + 12, 0x42ce46 + 1, 0x24230 + 0x1f, 0x24260 + 0x1f };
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
    image[0xaff5e0] = 0x31; image[0xaff5e1] = 0xc0; image[0xaff5e2] = 0xc3;
    memcpy(snapshot, image, sizeof(image));
    assert(ps5_panicdiag_install(&b) == 2 && memcmp(snapshot, image, sizeof(image)) == 0);
    assert(strstr(logbuf, "mixed"));

    printf("ps5_panicdiag_host ok\n");
    return 0;
}
