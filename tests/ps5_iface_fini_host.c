/* Host FINI gate against the real RX module, bound to the golden §7 table. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "../ps5/fw/table/ps5_fw_table.h"
extern const uint8_t ps5_iface_fw_blob[];
struct iface_context { uint32_t abi_version, size; uint64_t generation, module_base, image_size, allowed_operations; };
int iface_dispatch(struct iface_context *, unsigned, void *, const uint64_t *);
int iface_init(struct iface_context *, uintptr_t, void *);
int main(void)
{
  uint64_t td[0x600 / 8], uap[8] = {3, 0, 0, 0, 0, 0, 0, 0};
  if (iface_init(&(struct iface_context){.abi_version = 1,
                  .size = sizeof(struct iface_context),
                  .generation = 0x0000000300000001ULL}, 0, td) != 22)
    return 9; /* Unfilled module images must refuse before any 504. */
  struct iface_context ctx;
  const char *path = getenv("PS5_FW_GOLDEN_TABLE");
  FILE *golden = path ? fopen(path, "rb") : NULL;
  uint32_t length;
  size_t capacity = (PS5_FW_TABLE_BYTES_MAX + 4095u) & ~4095u;
  if (!golden || mprotect((void *)ps5_iface_fw_blob, capacity,
                         PROT_READ | PROT_WRITE | PROT_EXEC)) return 5;
  if (fread((void *)ps5_iface_fw_blob, 1, capacity, golden) == 0 ||
      ferror(golden)) return 6;
  fclose(golden);
  length = ps5_fw_le32(ps5_iface_fw_blob + 12);
  if (length > capacity || ps5_fw_table_validate(ps5_iface_fw_blob, length) ||
      mprotect((void *)ps5_iface_fw_blob, capacity, PROT_READ | PROT_EXEC))
    return 7;
  memset(&ctx, 0, sizeof(ctx));
  ctx.abi_version = 1;
  ctx.size = sizeof(ctx);
  ctx.generation = 0x0000000300000001ULL;
  if (iface_init(&ctx, 0, td)) return 8;
  memset(td, 0xff, sizeof(td));
  size_t retval = (size_t)ps5_fw_table_scalar(ps5_iface_fw_blob,
                                               PS5_FW_KABI_OFFSET_THREAD_TD_RETVAL);
  if (iface_dispatch(&ctx, 3, td, uap) != 0 ||
      td[retval / 8] != 0x0301060a1fULL || td[retval / 8 + 1] != 0) return 1;
  uap[0] = 2;
  if (iface_dispatch(&ctx, 3, td, uap) != 22) return 2;
  uap[0] = 3;
  if (iface_dispatch(&ctx, 4, td, uap) != 22) return 3;
  ctx.generation ^= 1;
  if (iface_dispatch(&ctx, 3, td, uap) != 22) return 4;
  puts("iface-fini-host: PASS");
  return 0;
}
