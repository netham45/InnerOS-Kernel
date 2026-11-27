/* Host-only control-protocol model. No result here qualifies Native FreeBSD. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int drain_test_ioctl(int, unsigned long, ...);
static int drain_test_clock(clockid_t, struct timespec *);
static int drain_test_sleep(const struct timespec *, struct timespec *);
static pid_t drain_test_waitpid(pid_t, int *, int);
#define ioctl drain_test_ioctl
#define clock_gettime drain_test_clock
#define nanosleep drain_test_sleep
#define waitpid drain_test_waitpid
#define main iface_cli_main
#include "../tools/lkl-ifacetest/lkl-ifacetest.c"
#undef main
#undef waitpid
#undef nanosleep
#undef clock_gettime
#undef ioctl

enum scenario { DONE, ABSENT, LATE, STUCK, STATUS_ERROR, CANCEL_ERROR };
static enum scenario scenario;
static uint64_t elapsed;
static unsigned queries, cancels, sleeps, reaps;
static bool late_child, real_child;

static void
reset_model(enum scenario next)
{
    scenario = next;
    elapsed = 0;
    queries = cancels = sleeps = reaps = 0;
    late_child = real_child = false;
}

static int
drain_test_ioctl(int fd, unsigned long command, ...)
{
    struct iface_control_request *request;
    va_list args;

    (void)fd;
    va_start(args, command);
    request = va_arg(args, struct iface_control_request *);
    va_end(args);
    assert(request->version == IFACE_CONTROL_VERSION);
    assert(request->controller_pid == getpid());
    if (command == IFACE_IOCTL_CANCEL) {
        assert(request->token == 77);
        cancels++;
        if (scenario == CANCEL_ERROR) {
            errno = EACCES;
            return -1;
        }
        request->flags |= IFACE_CONTROL_CANCELLED;
        return 0;
    }
    assert(command == IFACE_IOCTL_STATUS);
    assert(request->token == 0 || request->token == 77);
    assert(request->after_token == (real_child ? 0 : 10));
    queries++;
    if (scenario == ABSENT || scenario == STATUS_ERROR) {
        errno = scenario == ABSENT ? ENOENT : EIO;
        return -1;
    }
    request->token = 77;
    request->references = scenario == DONE ||
        (scenario == LATE && elapsed >= 20000000) ? 0 : 2;
    request->flags = request->references == 0 ? IFACE_CONTROL_DRAINED :
        IFACE_CONTROL_ENTERED;
    return 0;
}

static int
drain_test_clock(clockid_t clock, struct timespec *value)
{
    assert(clock == CLOCK_MONOTONIC);
    value->tv_sec = elapsed / 1000000000;
    value->tv_nsec = elapsed % 1000000000;
    return 0;
}

static int
drain_test_sleep(const struct timespec *pause, struct timespec *remaining)
{
    (void)remaining;
    assert(pause->tv_sec == 0 && pause->tv_nsec > 0 &&
        pause->tv_nsec <= 10000000);
    elapsed += pause->tv_nsec;
    sleeps++;
    return 0;
}

static pid_t
drain_test_waitpid(pid_t child, int *status, int flags)
{
    if (real_child)
        return waitpid(child, status, flags);
    assert(child == 123 && flags == WNOHANG);
    reaps++;
    if (late_child && elapsed >= 20000000) {
        *status = 0;
        return child;
    }
    return 0;
}

static int
model_drain(uint64_t token, bool *reaped, uint64_t *cursor)
{
    struct iface_result result = { .token = token };
    int child_exit = -1, child_signal = 0;
    int error = drain_owned_case(3, &result, 123, reaped,
        &child_exit, &child_signal, 25, cursor);

    if (error == 0 && scenario != ABSENT)
        assert(result.token == 77 && *cursor == 77);
    if (late_child && error == 0)
        assert(child_exit == 0 && child_signal == 0);
    return error;
}

int
main(int argc, char **argv)
{
    uint64_t cursor;
    bool reaped;

    if (argc == 2 && strcmp(argv[1], "--cli-stuck") == 0) {
        char *args[] = { "stubbed-interface-cli", "--device", "/dev/null",
            "--timeout-ms", "25", "run", "--all", NULL };
        reset_model(STUCK);
        real_child = true;
        return iface_cli_main(7, args);
    }
    reset_model(DONE); cursor = 10; reaped = true;
    assert(model_drain(77, &reaped, &cursor) == 0);
    assert(queries == 1 && cancels == 0 && sleeps == 0);

    reset_model(ABSENT); cursor = 10; reaped = true;
    assert(model_drain(0, &reaped, &cursor) == 0 && cursor == 10);
    assert(queries == 1 && cancels == 0);

    reset_model(LATE); cursor = 10; reaped = true;
    assert(model_drain(0, &reaped, &cursor) == 0);
    assert(queries == 3 && cancels == 1 && sleeps == 2 && elapsed == 20000000);

    reset_model(STUCK); cursor = 10; reaped = true;
    assert(model_drain(77, &reaped, &cursor) == ETIMEDOUT);
    assert(cursor == 10 && queries == 4 && cancels == 1 && sleeps == 3 &&
        elapsed == 25000000);

    reset_model(ABSENT); cursor = 10; reaped = true;
    assert(model_drain(77, &reaped, &cursor) == ENOENT && cursor == 10);

    reset_model(STATUS_ERROR); cursor = 10; reaped = true;
    assert(model_drain(77, &reaped, &cursor) == EIO && cancels == 0);

    reset_model(CANCEL_ERROR); cursor = 10; reaped = true;
    assert(model_drain(77, &reaped, &cursor) == EACCES && cancels == 1);

    reset_model(DONE); cursor = 10; reaped = false; late_child = true;
    assert(model_drain(77, &reaped, &cursor) == 0 && reaped);
    assert(queries == 1 && reaps == 3 && sleeps == 2);

    reset_model(ABSENT); cursor = 10; reaped = false;
    assert(model_drain(0, &reaped, &cursor) == ETIMEDOUT && !reaped);
    assert(cursor == 10 && elapsed == 25000000 && cancels == 0);
    puts("9 host-only owned-token/child drain scenarios passed");
    return 0;
}
