#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stddef.h>
#include <poll.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../kmod/lkl_ifacetest/iface_protocol.h"
#include "../../kmod/lkl_ifacetest/iface_catalog.h"
#include "iface_hook_trigger.h"

static const char *
category_name(enum iface_category category)
{
    switch (category) {
    case IFACE_KIMPORTS: return "kimports";
    case IFACE_KABI_OFFSET: return "kabi_offset";
    case IFACE_KABI_SIZE: return "kabi_size";
    case IFACE_KABI_CONSTANT: return "kabi_constant";
    case IFACE_INLINE: return "inline";
    case IFACE_HOOK: return "hook";
    case IFACE_SYMBOL: return "symbol";
    case IFACE_LOADER: return "loader";
    default: return "unknown";
    }
}

static const struct iface_catalog_entry *
find_id(const char *id)
{
    size_t lo = 0, hi = IFACE_CATALOG_COUNT;

    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = strcmp(iface_catalog[mid].id, id);
        if (cmp == 0)
            return &iface_catalog[mid];
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NULL;
}

static const struct iface_catalog_entry *
find_selector(const char *selector)
{
    const struct iface_catalog_entry *entry = find_id(selector);
    if (entry != NULL)
        return entry;
    for (size_t i = 0; i < IFACE_CATALOG_COUNT; i++)
        if (strcmp(iface_catalog[i].short_name, selector) == 0)
            return &iface_catalog[i];
    return NULL;
}

static void
json_string(FILE *out, const char *value)
{
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', out);
            fputc(*p, out);
        } else if (*p < 0x20) {
            fprintf(out, "\\u%04x", *p);
        } else {
            fputc(*p, out);
        }
    }
    fputc('"', out);
}

static void
write_record(FILE *out, const struct iface_result *r, const char *backend,
    const char *tier, int ioctl_status, int child_exit, int child_signal,
    int drain_error)
{
    const char *status = r->status == IFACE_PASS ? "pass" :
        r->status == IFACE_NOT_IMPLEMENTED ? "NOT_IMPLEMENTED" : "fail";

    fputs("{\"inventory_id\":", out);
    json_string(out, r->id);
    fputs(",\"short_name\":", out);
    json_string(out, r->short_name);
    fputs(",\"category\":", out);
    json_string(out, category_name((enum iface_category)r->category));
    fputs(",\"tier\":", out);
    json_string(out, tier);
    fputs(",\"backend\":", out);
    json_string(out, backend);
    fputs(",\"status\":", out);
    json_string(out, status);
    fprintf(out, ",\"qualified\":%s,\"exit_status\":%d,\"ioctl_exit_status\":%d,\"observed_errno\":%d,\"checks\":%u,\"failed_checks\":%u,\"elapsed_ns\":%" PRIu64,
        status[0] == 'p' && ioctl_status == 0 ? "true" : "false",
        status[0] == 'p' && ioctl_status == 0 ? 0 : 1, ioctl_status,
        r->observed_errno, r->checks, r->failed_checks, r->elapsed_ns);
    fputs(",\"drain_status\":", out);
    json_string(out, strcmp(backend, "mock") == 0 ? "mock" :
        drain_error == 0 ? "drained" : "not_drained");
    fprintf(out, ",\"drain_errno\":%d", drain_error);
    fprintf(out, ",\"drain_timeout_ms\":%u", r->timeout_ms);
    fprintf(out, ",\"protocol_version\":%u,\"token\":%" PRIu64
        ",\"controller_pid\":%d,\"gate_stage\":%u", r->version, r->token,
        r->controller_pid, r->gate_stage);
    fputs(",\"child_exit_status\":", out);
    if (child_exit < 0)
        fputs("null", out);
    else
        fprintf(out, "%d", child_exit);
    fprintf(out, ",\"child_signal\":%d,\"detail\":", child_signal);
    json_string(out, r->detail);
    fputs("}\n", out);
}

struct mock_imports {
    int (*copyin)(const void *, void *, size_t, const void *, size_t);
};

static int
mock_copyin(const void *source, void *target, size_t length,
    const void *user, size_t user_length)
{
    if (source != user || length > user_length)
        return EFAULT;
    memcpy(target, source, length);
    return 0;
}

static int
mock_run(struct iface_result *r)
{
    const unsigned char *user = (const unsigned char *)(uintptr_t)r->user_pointer;
    r->observed_errno = 0;
    if (strcmp(r->id, "kimports.copyin") == 0) {
        static const struct mock_imports imports = { .copyin = mock_copyin };
        unsigned char copied[64];
        bool ok = user != NULL && r->user_length >= sizeof(copied);
        r->checks = 2;
        if (ok)
            ok = imports.copyin(user, copied, sizeof(copied), user,
                r->user_length) == 0 && copied[0] == 0x5a &&
                imports.copyin((const void *)(uintptr_t)~(uintptr_t)0,
                    copied, sizeof(copied), user, r->user_length) == EFAULT;
        if (!ok) {
            r->status = IFACE_FAIL;
            r->failed_checks = 1;
            snprintf(r->detail, sizeof(r->detail), "mock table copy contract failed");
        } else {
            r->status = IFACE_PASS;
            snprintf(r->detail, sizeof(r->detail), "mock copy and invalid-pointer contract");
        }
    } else if (strcmp(r->id, "kabi.offset.thread.td_frame") == 0) {
        struct mock_thread { unsigned char pad[64]; void *frame; };
        struct mock_thread td = { .frame = (void *)user };
        r->checks = 2;
        r->status = offsetof(struct mock_thread, frame) == 64 && td.frame == user ?
            IFACE_PASS : IFACE_FAIL;
        r->failed_checks = r->status == IFACE_FAIL;
        snprintf(r->detail, sizeof(r->detail), "mock offset and frame pointer");
    } else if (strstr(r->id, "inline.core.host.host_internal.h.assembly.") == r->id) {
        struct mock_pcpu { void *current; } pcpu = { .current = (void *)user };
        r->checks = 1;
        r->status = pcpu.current == user ? IFACE_PASS : IFACE_FAIL;
        r->failed_checks = r->status == IFACE_FAIL;
        snprintf(r->detail, sizeof(r->detail), "mock PCPU current-thread pointer");
    } else {
        r->status = IFACE_NOT_IMPLEMENTED;
        r->failed_checks = 1;
        r->observed_errno = EOPNOTSUPP;
        snprintf(r->detail, sizeof(r->detail), "requires native FreeBSD kernel behavior");
    }
    return 0;
}


/* The helper owns ARM/real native trigger/COLLECT for exactly six vectors.
 * All other IDs, including callback hooks, use a single RUN ioctl. */
static int
native_run(int fd, struct iface_result *result)
{
    return iface_cli_hook_run(fd, result);
}

struct child_reply {
    struct iface_result result;
    int ioctl_status;
};

static void
child_reap_deadline(int signal_number)
{
    (void)signal_number;
}

/* A timed-out ioctl can return before its worker releases the module.  Do not
 * admit another case until this controller's previous token AND child drain.
 * An absent token proves no admission only after the child has been reaped.
 */
static int
drain_owned_case(int fd, struct iface_result *result, pid_t child,
    bool *reaped, int *child_exit, int *child_signal, unsigned timeout_ms,
    uint64_t *last_token)
{
    struct iface_control_request request;
    struct timespec now, pause;
    uint64_t deadline, current, remaining, token = result->token;
    bool cancelled = false, drained = false;
    int waited, status;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return errno;
    deadline = (uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec +
        (uint64_t)timeout_ms * 1000000ULL;
    for (;;) {
        if (!*reaped) {
            status = waitpid(child, &waited, WNOHANG);
            if (status == child) {
                *reaped = true;
                if (WIFEXITED(waited))
                    *child_exit = WEXITSTATUS(waited);
                if (WIFSIGNALED(waited))
                    *child_signal = WTERMSIG(waited);
            } else if (status < 0 && errno != EINTR) {
                return errno;
            }
        }
        if (!drained) {
            memset(&request, 0, sizeof(request));
            request.version = IFACE_CONTROL_VERSION;
            request.token = token;
            request.after_token = *last_token;
            request.controller_pid = getpid();
            if (ioctl(fd, IFACE_IOCTL_STATUS, &request) != 0) {
                if (errno != ENOENT || token != 0)
                    return errno;
                if (*reaped)
                    return 0;
            } else {
                token = request.token;
                result->token = token;
                drained = request.references == 0 &&
                    (request.flags & IFACE_CONTROL_DRAINED) != 0;
                if (drained) {
                    *last_token = token;
                } else if (!cancelled) {
                    if (ioctl(fd, IFACE_IOCTL_CANCEL, &request) != 0)
                        return errno;
                    cancelled = true;
                }
            }
        }
        if (drained && *reaped)
            return 0;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return errno;
        current = (uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec;
        if (current >= deadline)
            return ETIMEDOUT;
        remaining = deadline - current;
        pause.tv_sec = 0;
        pause.tv_nsec = remaining < 10000000ULL ? (long)remaining : 10000000L;
        if (nanosleep(&pause, NULL) != 0 && errno != EINTR)
            return errno;
    }
}


static int
run_one(const struct iface_catalog_entry *entry, FILE *out,
    int fd, int use_mock, const char *tier, unsigned timeout_ms,
    unsigned gate_stage, uint64_t *last_token)
{
    struct child_reply reply;
    struct pollfd reader;
    unsigned char user[IFACE_INPUT_MAX];
    pid_t child;
    ssize_t got;
    int channel[2], waited, child_exit, child_signal, status, drain_error = 0;
    struct sigaction deadline_action, previous_action;
    bool complete, reaped;

    memset(&reply, 0, sizeof(reply));
    memset(user, 0x5a, sizeof(user));
    reply.result.version = IFACE_PROTOCOL_VERSION;
    reply.result.timeout_ms = timeout_ms;
    reply.result.controller_pid = getpid();
    reply.result.gate_stage = gate_stage;
    reply.result.user_pointer = (uintptr_t)user;
    reply.result.user_length = sizeof(user);
    reply.result.category = entry->category;
    snprintf(reply.result.id, sizeof(reply.result.id), "%s", entry->id);
    snprintf(reply.result.short_name, sizeof(reply.result.short_name), "%s", entry->short_name);
    if (pipe(channel) != 0) {
        perror("pipe");
        return 1;
    }
    child = fork();
    if (child < 0) {
        perror("fork");
        close(channel[0]);
        close(channel[1]);
        return 1;
    }
    if (child == 0) {
        close(channel[0]);
        if (use_mock) {
            reply.ioctl_status = mock_run(&reply.result);
        } else {
            reply.ioctl_status = native_run(fd, &reply.result);
            if (reply.ioctl_status != 0) {
                int saved_errno = errno;
                reply.result.status = IFACE_FAIL;
                reply.result.observed_errno = saved_errno;
                snprintf(reply.result.detail, sizeof(reply.result.detail),
                    "ioctl failed: %s", strerror(saved_errno));
                reply.ioctl_status = 1;
            }
        }
        got = write(channel[1], &reply, sizeof(reply));
        close(channel[1]);
        _exit(got == sizeof(reply) ? 0 : 1);
    }
    close(channel[1]);
    reader.fd = channel[0];
    reader.events = POLLIN | POLLHUP;
    reader.revents = 0;
    complete = false;
    status = poll(&reader, 1, (int)timeout_ms + 1000);
    if (status > 0 && (reader.revents & (POLLIN | POLLHUP)) != 0) {
        got = read(channel[0], &reply, sizeof(reply));
        complete = got == sizeof(reply);
        if (!complete) {
            /* A short pipe reply must not leave unterminated child strings. */
            memset(&reply, 0, sizeof(reply));
            snprintf(reply.result.id, sizeof(reply.result.id), "%s", entry->id);
            snprintf(reply.result.short_name, sizeof(reply.result.short_name),
                "%s", entry->short_name);
            reply.result.category = entry->category;
        }
    }
    if (!complete)
        (void)kill(child, SIGKILL);
    close(channel[0]);
    child_exit = -1;
    child_signal = 0;
    memset(&deadline_action, 0, sizeof(deadline_action));
    deadline_action.sa_handler = child_reap_deadline;
    sigemptyset(&deadline_action.sa_mask);
    if (sigaction(SIGALRM, &deadline_action, &previous_action) == 0) {
        alarm(1);
        status = waitpid(child, &waited, 0);
        alarm(0);
        (void)sigaction(SIGALRM, &previous_action, NULL);
    } else {
        status = waitpid(child, &waited, WNOHANG);
    }
    if (status == child) {
        if (WIFEXITED(waited))
            child_exit = WEXITSTATUS(waited);
        if (WIFSIGNALED(waited))
            child_signal = WTERMSIG(waited);
    } else {
        /* A stuck native syscall pins its module until the child really exits. */
        (void)kill(child, SIGKILL);
    }
    reaped = status == child;
    if (!complete || child_exit != 0) {
        reply.result.status = IFACE_FAIL;
        reply.ioctl_status = 1;
        reply.result.observed_errno = complete ? ECHILD : ETIMEDOUT;
        snprintf(reply.result.detail, sizeof(reply.result.detail),
            complete ? "test child failed to exit and reap within deadline" :
            "test child timed out, died or returned an incomplete record");
    }
    reply.result.timeout_ms = timeout_ms;
    if (!use_mock) {
        drain_error = drain_owned_case(fd, &reply.result, child, &reaped,
            &child_exit, &child_signal, timeout_ms, last_token);
        if (drain_error != 0) {
            reply.result.status = IFACE_FAIL;
            reply.ioctl_status = 1;
            if (reply.result.observed_errno == 0)
                reply.result.observed_errno = drain_error;
            fprintf(stderr, "case %s: token %" PRIu64
                " drain not proved within %u ms: %s\n", entry->id,
                reply.result.token, timeout_ms, strerror(drain_error));
        }
    }
    write_record(out, &reply.result, use_mock ? "mock" : "native", tier,
        reply.ioctl_status, child_exit, child_signal, drain_error);
    if (fflush(out) != 0) {
        perror("flush interface record");
        return 1;
    }
    if (drain_error != 0)
        return 2;
    return reply.ioctl_status == 0 && reply.result.status == IFACE_PASS ? 0 : 1;
}

static void
usage(const char *program)
{
    fprintf(stderr, "usage: %s [--mock] [--device PATH] [--jsonl PATH] [--tier 11.0|11.4|14.4] [--timeout-ms N] [--gate-stage 0..4] list [--category CATEGORY]\n", program);
    fprintf(stderr, "       %s [options] run ID|SHORT_NAME | run --category CATEGORY | run --all\n", program);
}

int
main(int argc, char **argv)
{
    const char *device = "/dev/lkl_ifacetest", *record_path = NULL;
    const char *tier = "unknown", *category = NULL, *selector = NULL;
    const char *command = NULL;
    unsigned timeout_ms = IFACE_DEADLINE_MS, gate_stage = 0;
    int mock = 0, all = 0, fd = -1, failures = 0, count = 0;
    FILE *records = stdout;
    uint64_t last_token = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--mock") == 0) mock = 1;
        else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) device = argv[++i];
        else if (strcmp(argv[i], "--jsonl") == 0 && i + 1 < argc) record_path = argv[++i];
        else if (strcmp(argv[i], "--tier") == 0 && i + 1 < argc) tier = argv[++i];
        else if (strcmp(argv[i], "--category") == 0 && i + 1 < argc) category = argv[++i];
        else if (strcmp(argv[i], "--gate-stage") == 0 && i + 1 < argc) {
            char *end;
            unsigned long value = strtoul(argv[++i], &end, 10);
            if (*end != '\0' || value > IFACE_CASE_FINISH) {
                usage(argv[0]);
                return 2;
            }
            gate_stage = (unsigned)value;
        }
        else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            char *end;
            unsigned long value = strtoul(argv[++i], &end, 10);
            if (*end != '\0' || value == 0 || value > IFACE_DEADLINE_MS) {
                usage(argv[0]);
                return 2;
            }
            timeout_ms = (unsigned)value;
        } else if (strcmp(argv[i], "list") == 0 || strcmp(argv[i], "run") == 0) {
            if (command != NULL) {
                usage(argv[0]);
                return 2;
            }
            command = argv[i];
        } else if (strcmp(argv[i], "--all") == 0) all = 1;
        else if (selector == NULL) selector = argv[i];
        else {
            usage(argv[0]);
            return 2;
        }
    }
    if (mock && gate_stage != 0) {
        usage(argv[0]);
        return 2;
    }
    if (command == NULL || (strcmp(command, "run") == 0 &&
        (all + (category != NULL) + (selector != NULL) != 1)) ||
        (strcmp(command, "list") == 0 && (all || selector != NULL))) {
        usage(argv[0]);
        return 2;
    }
    if (strcmp(command, "list") == 0) {
        for (size_t i = 0; i < IFACE_CATALOG_COUNT; i++) {
            const struct iface_catalog_entry *entry = &iface_catalog[i];
            if (category == NULL || strcmp(category, category_name(entry->category)) == 0) {
                printf("%s\t%s\t%s\n", entry->id, entry->short_name,
                    category_name(entry->category));
                count++;
            }
        }
        return count == 0 ? 2 : 0;
    }
    if (record_path != NULL) {
        records = fopen(record_path, "wx");
        if (records == NULL) {
            perror(record_path);
            return 2;
        }
    }
    if (!mock) {
        fd = open(device, O_RDWR);
        if (fd < 0) {
            perror(device);
            if (records != stdout) fclose(records);
            return 2;
        }
    }
    if (selector != NULL) {
        const struct iface_catalog_entry *entry = find_selector(selector);
        if (entry == NULL) {
            fprintf(stderr, "unknown inventory ID or short name: %s\n", selector);
            failures++;
        } else {
            failures += run_one(entry, records, fd, mock, tier, timeout_ms,
                gate_stage, &last_token) != 0;
            count++;
        }
    } else {
        for (size_t i = 0; i < IFACE_CATALOG_COUNT; i++) {
            const struct iface_catalog_entry *entry = &iface_catalog[i];
            if (all || strcmp(category, category_name(entry->category)) == 0) {
                int outcome = run_one(entry, records, fd, mock, tier, timeout_ms,
                    gate_stage, &last_token);
                failures += outcome != 0;
                count++;
                if (outcome == 2) {
                    size_t remaining = 0;
                    for (size_t j = i + 1; j < IFACE_CATALOG_COUNT; j++)
                        if (all || strcmp(category,
                            category_name(iface_catalog[j].category)) == 0)
                            remaining++;
                    fprintf(stderr, "interface run stopped after an undrained case;"
                        " not_executed=%zu selected IDs\n", remaining);
                    break;
                }
            }
        }
    }
    if (fd >= 0) close(fd);
    if (records != stdout && fclose(records) != 0) {
        perror(record_path);
        return 2;
    }
    if (count == 0) {
        fprintf(stderr, "no matching interface test\n");
        return 2;
    }
    return failures == 0 ? 0 : 1;
}
