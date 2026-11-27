/* Native FreeBSD only. This driver never selects the CLI's mock backend.
 * Each CLI is our direct child; its ioctl worker registers that CLI as its
 * controller. We kill only the CLI PID returned by our own fork. A module
 * deadline cannot forcibly unwind an uninterruptible KPI: failure to drain is
 * a failure here, and the retained token remains available for diagnosis.
 *
 * Build alongside lkl-ifacetest with the same native CFLAGS. Run as root:
 *   iface-regress --cli ./lkl-ifacetest --tier 14.4 --jsonl regress.jsonl
 * The CLI must implement --gate-stage N (0 off, 1 setup, 2 fixture, 3 running,
 * 4 finish), passing it to iface_result.gate_stage. The CLI snapshots its own
 * getpid() before forking and passes that controller_pid to its ioctl worker.
 * Default cases cover all eight inventory categories at RUNNING. Add fixture
 * resource coverage without recompiling using repeated --case CLASS:ID:2;
 * each such case requires a real checkpoint after acquiring that fixture.
 * Supplying --case replaces the default case list, rather than silently adding
 * a claim of coverage for resource classes that have no fixture checkpoint.
 */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/linker.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../kmod/lkl_ifacetest/iface_control_protocol.h"
#include "../../kmod/lkl_ifacetest/iface_catalog.h"

#define REGRESS_MAX_CASES 64U
#define REGRESS_POLL_NS 10000000L
#define REGRESS_GATE_MS 2500U
#define REGRESS_DRAIN_MS (IFACE_DEADLINE_MS + 2000U)

struct regression_case {
    const char *class_name;
    const char *selector;
    unsigned int stage;
};

static const struct regression_case default_cases[] = {
    { "kimports", "kimports.copyin", IFACE_CASE_RUNNING },
    { "kabi_offset", "kabi.offset.file.f_data", IFACE_CASE_RUNNING },
    { "kabi_size", "kabi.size.callout", IFACE_CASE_RUNNING },
    { "kabi_constant", "kabi.constant.PCATCH", IFACE_CASE_RUNNING },
    { "inline", "inline.core.dev.dev_env.c.assembly.7ab4edd10524", IFACE_CASE_RUNNING },
    { "hook", "hook.sysent.sy_call", IFACE_CASE_RUNNING },
    { "symbol", "symbol.hz", IFACE_CASE_RUNNING },
    { "loader", "loader.EBUSY", IFACE_CASE_RUNNING }
};

static FILE *records;
static const char *tier;
static bool log_failed;

static uint64_t
now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(2);
    }
    return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static void
json_string(const char *text)
{
    const unsigned char *p;

    fputc('"', records);
    for (p = (const unsigned char *)text; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\')
            fprintf(records, "\\%c", *p);
        else if (*p < 0x20)
            fprintf(records, "\\u%04x", *p);
        else
            fputc(*p, records);
    }
    fputc('"', records);
}

/* rc/errno are the actual native operation results, including expected EBUSY
 * and ENOENT. Synthetic oracle failures are separate assertion records.
 */
static void
record_event(const struct regression_case *test, const char *operation,
    pid_t child, int rc, int error, const struct iface_control_request *state)
{
    fprintf(records, "{\"kind\":\"iface-regression\",\"tier\":");
    json_string(tier);
    fputs(",\"class\":", records);
    json_string(test->class_name);
    fputs(",\"selector\":", records);
    json_string(test->selector);
    fputs(",\"operation\":", records);
    json_string(operation);
    fprintf(records, ",\"monotonic_ms\":%" PRIu64 ",\"cli_pid\":%ld,"
        "\"gate_stage\":%u,\"rc\":%d,\"errno\":%d",
        now_ms(), (long)child, test->stage, rc, error);
    if (state != NULL) {
        fprintf(records, ",\"token\":%" PRIu64 ",\"flags\":%u,"
            "\"references\":%u,\"stage\":%u,\"cancel_reason\":%u,"
            "\"owner_pid\":%d,\"controller_pid\":%d,\"drained_ns\":%" PRIu64,
            state->token, state->flags, state->references, state->stage,
            state->cancel_reason, state->owner_pid, state->controller_pid,
            state->drained_ns);
    }
    fputs("}\n", records);
    if (fflush(records) != 0)
        log_failed = true;
}

static int
pause_poll(const struct regression_case *test, pid_t child)
{
    struct timespec delay = { 0, REGRESS_POLL_NS }, remaining;

    while (nanosleep(&delay, &remaining) != 0) {
        int error = errno;
        record_event(test, "nanosleep", child, -1, error, NULL);
        if (error != EINTR)
            return (-1);
        delay = remaining;
    }
    return (0);
}

static int
query(int fd, const struct regression_case *test, pid_t child, uint64_t token,
    struct iface_control_request *state)
{
    int rc, error;

    memset(state, 0, sizeof(*state));
    state->version = IFACE_CONTROL_VERSION;
    state->token = token;
    state->controller_pid = child;
    rc = ioctl(fd, IFACE_IOCTL_STATUS, state);
    error = rc == 0 ? 0 : errno;
    record_event(test, "status", child, rc, error, rc == 0 ? state : NULL);
    return (error);
}

static const struct iface_catalog_entry *
lookup(const char *selector)
{
    size_t i;

    for (i = 0; i < IFACE_CATALOG_COUNT; i++) {
        if (strcmp(selector, iface_catalog[i].id) == 0 ||
            strcmp(selector, iface_catalog[i].short_name) == 0)
            return (&iface_catalog[i]);
    }
    return (NULL);
}

static int
run_case(int fd, const char *cli, const char *device,
    const struct regression_case *test)
{
    const struct iface_catalog_entry *entry = lookup(test->selector);
    struct iface_control_request state, last;
    uint64_t deadline, token;
    char stage[16], timeout[16];
    pid_t child, waited;
    int rc, error, status, module_id, exec_pipe[2], exec_error;
    ssize_t bytes;
    bool gated, reaped, drained, failed;
    bool owned = true;

    memset(&last, 0, sizeof(last));
    snprintf(stage, sizeof(stage), "%u", test->stage);
    snprintf(timeout, sizeof(timeout), "%u", IFACE_DEADLINE_MS);
    if (pipe2(exec_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        record_event(test, "pipe2", 0, -1, errno, NULL);
        return (1);
    }
    child = fork();
    if (child == 0) {
        close(exec_pipe[0]);
        close(fd);
        if (records != stdout)
            close(fileno(records));
        if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
            exec_error = errno;
            (void)write(exec_pipe[1], &exec_error, sizeof(exec_error));
            _exit(126);
        }
        execl(cli, cli, "--device", device, "--tier", tier,
            "--timeout-ms", timeout, "--gate-stage", stage,
            "run", test->selector, (char *)NULL);
        exec_error = errno;
        (void)write(exec_pipe[1], &exec_error, sizeof(exec_error));
        _exit(127);
    }
    error = child < 0 ? errno : 0;
    close(exec_pipe[1]);
    record_event(test, "fork", child, (int)child, error, NULL);
    if (child < 0) {
        close(exec_pipe[0]);
        return (1);
    }
    gated = reaped = drained = failed = false;
    token = 0;
    deadline = now_ms() + REGRESS_GATE_MS;
    while (now_ms() < deadline) {
        error = query(fd, test, child, 0, &state);
        if (error == 0) {
            last = state;
            token = state.token;
            if (state.version != IFACE_CONTROL_VERSION ||
                state.owner_pid == child || state.controller_pid != child ||
                strcmp(state.result.id, entry->id) != 0 ||
                state.result.category != (uint32_t)entry->category) {
                failed = true;
                break;
            }
            if ((state.flags & IFACE_CONTROL_GATED) != 0 &&
                state.stage == test->stage && state.references != 0 &&
                (state.flags & (IFACE_CONTROL_CANCELLED | IFACE_CONTROL_DRAINED)) == 0) {
                gated = true;
                break;
            }
            if ((state.flags & IFACE_CONTROL_DRAINED) != 0)
                break;
        } else if (error != ENOENT) {
            failed = true;
            break;
        }
        waited = waitpid(child, &status, WNOHANG);
        if (waited != 0) {
            error = waited < 0 ? errno : 0;
            record_event(test, "waitpid-before-gate", child,
                (int)waited, error, NULL);
            if (waited == child)
                record_event(test, "observed-wait-status", child, status, 0, NULL);
            reaped = waited == child;
            if (waited < 0 && error == ECHILD)
                owned = false;
            failed = true;
            break;
        }
        if (pause_poll(test, child) != 0) {
            failed = true;
            break;
        }
    }
    bytes = read(exec_pipe[0], &exec_error, sizeof(exec_error));
    if (bytes == sizeof(exec_error)) {
        record_event(test, "exec", child, -1, exec_error, NULL);
        failed = true;
    } else if (bytes < 0 && errno != EAGAIN) {
        record_event(test, "exec-error-read", child, -1, errno, NULL);
        failed = true;
    }
    close(exec_pipe[0]);
    if (!gated) {
        record_event(test, "assert-gate-reached", child, -1, ETIMEDOUT,
            token != 0 ? &last : NULL);
        failed = true;
    } else {
        module_id = kldfind("lkl_ifacetest.ko");
        error = module_id < 0 ? errno : 0;
        record_event(test, "kldfind", child, module_id, error, &last);
        if (module_id < 0) {
            failed = true;
        } else {
            rc = kldunload(module_id);
            error = rc == 0 ? 0 : errno;
            record_event(test, "kldunload-inflight", child, rc, error, &last);
            /* The gate deliberately retains a live reference. Successful
             * unload here cannot supply a cancellation record and is not a
             * PASS. A drained-before-unload race is also not this test's gate.
             */
            if (rc == 0 || error != EBUSY)
                failed = true;
            error = query(fd, test, child, token, &state);
            if (error != 0 || state.references == 0 ||
                (state.flags & IFACE_CONTROL_GATED) == 0) {
                record_event(test, "assert-status-after-unload-refusal", child,
                    -1, error == 0 ? EPROTO : error, error == 0 ? &state : NULL);
                failed = true;
            }
        }
    }
    /* Never signal a PID after reaping it or losing child ownership. */
    if (!reaped && owned) {
        rc = kill(child, SIGKILL);
        error = rc == 0 ? 0 : errno;
        record_event(test, "kill-cli-SIGKILL", child, rc, error, NULL);
        if (rc != 0)
            failed = true;
    }
    deadline = now_ms() + REGRESS_DRAIN_MS;
    while (now_ms() < deadline && (!reaped || !drained)) {
        if (!reaped) {
            waited = waitpid(child, &status, WNOHANG);
            if (waited != 0) {
                error = waited < 0 ? errno : 0;
                record_event(test, "waitpid-after-kill", child,
                    (int)waited, error, NULL);
                if (waited == child)
                    record_event(test, "observed-wait-status", child, status, 0, NULL);
                if (waited == child) {
                    reaped = true;
                    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL)
                        failed = true;
                } else {
                    failed = true;
                    break;
                }
            }
        }
        if (!drained) {
            error = query(fd, test, child, token, &state);
            if (error == 0) {
                last = state;
                token = state.token;
                drained = state.references == 0 &&
                    (state.flags & IFACE_CONTROL_DRAINED) != 0;
                if (drained && ((state.flags & IFACE_CONTROL_CANCELLED) == 0 ||
                    state.cancel_reason != IFACE_CANCEL_CONTROLLER_EXIT ||
                    state.drained_ns == 0))
                    failed = true;
            } else if (error != ENOENT) {
                failed = true;
                break;
            }
        }
        if ((!reaped || !drained) && pause_poll(test, child) != 0) {
            failed = true;
            break;
        }
    }
    if (!reaped || !drained || !gated)
        failed = true;
    record_event(test, "assert-controller-cancel-drained", child,
        failed ? -1 : 0, !reaped || !drained ? ETIMEDOUT : 0,
        token != 0 ? &last : NULL);
    /* Explicit CANCEL is cleanup only, after a failed SIGKILL oracle. It never
     * converts absence of controller-exit cancellation into a passing result.
     * No foreign PID is signalled and no VM reset is used.
     */
    if (!drained && token != 0) {
        memset(&state, 0, sizeof(state));
        state.version = IFACE_CONTROL_VERSION;
        state.token = token;
        state.controller_pid = child;
        rc = ioctl(fd, IFACE_IOCTL_CANCEL, &state);
        error = rc == 0 ? 0 : errno;
        record_event(test, "cancel-cleanup", child, rc, error, rc == 0 ? &state : NULL);
        deadline = now_ms() + REGRESS_DRAIN_MS;
        while (rc == 0 && now_ms() < deadline && (!drained || !reaped)) {
            if (!reaped && owned) {
                waited = waitpid(child, &status, WNOHANG);
                if (waited != 0) {
                    error = waited < 0 ? errno : 0;
                    record_event(test, "waitpid-cleanup", child,
                        (int)waited, error, NULL);
                    if (waited == child)
                        record_event(test, "observed-wait-status", child, status, 0, NULL);
                    reaped = waited == child;
                    if (waited < 0)
                        owned = false;
                }
            }
            error = query(fd, test, child, token, &state);
            if (error != 0)
                break;
            last = state;
            drained = state.references == 0 &&
                (state.flags & IFACE_CONTROL_DRAINED) != 0;
            if ((!drained || !reaped) && pause_poll(test, child) != 0)
                break;
        }
        record_event(test, "assert-cleanup-drained", child,
            drained && reaped ? 0 : -1,
            drained && reaped ? 0 : ETIMEDOUT, &last);
    }
    return (failed ? 1 : 0);
}

static void
usage(const char *program)
{
    fprintf(stderr, "usage: %s --cli PATH --tier 11.0|11.4|14.4 [--device PATH] "
        "[--jsonl PATH] [--case CLASS:ID:STAGE ...]\n", program);
}

int
main(int argc, char **argv)
{
    struct regression_case cases[REGRESS_MAX_CASES];
    const struct regression_case *selected = default_cases;
    const char *cli = NULL, *device = "/dev/lkl_ifacetest", *output = NULL;
    char *class_name, *selector, *stage, *end;
    unsigned long value;
    size_t count = 0, i;
    int fd, failures = 0;

    for (int arg = 1; arg < argc; arg++) {
        if (strcmp(argv[arg], "--cli") == 0 && arg + 1 < argc)
            cli = argv[++arg];
        else if (strcmp(argv[arg], "--tier") == 0 && arg + 1 < argc)
            tier = argv[++arg];
        else if (strcmp(argv[arg], "--device") == 0 && arg + 1 < argc)
            device = argv[++arg];
        else if (strcmp(argv[arg], "--jsonl") == 0 && arg + 1 < argc)
            output = argv[++arg];
        else if (strcmp(argv[arg], "--case") == 0 && arg + 1 < argc &&
            count < REGRESS_MAX_CASES) {
            class_name = argv[++arg];
            selector = strchr(class_name, ':');
            if (selector == NULL)
                goto invalid;
            *selector++ = '\0';
            stage = strchr(selector, ':');
            if (stage == NULL)
                goto invalid;
            *stage++ = '\0';
            value = strtoul(stage, &end, 10);
            if (*class_name == '\0' || *stage == '\0' || *end != '\0' ||
                value < IFACE_CASE_SETUP || value > IFACE_CASE_FINISH ||
                lookup(selector) == NULL)
                goto invalid;
            cases[count].class_name = class_name;
            cases[count].selector = selector;
            cases[count].stage = (unsigned int)value;
            count++;
        } else {
            goto invalid;
        }
    }
    if (cli == NULL || tier == NULL ||
        (strcmp(tier, "11.0") != 0 && strcmp(tier, "11.4") != 0 &&
        strcmp(tier, "14.4") != 0))
        goto invalid;
    if (count == 0)
        count = sizeof(default_cases) / sizeof(default_cases[0]);
    else
        selected = cases;
    records = stdout;
    if (output != NULL) {
        records = fopen(output, "wx");
        if (records == NULL) {
            perror(output);
            return (2);
        }
    }
    fd = open(device, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        record_event(&selected[0], "open-device", 0, -1, errno, NULL);
        if (records != stdout)
            fclose(records);
        return (2);
    }
    for (i = 0; i < count; i++) {
        if (run_case(fd, cli, device, &selected[i]) != 0) {
            failures++;
            /* A non-draining reference must not be hidden by continuing into
             * unrelated cases, which would obscure the first live token.
             */
            break;
        }
    }
    close(fd);
    if (records != stdout && fclose(records) != 0) {
        perror("close regression JSONL");
        return (2);
    }
    return (failures != 0 || log_failed ? 1 : 0);
invalid:
    usage(argv[0]);
    return (2);
}
