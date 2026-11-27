/* Disposable Linux guest only. Build: cc -O2 -Wall -Wextra -o parity_security parity_security.c
 * The Python driver owns policy/sysctl lifecycle; this helper owns child credentials.
 * No libapparmor/libcap dependency; use the stock aa-exec and apparmor_parser in the driver.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <arpa/inet.h>
#include <linux/capability.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <netinet/in.h>
#include <sys/wait.h>
#include <unistd.h>

/* Linux 6.12 Landlock ABI: network port rules were added in ABI 4. */
struct ll_ruleset { uint64_t handled_access_fs, handled_access_net; };
struct ll_path { uint64_t allowed_access; int32_t parent_fd; } __attribute__((packed));
struct ll_net { uint64_t allowed_access, port; };
#define LL_READ (1ULL << 2)
#define LL_WRITE (1ULL << 1)
#define LL_BIND_TCP (1ULL << 0)
#define LL_CONNECT_TCP (1ULL << 1)

static int error(const char *what)
{
    fprintf(stderr, "%s: %s (errno=%d)\n", what, strerror(errno), errno);
    return 1;
}

static unsigned number(const char *s)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (errno || !*s || *end || n < 1 || n > 2147483647UL) {
        fprintf(stderr, "invalid nonzero ID: %s\n", s);
        exit(2);
    }
    return (unsigned)n;
}

static int guard(int root)
{
    if (!root) {
        const char *uid = getenv("PARITY_SECURITY_TEST_UID");
        const char *gid = getenv("PARITY_SECURITY_TEST_GID");
        if (!uid || !gid || getuid() != number(uid) || geteuid() != number(uid) ||
            getgid() != number(gid) || getegid() != number(gid)) {
            fprintf(stderr, "ordinary-user identity guard refused\n");
            return 1;
        }
    }
    struct utsname u;
    const char *host = getenv("PARITY_SECURITY_GUEST_HOSTNAME");
    const char *release = getenv("PARITY_SECURITY_KERNEL_RELEASE");
    const char *disposable = getenv("PARITY_SECURITY_DISPOSABLE");
    struct rlimit core = {0, 0};
    if (!host || !*host || !release || !disposable || strcmp(disposable, "1") ||
        uname(&u) || strcmp(u.sysname, "Linux") || strcmp(u.nodename, host) ||
        strcmp(u.release, release) || strcmp(u.release, "6.12.0") ||
        (root ? (getuid() != 0 || geteuid() != 0) : (getuid() == 0 || geteuid() == 0))) {
        fprintf(stderr, "disposable Linux6.12 guest/credential guard refused\n");
        return 1;
    }
    if (setrlimit(RLIMIT_CORE, &core)) return error("disable owned helper core dumps");
    alarm(15);
    return 0;
}

static int caps(unsigned mask)
{
    struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct d[2] = {{0}};
    d[0].effective = d[0].permitted = mask;
    if (syscall(SYS_capset, &h, d)) return error("capset");
    memset(d, 0, sizeof(d));
    if (syscall(SYS_capget, &h, d)) return error("capget");
    if (d[0].effective != mask || d[0].permitted != mask || d[0].inheritable ||
        d[1].effective || d[1].permitted || d[1].inheritable) {
        fprintf(stderr, "unexpected helper capabilities\n");
        return 1;
    }
    return 0;
}

static int ordinary(unsigned uid, unsigned gid)
{
    if (setgroups(0, NULL) || setresgid(gid, gid, gid) || setresuid(uid, uid, uid))
        return error("drop child credentials");
    if (getuid() != uid || geteuid() != uid || getgid() != gid || getegid() != gid)
        return 1;
    return caps(0);
}

static int child_setup(void)
{
    /* The driver kills the entire command process group on timeout. */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL)) return error("child death signal");
    alarm(10);
    return 0;
}

static int wait_ok(pid_t pid)
{
    int status;
    if (waitpid(pid, &status, 0) != pid) return error("waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "child status=%d\n", status);
        return 1;
    }
    return 0;
}

static int access_file(const char *path, int flags, int denied)
{
    int fd = open(path, flags | O_CLOEXEC);
    if (denied) {
        int saved = errno;
        if (fd >= 0) close(fd);
        if (fd == -1 && saved == EACCES) return 0;
        fprintf(stderr, "expected EACCES path=%s fd=%d errno=%d\n", path, fd, saved);
        return 1;
    }
    if (fd < 0) return error(path);
    char c;
    ssize_t n = flags & O_WRONLY ? write(fd, "x", 1) : read(fd, &c, 1);
    int closed = close(fd);
    if (n != 1 || closed) return error("controlled file I/O");
    return 0;
}

static int file_pair(const char *allow, const char *deny, int enforce)
{
    return access_file(allow, O_RDONLY, 0) || access_file(allow, O_WRONLY | O_APPEND, 0) ||
           access_file(deny, O_RDONLY, enforce) ||
           access_file(deny, O_WRONLY | O_APPEND, enforce);
}

static int ll_add(int ruleset, const char *path, uint64_t rights)
{
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) return error(path);
    struct ll_path p = {rights, fd};
    int rc = syscall(SYS_landlock_add_rule, ruleset, 1, &p, 0);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc ? error("landlock_add_rule") : 0;
}

static int ll_net_add(int ruleset, unsigned port)
{
    struct ll_net rule = {LL_BIND_TCP | LL_CONNECT_TCP, port};
    return syscall(SYS_landlock_add_rule, ruleset, 2 /* LANDLOCK_RULE_NET_PORT */, &rule, 0)
        ? error("landlock_add_rule net port") : 0;
}

static int ll_reserve_port(int *socket_out, unsigned *port_out)
{
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return error("Landlock reserve socket");
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) ||
        getsockname(fd, (struct sockaddr *)&address, &size) || size != sizeof(address)) {
        close(fd);
        return error("Landlock reserve loopback port");
    }
    *socket_out = fd;
    *port_out = ntohs(address.sin_port);
    return 0;
}

static int ll_network(unsigned allowed, unsigned denied)
{
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int server = -1, client = -1, denied_client = -1, denied_server = -1, bad = 1;
    server = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    denied_client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    denied_server = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server < 0 || client < 0 || denied_client < 0 || denied_server < 0) {
        error("Landlock network sockets");
        goto done;
    }
    address.sin_port = htons((uint16_t)allowed);
    if (bind(server, (struct sockaddr *)&address, sizeof(address)) || listen(server, 1) ||
        connect(client, (struct sockaddr *)&address, sizeof(address))) {
        error("Landlock allowed bind/listen/connect");
        goto done;
    }
    address.sin_port = htons((uint16_t)denied);
    errno = 0;
    int connect_rc = connect(denied_client, (struct sockaddr *)&address, sizeof(address));
    int connect_errno = errno;
    errno = 0;
    int bind_rc = bind(denied_server, (struct sockaddr *)&address, sizeof(address));
    int bind_errno = errno;
    if (connect_rc != -1 || connect_errno != EACCES || bind_rc != -1 || bind_errno != EACCES) {
        fprintf(stderr, "Landlock network denial connect=%d/%d bind=%d/%d\n",
                connect_rc, connect_errno, bind_rc, bind_errno);
        goto done;
    }
    bad = 0;
done:
    if (server >= 0) close(server);
    if (client >= 0) close(client);
    if (denied_client >= 0) close(denied_client);
    if (denied_server >= 0) close(denied_server);
    return bad;
}

static int landlock(char **v, const char *self)
{
    if (ordinary(number(v[2]), number(v[3]))) return 1;
    int abi = syscall(SYS_landlock_create_ruleset, NULL, 0, 1);
    if (abi < 4) return error("Landlock filesystem/network ABI query");
    fprintf(stdout, "Landlock ABI=%d\n", abi);
    if (file_pair(v[0], v[1], 0)) return 1;
    int reserved_allowed = -1, reserved_denied = -1;
    unsigned allowed_port = 0, denied_port = 0;
    if (ll_reserve_port(&reserved_allowed, &allowed_port)) return 1;
    if (ll_reserve_port(&reserved_denied, &denied_port)) { close(reserved_allowed); return 1; }
    close(reserved_allowed); close(reserved_denied);
    struct ll_ruleset r = {LL_READ | LL_WRITE, LL_BIND_TCP | LL_CONNECT_TCP};
    int fd = syscall(SYS_landlock_create_ruleset, &r, sizeof(r), 0);
    if (fd < 0) return error("landlock_create_ruleset");
    int bad = ll_add(fd, v[0], LL_READ | LL_WRITE) || ll_add(fd, self, LL_READ) ||
              ll_net_add(fd, allowed_port);
    /* Resolve symlinks in the kernel, preserving Ubuntu's merged-/usr layout. */
    const char *libs[] = {"/lib", "/lib64", "/usr/lib", "/etc/ld.so.cache"};
    for (unsigned i = 0; !bad && i < sizeof(libs) / sizeof(libs[0]); ++i)
        bad = ll_add(fd, libs[i], LL_READ);
    if (!bad && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) bad = error("no_new_privs");
    if (!bad && syscall(SYS_landlock_restrict_self, fd, 0)) bad = error("landlock_restrict_self");
    close(fd);
    if (bad || file_pair(v[0], v[1], 1) || ll_network(allowed_port, denied_port)) return 1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) return error("fork Landlock inheritor");
    if (!pid) {
        if (child_setup() || file_pair(v[0], v[1], 1)) _exit(1);
        char allow[16], deny[16];
        snprintf(allow, sizeof(allow), "%u", allowed_port);
        snprintf(deny, sizeof(deny), "%u", denied_port);
        execl(self, self, "landlock-inherited", v[0], v[1], allow, deny, NULL);
        error("exec Landlock inheritor");
        _exit(1);
    }
    return wait_ok(pid);
}

static int exec_probe(const char *path, int denied)
{
    pid_t pid = fork();
    if (pid < 0) return error("fork exec probe");
    if (!pid) {
        if (child_setup()) _exit(1);
        execl(path, path, "exec-ok", NULL);
        int saved = errno;
        if (denied && saved == EACCES) _exit(0);
        error("controlled exec");
        _exit(1);
    }
    /* A successful exec must not satisfy a denied-exec probe. */
    int status;
    if (waitpid(pid, &status, 0) != pid) return error("wait exec probe");
    int wanted = denied ? 0 : 42;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != wanted) {
        fprintf(stderr, "exec probe denied=%d status=%d\n", denied, status);
        return 1;
    }
    return 0;
}

static int socket_probe(int type, int denied)
{
    int fd = socket(AF_INET, type | SOCK_CLOEXEC, 0);

    if (fd >= 0) {
        close(fd);
        if (!denied) return 0;
        fprintf(stderr, "AppArmor permitted a denied IPv4 socket type %d\n", type);
        return 1;
    }
    if (denied && errno == EACCES) return 0;
    return error("AppArmor IPv4 socket permission");
}

static int apparmor(char **v)
{
    if (caps(0)) return 1;
    FILE *f = fopen("/proc/self/attr/current", "r");
    if (!f) return error("AppArmor current label");
    char label[512];
    int ok = fgets(label, sizeof(label), f) != NULL;
    fclose(f);
    char expected[512];
    if (snprintf(expected, sizeof(expected), "%s (enforce)\n", v[4]) >= (int)sizeof(expected) ||
        !ok || strcmp(label, expected)) {
        fprintf(stderr, "expected enforcing AppArmor label\n");
        return 1;
    }
    int allowed = (int)number(v[5]);
    if (allowed != SOCK_STREAM && allowed != SOCK_DGRAM) return error("socket probe type");
    return file_pair(v[0], v[1], 1) || socket_probe(allowed, 0) ||
           socket_probe(allowed == SOCK_STREAM ? SOCK_DGRAM : SOCK_STREAM, 1) ||
           exec_probe(v[2], 0) || exec_probe(v[3], 1);
}

static int attach(pid_t target, int denied)
{
    errno = 0;
    long rc = ptrace(PTRACE_ATTACH, target, NULL, NULL);
    int saved = errno;
    if (rc < 0) {
        if (denied && saved == EPERM) return 0;
        return error("ptrace attach");
    }
    int status;
    if (waitpid(target, &status, 0) != target || !WIFSTOPPED(status)) return error("ptrace stop");
    if (ptrace(PTRACE_DETACH, target, NULL, NULL)) return error("ptrace detach");
    if (denied) {
        fprintf(stderr, "non-parent ptrace unexpectedly permitted\n");
        return 1;
    }
    return 0;
}

static int yama(char **v)
{
    if (ordinary(number(v[0]), number(v[1])) || prctl(PR_SET_DUMPABLE, 1)) return 1;
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return error("Yama pipe");
    pid_t target = fork();
    if (target < 0) { close(p[0]); close(p[1]); return error("fork tracee"); }
    if (!target) {
        close(p[0]);
        if (child_setup() || prctl(PR_SET_DUMPABLE, 1) || write(p[1], "R", 1) != 1) _exit(1);
        close(p[1]);
        for (;;) pause();
    }
    close(p[1]);
    char ready;
    int bad = read(p[0], &ready, 1) != 1 || ready != 'R';
    close(p[0]);
    if (!bad) bad = attach(target, 0);
    if (!bad) {
        pid_t sibling = fork();
        if (sibling < 0) bad = error("fork sibling tracer");
        else if (!sibling) _exit(child_setup() || attach(target, 1));
        else bad = wait_ok(sibling);
    }
    if (kill(target, SIGKILL)) bad = error("kill owned tracee");
    int status;
    if (waitpid(target, &status, 0) != target || !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL)
        bad = 1;
    return bad;
}

static int transition(char **v)
{
    unsigned src = number(v[1]), dst = number(v[2]);
    int is_gid = !strcmp(v[0], "gid");
    int denied = !strcmp(v[3], "deny");
    if ((!is_gid && strcmp(v[0], "uid")) || (strcmp(v[3], "deny") && strcmp(v[3], "allow")))
        return 1;
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return error("SafeSetID pipe");
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return error("fork transition"); }
    if (!pid) {
        close(p[0]);
        if (child_setup() || prctl(PR_SET_KEEPCAPS, 1) || setgroups(0, NULL) ||
            setresgid(src, src, src) || setresuid(src, src, src) ||
            caps((1U << CAP_SETUID) | (1U << CAP_SETGID))) _exit(1);
        if (getuid() != src || geteuid() != src || getgid() != src || getegid() != src) _exit(1);
        /* A killed setup must not be confused with an enforced transition. */
        if (write(p[1], "R", 1) != 1) _exit(1);
        close(p[1]);
        int rc = is_gid ? setresgid(dst, dst, dst) : setresuid(dst, dst, dst);
        if (rc) { error("set-ID transition returned"); _exit(1); }
        unsigned actual = is_gid ? getgid() : getuid();
        unsigned effective = is_gid ? getegid() : geteuid();
        _exit(actual == dst && effective == dst ? 0 : 1);
    }
    close(p[1]);
    char ready;
    int prepared = read(p[0], &ready, 1) == 1 && ready == 'R';
    close(p[0]);
    int status;
    if (waitpid(pid, &status, 0) != pid) return error("wait transition");
    if (!prepared || (denied ? (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) :
                                (!WIFEXITED(status) || WEXITSTATUS(status)))) {
        fprintf(stderr, "transition prepared=%d denied=%d status=%d\n", prepared, denied, status);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    const char *mode = argv[1];
    int internal = !strcmp(mode, "exec-ok") || !strcmp(mode, "landlock-inherited");
    int nonroot = internal || !strcmp(mode, "apparmor") || !strcmp(mode, "baseline");
    if (guard(!nonroot)) return 2;
    if (!strcmp(mode, "exec-ok") && argc == 2) return 42;
    if (!strcmp(mode, "landlock-inherited") && argc == 6)
        return caps(0) || file_pair(argv[2], argv[3], 1) ||
               ll_network(number(argv[4]), number(argv[5]));
    int rc;
    if (!strcmp(mode, "landlock") && argc == 6) rc = landlock(argv + 2, argv[0]);
    else if (!strcmp(mode, "yama") && argc == 4) rc = yama(argv + 2);
    else if (!strcmp(mode, "apparmor") && argc == 8) rc = apparmor(argv + 2);
    else if (!strcmp(mode, "transition") && argc == 6) rc = transition(argv + 2);
    else if (!strcmp(mode, "baseline") && argc == 6)
        rc = caps(0) || socket_probe(SOCK_STREAM, 0) || socket_probe(SOCK_DGRAM, 0) ||
             file_pair(argv[2], argv[3], 0) || exec_probe(argv[4], 0) || exec_probe(argv[5], 0);
    else { fprintf(stderr, "invalid helper arguments\n"); return 2; }
    printf("GUESTCHK %s %s\nGUESTCHK_DONE total=1 fail=%d\n", mode, rc ? "FAIL" : "PASS", !!rc);
    return rc ? 1 : 0;
}
