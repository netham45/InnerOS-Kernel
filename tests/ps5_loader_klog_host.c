/* Host stand-in for loader patch 50 (klog capture): the REAL loader_klog_capture1060.inc (pulled in by the ack include)
 * against a fake device path and the real collector. No PS5 contact.
 * Build with -DPHASE3_KLOG_CAPTURE -DPHASE3_KLOG_PATH="<path>" [-DPHASE3_KLOG_MAX_BYTES=n]. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define PHASE3_ACK_CHANNEL 1
#include "loader_ack_channel1060.inc"

int main(void)
{
  int client = loader_ack_open();
  g_loader_ack_client = client;
  if (client < 0)
    return 20;
  LOADER_KLOG(client, "klog-pre");
  LOADER_KLOG(client, "klog-post");
  loader_ack_final(client, "PHASE3_RESULT status=0 pid=1 generation=0 router_state=2 module_state=7 init_calls=1 "
                           "hello_calls=1 attachments=0 router_inflight=0 module_inflight=0 quarantined=0 retained=0 "
                           "locator=0 last=terminal\n");
  close(client);
  return 0;
}
