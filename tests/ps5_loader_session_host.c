/* Host test of the session-mode config grammar (loader patch 70): the REAL session_parse(). Exact one-line grammar,
 * lowercase hex digest, no trailing or leading junk, bounded size; every malformed variant is refused. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "loader_session1060.h"

static const char hex[] = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";

static int parse(const char *text, session_t *s)
{
  return session_parse(text, strlen(text), s);
}

int main(void)
{
  session_t s;
  char line[400];
  uint8_t digest[32];
  for (unsigned i = 0; i < 32; ++i)
    digest[i] = (uint8_t)(i < 16 ? i * 0x11 : (i - 16) * 0x11);
  snprintf(line, sizeof(line), "mode=iface digest=%s\n", hex);
  assert(!parse(line, &s) && s.mode == SESSION_IFACE && !s.stage_none && !memcmp(s.digest, digest, 32));
  for (int stage = 0; stage <= 3; ++stage) {
    snprintf(line, sizeof(line), "mode=core stage=%d digest=%s\n", stage, hex);
    assert(!parse(line, &s) && s.mode == SESSION_CORE && s.stage == (uint32_t)stage && s.arg == (uint32_t)stage && !s.stage_none);
  }
  /* stage 3 options: raw rdx = stage | mib << 8 | keep << 24 */
  snprintf(line, sizeof(line), "mode=core stage=3 mib=512 keep=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.stage == 3 && s.arg == (3u | (512u << 8) | (1u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=3 mib=512 keep=1 cpus=all digest=%s\n", hex);
  assert(!parse(line, &s) && s.stage == 3 && s.arg == (3ull | (512ull << 8) | (1ull << 20) | (1ull << 36)));
  snprintf(line, sizeof(line), "mode=core stage=4 cpus=game digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == 4u);
  snprintf(line, sizeof(line), "mode=core stage=3 cpus=all pdump=11 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (3ull | (1ull << 36) | (11ull << 48)));
  snprintf(line, sizeof(line), "mode=core stage=4 pdump=255 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (4ull | (255ull << 48)));
  snprintf(line, sizeof(line), "mode=core stage=3 pdump=256 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=2 prepare=1 pdump=3 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (2ull | (1ull << 29) | (3ull << 48)));
  snprintf(line, sizeof(line), "mode=core stage=2 pdump= digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=2 cpus=all digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=3 cpus=13 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=2 memsurvey=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.stage == 2 && s.arg == (2u | (2u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=3 mib=32 keep=1 memsurvey=1 dmemwalk=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (3u | (32u << 8) | (7u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=2 memself=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (2u | (8u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=3 mib=64 memproj=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (3u | (64u << 8) | (16u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=3 mib=64 linger=1 route=1 attach=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (3u | (64u << 8) | (0xe0u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=3 mib=64 keep=1 attach=1 bind=1 prepare=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (3u | (64u << 8) | (0x381u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=4 mib=64 noreap=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (4u | (64u << 8) | (0x400u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=3 mib=64 memproj=1 ramtest=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (3u | (64u << 8) | (0x810u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=2 blkprobe=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (2u | (0x400u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=2 ramtest=1 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (2u | (0x800u << 20)));
  snprintf(line, sizeof(line), "mode=core stage=5 mib=4095 digest=%s\n", hex);
  assert(!parse(line, &s) && s.stage == 5 && s.arg == (5u | (4095u << 8)));
  snprintf(line, sizeof(line), "mode=core stage=3 mib=4096 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=6 rung=100 digest=%s\n", hex);
  assert(!parse(line, &s) && s.stage == 6 && s.arg == (6u | (100u << 8)));
  snprintf(line, sizeof(line), "mode=core stage=5 rung=100 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=7 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=3 memsurvey=2 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=3 keep=0 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == 3u);
  snprintf(line, sizeof(line), "mode=core stage=3 mib=4097 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=3 keep=2 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=4 mib=64 digest=%s\n", hex);
  assert(!parse(line, &s) && s.stage == 4 && s.arg == (4u | (64u << 8)));
  snprintf(line, sizeof(line), "mode=core stage=8 digest=%s\n", hex);
  assert(parse(line, &s));
  snprintf(line, sizeof(line), "mode=core stage=none digest=%s\n", hex);
  assert(!parse(line, &s) && s.mode == SESSION_CORE && s.stage_none && s.stage == 0);
  assert(!parse("mode=end\n", &s) && s.mode == SESSION_END);
  /* core driver syscalls: `drv=<call>.<op>.<buf>[.<hex>]` items joined by '/', at most four */
  snprintf(line, sizeof(line), "mode=core stage=2 attach=1 drv=210.4.32.20000000/210.12.56.38000000 digest=%s\n", hex);
  assert(!parse(line, &s) && s.arg == (2u | (0x80u << 20)) && s.drv_n == 2 && s.drv[0].call == 210 && s.drv[0].op == 4 && s.drv[0].buf_len == 32 &&
         s.drv[0].init_len == 4 && s.drv[0].init[0] == 0x20 && s.drv[1].op == 12 && s.drv[1].buf_len == 56 && s.drv[1].init[0] == 0x38);
  snprintf(line, sizeof(line), "mode=core stage=3 drv=210.15.0/20.0.8/210.1.1/923.65535.4096 digest=%s\n", hex);
  assert(!parse(line, &s) && s.drv_n == 4 && s.drv[3].call == 923 && s.drv[3].op == 65535 && s.drv[3].buf_len == 4096);
  {
    const char *bad_drv[] = {
      "mode=core stage=2 drv= digest=%s\n", "mode=core stage=2 drv=0.4.32 digest=%s\n", "mode=core stage=2 drv=924.4.32 digest=%s\n",
      "mode=core stage=2 drv=210.65536.32 digest=%s\n", "mode=core stage=2 drv=210.4.4097 digest=%s\n", "mode=core stage=2 drv=210.4 digest=%s\n",
      "mode=core stage=2 drv=210.4.4.2000000000 digest=%s\n", "mode=core stage=2 drv=210.4.4.2 digest=%s\n", "mode=core stage=2 drv=210.4.4. digest=%s\n",
      "mode=core stage=2 drv=210.4.4.2G digest=%s\n", "mode=core stage=2 drv=210.4.32/ digest=%s\n", "mode=core stage=2 drv=210.4.32//210.4.32 digest=%s\n",
      "mode=core stage=2 drv=1.1.1/1.1.1/1.1.1/1.1.1/1.1.1 digest=%s\n", "mode=core stage=2 drv=210.4.32 drv=210.4.32 digest=%s\n",
      "mode=core stage=none drv=210.4.32 digest=%s\n", "mode=core stage=2  drv=210.4.32 digest=%s\n", "mode=core stage=2 drv=210.4.32  digest=%s\n",
    };
    for (unsigned i = 0; i < sizeof(bad_drv) / sizeof(bad_drv[0]); ++i) {
      char text[400];
      snprintf(text, sizeof(text), bad_drv[i], hex);
      assert(parse(text, &s));
    }
  }
  /* sys step: one raw syscall from the resident process */
  snprintf(line, sizeof(line), "mode=sys call=210 op=4 buf=32 init=20000000 digest=%s\n", hex);
  assert(!parse(line, &s) && s.mode == SESSION_SYS && s.call == 210 && s.op == 4 && s.buf_len == 32 && s.init_len == 4 &&
         s.init[0] == 0x20 && s.init[1] == 0 && !memcmp(s.digest, digest, 32));
  snprintf(line, sizeof(line), "mode=sys call=923 op=65535 buf=0 digest=%s\n", hex);
  assert(!parse(line, &s) && s.call == 923 && s.op == 65535 && s.buf_len == 0 && s.init_len == 0);
  {
    const char *bad_sys[] = {
      "mode=sys call=0 op=1 buf=1 digest=%s\n", "mode=sys call=924 op=1 buf=1 digest=%s\n", "mode=sys call=210 op=65536 buf=1 digest=%s\n",
      "mode=sys call=210 op=1 buf=4097 digest=%s\n", "mode=sys call=210 op=1 buf=1 init=2 digest=%s\n", "mode=sys call=210 op=1 buf=1 init=2000 digest=%s\n",
      "mode=sys call=210 op=1 buf=1 init= digest=%s\n", "mode=sys call=210 op=1 buf=1 init=2G digest=%s\n", "mode=sys call=210 op=1 buf=1 init=2A digest=%s\n",
      "mode=sys call=210 op=1 digest=%s\n", "mode=sys call=210 buf=1 digest=%s\n", "mode=sys call=210 op=1 buf=1  digest=%s\n",
      "mode=sys call= op=1 buf=1 digest=%s\n", "mode=sys call=12345 op=1 buf=1 digest=%s\n", "mode=sys call=210 op=1 buf=-1 digest=%s\n",
    };
    for (unsigned i = 0; i < sizeof(bad_sys) / sizeof(bad_sys[0]); ++i) {
      char text[400];
      snprintf(text, sizeof(text), bad_sys[i], hex);
      assert(parse(text, &s));
    }
    {   /* init longer than the 64-byte bound: 65 bytes into buf=100 */
      char text[512] = "mode=sys call=210 op=1 buf=100 init=";
      for (int i = 0; i < 65; ++i) strcat(text, "ab");
      strcat(text, " digest="); strcat(text, hex); strcat(text, "\n");
      assert(parse(text, &s));
    }
  }
  /* malformed */
  const char *bad[] = {
    "", "\n", "mode=iface\n", "mode=hello digest=%s\n", "mode=iface  digest=%s\n", "mode=iface digest=%s",
    "mode=iface digest=%s\n\n", "mode=iface digest=%s \n", " mode=iface digest=%s\n", "MODE=iface digest=%s\n",
    "mode=core stage=7 digest=%s\n", "mode=core stage=-1 digest=%s\n", "mode=core stage=01 digest=%s\n",
    "mode=core stage= digest=%s\n", "mode=core digest=%s\n", "mode=core stage=1  digest=%s\n",
    "mode=core stage=None digest=%s\n", "mode=core stage=1digest=%s\n", "mode=iface stage=1 digest=%s\n",
    "mode=iface digest=%s\r\n", "mode=end", "mode=end\n\n", "mode=end \n", "mode=end digest=%s\n", "mode=End\n", "mode=iface digest=%s\nmode=core stage=0 digest=%s\n",
  };
  for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
    snprintf(line, sizeof(line), bad[i], hex, hex);
    assert(parse(line, &s) && "malformed config accepted");
  }
  /* digest variants */
  char shortd[] = "mode=iface digest=00112233445566778899aabbccddeeff00112233445566778899aabbccddeef\n";
  char upper[] = "mode=iface digest=00112233445566778899AABBCCDDEEFF00112233445566778899aabbccddeeff\n";
  char nonhex[] = "mode=iface digest=g0112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n";
  char longd[300];
  snprintf(longd, sizeof(longd), "mode=iface digest=%s00\n", hex);
  assert(parse(shortd, &s) && parse(upper, &s) && parse(nonhex, &s) && parse(longd, &s));
  /* embedded NUL and control bytes */
  snprintf(line, sizeof(line), "mode=iface digest=%s\n", hex);
  line[5] = '\0';
  assert(session_parse(line, strlen("mode=iface digest=") + 65, &s));
  snprintf(line, sizeof(line), "mode=iface digest=%s\n", hex);
  line[10] = '\t';
  assert(session_parse(line, strlen(line), &s));
  /* size bound and null pointer */
  assert(session_parse(NULL, 10, &s));
  memset(line, 'a', 299);
  line[299] = '\n';
  assert(session_parse(line, 300, &s));
  /* no prefix of a valid line is accepted */
  snprintf(line, sizeof(line), "mode=core stage=2 digest=%s\n", hex);
  for (size_t n = 0; n < strlen(line); ++n)
    assert(session_parse(line, n, &s));
  printf("session-host: PASS\n");
  return 0;
}
