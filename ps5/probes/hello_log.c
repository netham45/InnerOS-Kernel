/*
 * lklfb-hello-log: first console run of the logging pipeline.
 *
 * It does nothing but emit a fixed set of messages through the existing
 * ps5log TCP ring (ps5/probes/ps5log.c, unchanged) and exit 0. No syscalls
 * other than getpid/getppid/getuid/geteuid, no memory/fork/shm/JIT primitive,
 * no kernel helper, no other process touched, no scheduling change, no
 * spinning. A watchdog alarm bounds the whole run.
 *
 * Wire contract (what ps5/run-probe.py parses): a line
 *   BEGIN hello-log pid=<pid> ...
 * and a final line
 *   EXIT <status>
 */
#include "ps5log.h"

#include <signal.h>
#include <unistd.h>

#define HELLO_LOG_PORT 9640
#define HELLO_MESSAGES 5
#define WATCHDOG_SECONDS 25
#define CLIENT_WAIT_MS 15000
#define FLUSH_WAIT_MS 3000

static void
expire(int signum)
{
    static const char line[] = "EXIT 124 alarm\n";

    (void)signum;
    ps5log_emergency_write(line, sizeof(line) - 1);
    _exit(124);
}

int
main(void)
{
    signal(SIGALRM, expire);
    alarm(WATCHDOG_SECONDS);
    if (ps5log_init("lklfb-hello-log", HELLO_LOG_PORT) != 0)
        return 125;
    /* Nothing is logged until the workstation collector is connected, so the
     * run cannot "succeed" with the messages lost. */
    if (ps5log_wait_client(CLIENT_WAIT_MS) != 0)
        return 3;
    ps5log_enable_backpressure();
    ps5log("BEGIN hello-log pid=%d ppid=%d uid=%d euid=%d messages=%d",
        (int)getpid(), (int)getppid(), (int)getuid(), (int)geteuid(),
        HELLO_MESSAGES);
    for (int index = 1; index <= HELLO_MESSAGES; ++index)
        ps5log("HELLO index=%d of=%d text=\"hello from the PS5\"", index,
            HELLO_MESSAGES);
    ps5log("EXIT 0");
    ps5log_flush_wait(FLUSH_WAIT_MS);
    return 0;
}
