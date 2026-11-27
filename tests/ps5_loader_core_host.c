/* Host stand-in for loader patch 40 (core mode): compiles the REAL loader_core_mode1060.inc (ring read-out, data-base
 * check, status-word decoding) against a fake retained image and speaks the real ack protocol to the real collector.
 * No PS5 contact.
 * usage: ps5_loader_core_host MODE   MODE = ok | badmagic | bounds | big | copyfail | datafail
 * Image layout: 64 KiB; header at 0 (magic +0, log_off +0xc0, log_size +0xc8); ring byte i = (i*7+3)&0xff.
 * Fake data page values: hz=1000, mp_ncpus=16, ticks=0x1234567. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define PHASE3_ACK_CHANNEL 1
#define PHASE3_CORE_MODE 1
#define KERNEL_ADDRESS_TEXT_BASE 0xffffffff80000000ULL
#define KERNEL_ADDRESS_DATA_BASE 0xffffffff81000000ULL
#include "phase3_module1060.h"
#include "loader_ack_channel1060.inc"

static uint8_t image[0x10000];
static unsigned fail_after = ~0u, copies;
static int data_fail;

int kernel_copyout(uint64_t address, void *destination, size_t length)
{
  uint64_t base = (uint64_t)(uintptr_t)image;
  if (address >= KERNEL_ADDRESS_DATA_BASE && address < KERNEL_ADDRESS_DATA_BASE + 0x4000000ULL && length == 4) {
    uint32_t value;
    switch (address - KERNEL_ADDRESS_DATA_BASE) {
    case 0x37a4030: if (data_fail) return -1; value = 1000; break;
    case 0x3b73d1c: value = 16; break;
    case 0x3c4b1b8: value = 0x1234567; break;
    default: return -1;
    }
    memcpy(destination, &value, 4);
    return 0;
  }
  if (++copies > fail_after || address < base || address - base + length > sizeof(image))
    return -1;
  memcpy(destination, image + (address - base), length);
  return 0;
}

#include "loader_core_mode1060.inc"

int main(int argc, char **argv)
{
  const char *mode = argc > 1 ? argv[1] : "ok";
  uint64_t magic = CORE_HDR_MAGIC, log_off = 0x1000, log_size = 0x2400;
  int client = loader_ack_open();
  g_loader_ack_client = client;
  /* status word decoding (pure) */
  assert(core_status_ok(0x5035000000000000ULL | (2ULL << 40) | (2ULL << 32) | (2ULL << 24), 2));
  assert(core_status_ok(0x5035000000000000ULL | (2ULL << 40), 0));
  assert(!core_status_ok(0x5035000000000000ULL | (2ULL << 40) | (1ULL << 32) | (2ULL << 24), 2));   /* not completed */
  assert(!core_status_ok(0x5035000000000000ULL | (2ULL << 32) | (2ULL << 24) | 0x1234, 2));          /* failure code */
  assert(!core_status_ok(0x5036000000000000ULL | (2ULL << 32) | (2ULL << 24), 2));                   /* wrong tag */
  assert(!core_status_ok(0, 0));
  assert(CORE_ARG_MAGIC == 0x3145524f434c4b4cULL && !memcmp("LKLCORE1", &(uint64_t){CORE_ARG_MAGIC}, 8));
  if (client < 0)
    return 20;
  for (size_t i = 0; i < sizeof(image); ++i)
    image[i] = (uint8_t)((i * 7 + 3) & 0xff);
  memset(image, 0xaa, CORE_HDR_BYTES);
  if (!strcmp(mode, "badmagic")) magic = 0x1234;
  if (!strcmp(mode, "bounds")) log_off = 0xfff0;
  if (!strcmp(mode, "big")) log_size = CORE_RING_MAX + 1;
  if (!strcmp(mode, "copyfail")) fail_after = 4; /* locate, header, 2 chunks ok; the 3rd chunk copy fails */
  if (!strcmp(mode, "datafail")) data_fail = 1;
  memcpy(image + CORE_HDR_MAGIC_OFFSET, &magic, 8);
  memcpy(image + CORE_HDR_LOG_OFF_OFFSET, &log_off, 8);
  memcpy(image + CORE_HDR_LOG_SIZE_OFFSET, &log_size, 8);
  if (core_data_check(client)) {
    (void)loader_ack(client, "core-data-base-unreadable", 0, 0);   /* the loader aborts here: no ring read-out */
  } else {
    core_ring_locate(client, (uint64_t)(uintptr_t)image, sizeof(image));
    core_ring_readout(client, (uint64_t)(uintptr_t)image, sizeof(image));
  }
  loader_ack_final(client, "PHASE3_RESULT status=0 pid=1 generation=0 router_state=2 module_state=7 init_calls=1 "
                           "hello_calls=1 attachments=0 router_inflight=0 module_inflight=0 quarantined=0 retained=0 "
                           "locator=0 last=terminal\n");
  close(client);
  return 0;
}
