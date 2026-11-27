/* Host check of the interface module's FINI op (loader patch 60): linked against the REAL freestanding module object. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct iface_context { uint32_t abi_version, size; uint64_t generation, module_base, image_size, allowed_operations; };
int iface_dispatch(struct iface_context *, unsigned, void *, const uint64_t *);
int main(void)
{
  uint64_t td[0x600 / 8], uap[8] = {3, 0, 0, 0, 0, 0, 0, 0};
  struct iface_context ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.abi_version = 1;
  ctx.size = sizeof(ctx);
  ctx.generation = 0x0000000300000001ULL;
  memset(td, 0xff, sizeof(td));
  if (iface_dispatch(&ctx, 3, td, uap) != 0 || td[0x408 / 8] != 0x0301060a1fULL || td[0x410 / 8] != 0) return 1;
  uap[0] = 2;
  if (iface_dispatch(&ctx, 3, td, uap) != 22) return 2;
  uap[0] = 3;
  if (iface_dispatch(&ctx, 4, td, uap) != 22) return 3;
  ctx.generation ^= 1;
  if (iface_dispatch(&ctx, 3, td, uap) != 22) return 4;
  puts("iface-fini-host: PASS");
  return 0;
}
