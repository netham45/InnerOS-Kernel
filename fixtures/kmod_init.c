#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* A real Linux PID 1, not a native runner. BOOT mounts the authenticated root
 * and fixture disk first. Volatile Linux mounts keep that root immutable. */
static void notified(int signo) { (void)signo; }

static bool mount_fs(const char *source, const char *path, const char *type,
    unsigned long flags, const char *data)
{
    if (mount(source, path, type, flags, data) == 0) return true;
    /* A mount already established by BOOT is usable; no synthetic devices. */
    return errno == EBUSY;
}

static bool node(const char *path, unsigned major_number, unsigned minor_number)
{
    if (mknod(path, S_IFCHR | 0600, makedev(major_number, minor_number)) == 0) return true;
    if (errno != EEXIST) return false;
    struct stat status;
    return stat(path, &status) == 0 && S_ISCHR(status.st_mode) &&
        status.st_rdev == makedev(major_number, minor_number);
}

static bool service_proof(pid_t child, uint32_t *parent)
{
    unsigned char bytes[16];
    size_t count = 0;
    int fd = open("/run/lkl-service-proof", O_RDONLY);
    if (fd < 0) return false;
    while (count < sizeof(bytes)) {
        ssize_t amount = read(fd, bytes + count, sizeof(bytes) - count);
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) { close(fd); return false; }
        count += (size_t)amount;
    }
    unsigned char extra;
    ssize_t tail = read(fd, &extra, 1);
    close(fd);
    uint64_t magic;
    uint32_t pid;
    memcpy(&magic, bytes, sizeof(magic));
    memcpy(&pid, bytes + 8, sizeof(pid));
    memcpy(parent, bytes + 12, sizeof(*parent));
    return tail == 0 && magic == UINT64_C(0x4c4b4c5356435031) &&
        pid == (uint32_t)child && *parent == 1;
}
static bool enable_core_dumps(void)
{
    static const char pattern[] = "/mnt/crash/core.%e.%p.%t\n";
    int fd;
    ssize_t written;

    if (mkdir("/mnt/crash", 0700) != 0 && errno != EEXIST) return false;
    fd = open("/proc/sys/kernel/core_pattern", O_WRONLY);
    if (fd < 0) return false;
    written = write(fd, pattern, sizeof(pattern) - 1);
    if (close(fd) != 0 || written != sizeof(pattern) - 1) return false;
    struct rlimit limit = { RLIM_INFINITY, RLIM_INFINITY };
    return setrlimit(RLIMIT_CORE, &limit) == 0;
}



int main(int argc, char **argv)
{
    const char *service = NULL;
    bool core_dumps = argc == 2 && strcmp(argv[1], "--core-dumps") == 0;
    if (argc == 3 && strcmp(argv[1], "--service") == 0) service = argv[2];
    else if (argc != 1 && !core_dumps) return 2;
    if (getpid() != 1) {
        static const char error[] = "{\"fixture\":\"kmod_init\",\"event\":\"not_pid1\",\"ok\":false,\"exit_status\":1,\"timed_out\":false}\n";
        ssize_t written = write(2, error, sizeof(error)-1);
        (void)written;
        return 1;
    }
    bool setup = mount_fs("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777,size=16777216") &&
        mount_fs("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=4194304") &&
        mount_fs("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) &&
        mount_fs("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755,size=4194304") &&
        node("/dev/null", 1, 3) && node("/dev/console", 5, 1);
    if (setup && core_dumps) setup = enable_core_dumps();
    int input = setup ? open("/dev/null", O_RDONLY) : -1;
    int output = setup ? open("/dev/console", O_WRONLY) : -1;
    setup = setup && input >= 0 && output >= 0;
    if (setup) {
        setup = dup2(input, 0) == 0 && dup2(output, 1) == 1 && dup2(output, 2) == 2;
        if (input > 2) close(input);
        if (output > 2) close(output);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction action = { .sa_handler = notified };
    sigemptyset(&action.sa_mask);
    sigset_t signals;
    sigemptyset(&signals);
    const int observed[] = { SIGCHLD, SIGTERM, SIGINT, SIGHUP };
    for (unsigned n = 0; n < sizeof(observed)/sizeof(observed[0]); ++n) {
        if (sigaction(observed[n], &action, NULL) != 0) setup = false;
        sigaddset(&signals, observed[n]);
    }
    if (sigprocmask(SIG_BLOCK, &signals, NULL) != 0) setup = false;
    printf("{\"fixture\":\"kmod_init\",\"event\":\"ready\",\"ok\":%s,\"linux_pid\":1,\"uid\":%lu,\"gid\":%lu,\"exit_status\":%d,\"timed_out\":false}\n",
        setup ? "true" : "false", (unsigned long)getuid(), (unsigned long)getgid(), setup ? 0 : 1);
    pid_t service_pid = -1;
    if (setup && service != NULL) {
        service_pid = fork();
        if (service_pid == 0) {
            sigset_t empty;
            sigemptyset(&empty);
            if (sigprocmask(SIG_SETMASK, &empty, NULL) != 0) _exit(126);
            printf("{\"fixture\":\"kmod_init\",\"event\":\"service_child\",\"linux_pid\":%ld,\"linux_ppid\":%ld}\n",
                (long)getpid(), (long)getppid());
            fflush(stdout);
            execl(service, service, (char *)NULL);
            printf("{\"fixture\":\"kmod_init\",\"event\":\"service_exec_error\",\"ok\":false,\"errno\":%d}\n", errno);
            fflush(stdout);
            _exit(127);
        }
        if (service_pid < 0)
            printf("{\"fixture\":\"kmod_init\",\"event\":\"service_exit\",\"ok\":false,\"fork_errno\":%d,\"wait_status\":-1,\"exit_status\":1,\"timed_out\":false}\n", errno);
    }
    /* Never exit PID 1 and panic Linux, even on setup failure. The controller
     * sees ok:false and HALT owns teardown. No host process supervises users. */
    for (;;) {
        int status;
        pid_t child;
        while ((child = waitpid(-1, &status, WNOHANG)) > 0) {
            printf("{\"fixture\":\"kmod_init\",\"event\":\"reaped\",\"linux_pid\":1,\"child_linux_pid\":%ld,\"wait_status\":%d}\n",
                (long)child, status);
            if (child == service_pid) {
                uint32_t service_parent = 0;
                bool proof = service_proof(child, &service_parent);
                bool success = WIFEXITED(status) && WEXITSTATUS(status) == 0 && proof;
                printf("{\"fixture\":\"kmod_init\",\"event\":\"service_exit\",\"ok\":%s,\"linux_pid\":1,\"child_linux_pid\":%ld,\"child_linux_ppid\":%u,\"wait_status\":%d,\"exit_status\":%d,\"term_signal\":%d,\"proof_valid\":%s,\"timed_out\":false}\n",
                    success ? "true" : "false", (long)child, service_parent, status,
                    WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                    WIFSIGNALED(status) ? WTERMSIG(status) : 0, proof ? "true" : "false");
                service_pid = -1;
            }
        }
        if (child < 0 && errno != ECHILD && errno != EINTR)
            printf("{\"fixture\":\"kmod_init\",\"event\":\"wait_error\",\"ok\":false,\"errno\":%d}\n", errno);
        int signo = sigwaitinfo(&signals, NULL);
        if (signo < 0 && errno == EINTR) continue;
        if (signo != SIGCHLD)
            printf("{\"fixture\":\"kmod_init\",\"event\":\"signal\",\"signal\":%d}\n", signo);
    }
}
