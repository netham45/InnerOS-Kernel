/* Reference side of the PS5 container permission test: runs the loader's REAL phase3_blob_validate() and the REAL
 * loader_segment_final_leaf() (loader option A, extracted from standalone-30-segment-permissions.patch) over a container
 * and prints the final leaf class of every 4 KiB page of the image as run-length records:
 *     "<first page> <count> <class>"   class: RX, RW, RO (read-only, no execute)
 * Host only; tests/ps5_blob_pack_host.py checks the runs against the core image layout. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "loader_segment_perms1060.inc"

int main(int argc, char **argv)
{
  FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
  uint8_t *data;
  long size;
  phase3_blob_view_t view;
  const uint64_t changed = 1ULL | FW1060_PAGE_WRITABLE | 0x123000ULL;
  const char *last = NULL;
  uint64_t start = 0, pages;
  if (!f || fseek(f, 0, SEEK_END) || (size = ftell(f)) < 0 || fseek(f, 0, SEEK_SET))
    return 2;
  data = malloc((size_t)size);
  if (!data || fread(data, 1, (size_t)size, f) != (size_t)size)
    return 2;
  if (phase3_blob_validate(data, (size_t)size, &view))
    return 3;
  pages = (view.header.image_size + 0xfff) / 0x1000;
  for (uint64_t page = 0; page < pages; ++page) {   /* code-block page 0 is the router page; image page p is index p + 1 */
    uint64_t final = loader_segment_final_leaf(&view, page + 1, changed);
    const char *cls = (final & FW1060_PAGE_WRITABLE) ? "RW" : (final & FW1060_PAGE_NX) ? "RO" : "RX";
    if (last && !strcmp(cls, last))
      continue;
    if (last)
      printf("%llu %llu %s\n", (unsigned long long)start, (unsigned long long)(page - start), last);
    last = cls;
    start = page;
  }
  if (last)
    printf("%llu %llu %s\n", (unsigned long long)start, (unsigned long long)(pages - start), last);
  return 0;
}
