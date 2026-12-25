/* The interface-test mode is never entered by the release's `mode=core` requests. */
#ifndef PS5_LOADER_SIM_IFACE_H
#define PS5_LOADER_SIM_IFACE_H
#include <stdint.h>
#include "phase3_module1060.h"
#define IFACE_CLONE_EXTENSION_MAGIC 0ULL
struct iface_clone_extension_v1 { uint64_t magic, owner, sendsig_original, reserved[5]; };
static int iface_run(int client, phase3_module_state_t *m, uint64_t ma, uint64_t cv, uint64_t ct, uint64_t vector_size, uint64_t table_size)
{
  (void)client; (void)m; (void)ma; (void)cv; (void)ct; (void)vector_size; (void)table_size;
  return -1;
}
#endif
