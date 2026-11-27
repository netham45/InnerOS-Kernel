/* stdin -> session_parse(): prints `ok iface|core <stage|none> <digest hex>` or `bad`. Used by the Python cross-check. */
#include <stdio.h>
#include <string.h>
#include "loader_session1060.h"

int main(void)
{
  static char text[1024];
  size_t length = fread(text, 1, sizeof(text), stdin);
  session_t s;
  if (session_parse(text, length, &s)) {
    puts("bad");
    return 0;
  }
  if (s.mode == SESSION_END) {
    puts("ok end - -");
    return 0;
  }
  if (s.mode == SESSION_SYS) {
    printf("ok sys - ");
    for (unsigned i = 0; i < 32; ++i) printf("%02x", s.digest[i]);
    printf(" %u %u %u %u\n", s.call, s.op, s.buf_len, s.init_len);
    return 0;
  }
  printf("ok %s ", s.mode == SESSION_IFACE ? "iface" : "core");
  if (s.mode == SESSION_IFACE) printf("- ");
  else if (s.stage_none) printf("none ");
  else printf("%u ", s.stage);
  for (unsigned i = 0; i < 32; ++i) printf("%02x", s.digest[i]);
  if (s.mode == SESSION_CORE) {
    printf(" drv=%u", s.drv_n);
    for (unsigned i = 0; i < s.drv_n; ++i) printf(" %u.%u.%u.%u", s.drv[i].call, s.drv[i].op, s.drv[i].buf_len, s.drv[i].init_len);
  }
  puts("");
  return 0;
}
