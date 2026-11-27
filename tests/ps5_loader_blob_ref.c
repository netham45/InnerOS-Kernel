/* Reference side of the loader blob validator cross-check: runs the loader's REAL phase3_blob_validate() and
 * phase3_prealloc_layout() on a file. Host only; tests/ps5_loader_deploy_host.py compares ps5/loader_blob.py. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "phase3_module1060.h"
#include "phase2_router1060.h"

int main(int argc, char **argv)
{
  FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
  uint8_t *data;
  long size;
  phase3_blob_view_t view;
  uint64_t code = 0, state = 0, pages = 0;
  size_t journal = 0;
  int result;
  if (!f || fseek(f, 0, SEEK_END) || (size = ftell(f)) < 0 || fseek(f, 0, SEEK_SET))
    return 2;
  data = malloc((size_t)size ? (size_t)size : 1);
  if (!data || fread(data, 1, (size_t)size, f) != (size_t)size)
    return 2;
  result = phase3_blob_validate(data, (size_t)size, &view);
  if (!result && phase3_prealloc_layout(view.header.image_size, &code, &state, &pages, &journal))
    return 3;
  printf("%d %llu %llu %llu %zu\n", result, (unsigned long long)code, (unsigned long long)state,
         (unsigned long long)pages, journal);
  return 0;
}
