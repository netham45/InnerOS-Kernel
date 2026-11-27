/*
 * umh_helpers.c - usermode helpers as native endpoints (docs/KERNEL_LKL_KPI.md "Usermode helpers and user-pointer routing (P0)").
 *
 * One static binary, three roles by argv:
 *   umh_helpers pipe        core_pattern pipe (UMH_WAIT_EXEC): a child crashes with SIGSEGV, the kernel runs "|/mnt/umh_helpers --sink %P" and streams the core into
 *                           its stdin; the sink writes /mnt/umh_sink.out ("bytes=N fifo=1 pid=P ..."); the parent checks the dump arrived and the crasher was reaped.
 *   umh_helpers keys        request_key upcall (UMH_WAIT_PROC): /usr/sbin is covered by /mnt/fake-sbin whose request-key is this binary; the kernel runs it as the helper,
 *                           it instantiates the key through the authorization key and exits; request_key() in this process returns the new key, whose payload is read back.
 *   umh_helpers all         both, then pipe again (a second helper from a fresh task), then keys again.
 *   umh_helpers --sink PID  the core_pattern helper.      request-key (argv[0] basename)  the key helper.
 * Output: "UMH <step> ..." lines and a final "UMH RESULT pass|fail".  The core-side counters (helpers served/completed) are read by the harness around the run.
 *
 * gcc -static -O2 -fno-stack-protector -fcf-protection=none -Wall -Wextra -o umh_helpers fixtures/umh_helpers.c
 * install: d/umh_helpers and d/fake-sbin/request-key (the same binary).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SINK_OUT "/mnt/umh_sink.out"
#define KEY_OUT "/mnt/umh_key.out"
#define KEYCTL_JOIN_SESSION_KEYRING 1
#define KEYCTL_GET_KEYRING_ID 0
#define KEYCTL_DESCRIBE 6
#define KEYCTL_SEARCH 10
#define KEYCTL_READ 11
#define KEYCTL_INSTANTIATE 12
#define KEYCTL_ASSUME_AUTHORITY 16
#define KEY_SPEC_SESSION_KEYRING (-3)
#define KEY_SPEC_REQUESTOR_KEYRING (-8)
#define PAYLOAD "hello-from-the-native-helper"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("UMH CHECK-FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static void write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd >= 0) {
        ssize_t w = write(fd, text, strlen(text));
        (void)w;
        fsync(fd);
        close(fd);
    }
}

static int read_file(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY);
    ssize_t r;

    if (fd < 0)
        return -1;
    r = read(fd, buf, n - 1);
    close(fd);
    if (r < 0)
        return -1;
    buf[r] = 0;
    return (int)r;
}

/* ---- the helpers --------------------------------------------------------------------------------------------------------------------------------- */

static int sink_main(int argc, char **argv)
{
    char buf[65536], out[256];
    unsigned long long total = 0;
    struct stat st;
    int fifo = fstat(0, &st) == 0 && S_ISFIFO(st.st_mode);
    ssize_t r;

    while ((r = read(0, buf, sizeof(buf))) > 0)
        total += (unsigned long long)r;
    snprintf(out, sizeof(out), "bytes=%llu fifo=%d pid=%s ppid=%d uid=%d argc=%d\n", total, fifo, argc > 2 ? argv[2] : "?", getppid(), getuid(), argc);
    write_file(SINK_OUT, out);
    return 0;
}

static int key_helper_main(int argc, char **argv)
{
    char out[1536], tmp[512];
    long key = argc > 2 ? strtol(argv[2], NULL, 10) : 0;       /* argv: request-key create <key> <uid> <gid> <thread-keyring> <process-keyring> <session-keyring> */
    long sid = syscall(SYS_keyctl, KEYCTL_GET_KEYRING_ID, KEY_SPEC_SESSION_KEYRING, 0);
    long a, i1, i2, i3;
    int e1, e2, e3, ea, n;
    static const long rings[3] = { KEY_SPEC_REQUESTOR_KEYRING, 0, KEY_SPEC_SESSION_KEYRING };

    errno = 0;
    a = syscall(SYS_keyctl, KEYCTL_ASSUME_AUTHORITY, key);
    ea = errno;
    errno = 0;
    i1 = syscall(SYS_keyctl, KEYCTL_INSTANTIATE, key, PAYLOAD, strlen(PAYLOAD), rings[0]);
    e1 = errno;
    errno = 0;
    i2 = i1 == 0 ? 0 : syscall(SYS_keyctl, KEYCTL_INSTANTIATE, key, PAYLOAD, strlen(PAYLOAD), rings[1]);
    e2 = errno;
    errno = 0;
    i3 = (i1 == 0 || i2 == 0) ? 0 : syscall(SYS_keyctl, KEYCTL_INSTANTIATE, key, PAYLOAD, strlen(PAYLOAD), rings[2]);
    e3 = errno;
    n = snprintf(out, sizeof(out), "op=%s key=%ld session=%ld assume=%ld(errno %d) instantiate[requestor]=%ld(%d) [0]=%ld(%d) [session]=%ld(%d) argc=%d pid=%d ppid=%d uid=%d\n",
                 argc > 1 ? argv[1] : "?", key, sid, a, ea, i1, e1, i2, e2, i3, e3, argc, getpid(), getppid(), getuid());
    {
        int fd = open("/proc/self/status", O_RDONLY);
        ssize_t r = fd >= 0 ? read(fd, tmp, sizeof(tmp) - 1) : -1;

        if (fd >= 0)
            close(fd);
        if (r > 0) {
            char *c = strstr(tmp, "CapEff");
            n += snprintf(out + n, sizeof(out) - (size_t)n, "%.40s\n", c ? c : "no CapEff");
        }
        fd = open("/proc/keys", O_RDONLY);
        r = fd >= 0 ? read(fd, tmp, sizeof(tmp) - 1) : -1;
        if (fd >= 0)
            close(fd);
        if (r > 0) {
            tmp[r] = 0;
            n += snprintf(out + n, sizeof(out) - (size_t)n, "/proc/keys:\n%s", tmp);
        }
    }
    write_file(KEY_OUT, out);
    return (i1 == 0 || i2 == 0 || i3 == 0) ? 0 : 1;
}

/* ---- the tests ------------------------------------------------------------------------------------------------------------------------------------ */

static void test_pipe(int round)
{
    struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
    char buf[256];
    pid_t c;
    int status = 0, i, n = -1;

    CHECK(setrlimit(RLIMIT_CORE, &rl) == 0, "RLIMIT_CORE errno=%d", errno);
    write_file("/proc/sys/kernel/core_pattern", "|/mnt/umh_helpers --sink %P");
    n = read_file("/proc/sys/kernel/core_pattern", buf, sizeof(buf));
    CHECK(n > 0 && strncmp(buf, "|/mnt/umh_helpers", 17) == 0, "core_pattern = '%s'", n > 0 ? buf : "?");
    unlink(SINK_OUT);
    c = fork();
    if (c == 0) {
        signal(SIGSEGV, SIG_DFL);
        *(volatile int *)0 = 1;
        _exit(3);
    }
    CHECK(c > 0, "fork errno=%d", errno);
    CHECK(waitpid(c, &status, 0) == c, "waitpid errno=%d", errno);
    printf("UMH pipe[%d] crasher pid=%d status=0x%x signaled=%d sig=%d core=%d\n", round, (int)c, status, WIFSIGNALED(status), WIFSIGNALED(status) ? WTERMSIG(status) : -1,
           WIFSIGNALED(status) ? WCOREDUMP(status) : -1);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "the crasher was not killed by SIGSEGV");
    for (i = 0; i < 300; i++) {                                 /* the helper writes its result after EOF; poll up to 30 s */
        n = read_file(SINK_OUT, buf, sizeof(buf));
        if (n > 0)
            break;
        usleep(100000);
    }
    CHECK(n > 0, "the core_pattern helper never wrote %s", SINK_OUT);
    if (n > 0) {
        unsigned long long bytes = 0;
        int fifo = 0;

        sscanf(buf, "bytes=%llu fifo=%d", &bytes, &fifo);
        printf("UMH pipe[%d] sink: %s", round, buf);
        CHECK(bytes > 4096, "the dump is too small: %llu", bytes);        /* an ELF core has at least the headers and the stack */
        CHECK(fifo == 1, "stdin of the helper was not a pipe");
    }
}

static void test_keys(int round)
{
    char buf[256], pay[128];
    long k, r;

    if (round == 1) {
        CHECK(mount("/mnt/fake-sbin", "/usr/sbin", NULL, MS_BIND, NULL) == 0, "bind-mount /usr/sbin errno=%d", errno);
        CHECK(syscall(SYS_keyctl, KEYCTL_JOIN_SESSION_KEYRING, NULL) > 0, "join session keyring errno=%d", errno);
    }
    unlink(KEY_OUT);
    errno = 0;
    k = syscall(SYS_request_key, "user", round == 1 ? "umh-test-key-1" : "umh-test-key-2", "callout-info", KEY_SPEC_SESSION_KEYRING);
    printf("UMH keys[%d] request_key -> %ld errno=%d\n", round, k, errno);
    CHECK(k > 0, "request_key failed: %ld errno=%d (the helper did not run, or did not instantiate)", k, errno);
    {
        char big[1600];

        if (read_file(KEY_OUT, big, sizeof(big)) > 0)
            printf("UMH keys[%d] helper: %s", round, big);
    }
    CHECK(read_file(KEY_OUT, buf, sizeof(buf)) > 0, "the request-key helper left no marker");
    if (k > 0) {
        memset(pay, 0, sizeof(pay));
        r = syscall(SYS_keyctl, KEYCTL_READ, k, pay, sizeof(pay) - 1);
        printf("UMH keys[%d] payload(%ld)='%s'\n", round, r, pay);
        CHECK(r == (long)strlen(PAYLOAD) && strcmp(pay, PAYLOAD) == 0, "payload mismatch");
    }
}

int main(int argc, char **argv)
{
    const char *base = strrchr(argv[0], '/');

    base = base ? base + 1 : argv[0];
    if (strcmp(base, "request-key") == 0)
        return key_helper_main(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--sink") == 0)
        return sink_main(argc, argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    {
        const char *m = argc > 1 ? argv[1] : "all";

        if (strcmp(m, "pipe") == 0 || strcmp(m, "all") == 0)
            test_pipe(1);
        if (strcmp(m, "keys") == 0 || strcmp(m, "all") == 0)
            test_keys(1);
        if (strcmp(m, "all") == 0) {
            test_pipe(2);
            test_keys(2);
        }
    }
    printf("UMH RESULT %s (%d failed checks)\n", g_fail ? "fail" : "pass", g_fail);
    fflush(stdout);
    return g_fail ? 1 : 0;
}
