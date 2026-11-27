/* Host stand-in for the loader's PHASE3_ACK_CHANNEL path: compiles the REAL loader_ack_channel1060.inc from the
 * patched build copy and speaks its protocol (listen, accept one collector, marker + 'K', terminal line).
 * Never touches a PS5: used by tests/ps5_loader_deploy_host.py only.
 * usage: ps5_loader_ack_host MODE   MODE = ok | fail | sleep | eof
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define PHASE3_ACK_CHANNEL 1
#include "loader_ack_channel1060.inc"

int main(int argc, char **argv)
{
  const char *mode = argc > 1 ? argv[1] : "ok";
  char line[256];
  int status = 0, client = loader_ack_open();
  g_loader_ack_client = client;
  if (client < 0)
    return 20; /* same status the patched loader reports when no collector connects */
  if (loader_ack(client, "profile-preflight", 0x10600006ULL, 0x1f401f4ULL))
    return 30;
  LOADER_MARK("bootstrap-pmap", 3, 4);
  if (LOADER_GATE("bootstrap-plan", 5, 6))
    return 31;
  if (!strcmp(mode, "sleep"))
    sleep(60);
  if (!strcmp(mode, "eof"))
    return 40;
  if (!strcmp(mode, "fail"))
    status = 17;
  snprintf(line, sizeof(line),
           "PHASE3_RESULT status=%d pid=%d generation=0000000300000001 router_state=2 module_state=7 init_calls=1 "
           "hello_calls=1 attachments=0 router_inflight=0 module_inflight=0 quarantined=0 retained=0 locator=0 "
           "last=terminal\n", status, getpid());
  loader_ack_final(client, line);
  close(client);
  return status;
}
