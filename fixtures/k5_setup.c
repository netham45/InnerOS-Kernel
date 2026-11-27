/* K5 gate environment helper (static Linux binary, run by SPAWN before a gate fixture).
 *
 *   k5_setup tty     /dev/ptmx, /dev/tty and a "newinstance" devpts on /dev/pts (what the old gate's devtmpfs+devpts gave)
 *   k5_setup desktop devtmpfs on /dev (kmod_init's tmpfs /dev only has null/console): /dev/dri, /dev/uinput, /dev/input, /dev/snd
 *   k5_setup socket  loopback interface up (the old gate's lkl_if_up(1)); Linux assigns 127.0.0.1/8 itself
 *
 * It is setup only: the gates' assertions live in the gate fixtures and in scripts/core-k5.py.  One JSON line per result;
 * exit status 0 only if every step succeeded.  Mounts and nodes persist in PID 1's mount namespace for the later fixture. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int
step(const char *name, int status)
{
    printf("{\"fixture\":\"k5_setup\",\"check\":\"%s\",\"ok\":%s,\"errno\":%d}\n", name, status == 0 ? "true" : "false",
        status == 0 ? 0 : errno);
    fflush(stdout);
    return status;
}

static int
node(const char *path, unsigned major_number, unsigned minor_number)
{
    int status = mknod(path, S_IFCHR | 0666, makedev(major_number, minor_number));
    if (status != 0 && errno == EEXIST)
        status = 0;
    if (status == 0)
        status = chmod(path, 0666);
    return status;
}

static int
setup_tty(void)
{
    int status = 0;
    status |= step("mknod-ptmx", node("/dev/ptmx", 5, 2));
    status |= step("mknod-tty", node("/dev/tty", 5, 0));
    int made = mkdir("/dev/pts", 0755);
    status |= step("mkdir-pts", made != 0 && errno != EEXIST ? -1 : 0);
    status |= step("mount-devpts", mount("devpts", "/dev/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=0620"));
    return status;
}

static int
setup_socket(void)
{
    struct ifreq request;
    int control = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (step("control-socket", control < 0 ? -1 : 0) != 0)
        return 1;
    memset(&request, 0, sizeof(request));
    strncpy(request.ifr_name, "lo", IFNAMSIZ - 1);
    int status = step("get-flags", ioctl(control, SIOCGIFFLAGS, &request));
    if (status == 0) {
        request.ifr_flags |= IFF_UP | IFF_RUNNING;
        status = step("set-up", ioctl(control, SIOCSIFFLAGS, &request));
    }
    close(control);
    return status != 0;
}

static int
setup_desktop(void)
{
    return step("mount-devtmpfs", mount("devtmpfs", "/dev", "devtmpfs", 0, "mode=0755")) != 0;
}

/* Diagnostic: how does a read of an empty console stdin behave (flags, blocking, result)?  Prints one JSON line. */
static int
stdin_probe(void)
{
    char byte = 0;
    int flags = fcntl(0, F_GETFL), tries;
    struct timespec before, after, pause = { 0, 100000000L };
    ssize_t got = -1;
    int saved = 0;

    clock_gettime(CLOCK_MONOTONIC, &before);
    for (tries = 0; tries < 100; tries++) {         /* up to 10 s; the controller feeds one byte meanwhile */
        got = read(0, &byte, 1);
        saved = errno;
        if (got >= 0 || (saved != EAGAIN && saved != EINTR))
            break;
        nanosleep(&pause, NULL);
    }
    clock_gettime(CLOCK_MONOTONIC, &after);
    printf("{\"fixture\":\"k5_setup\",\"check\":\"stdin-probe\",\"flags\":%d,\"result\":%zd,\"errno\":%d,\"byte\":%d,\"tries\":%d,\"ms\":%ld}\n", flags, got,
        got < 0 ? saved : 0, byte, tries, (long)((after.tv_sec - before.tv_sec) * 1000 + (after.tv_nsec - before.tv_nsec) / 1000000));
    fflush(stdout);
    return 0;
}

/* Diagnostic for the socket gate's stage 3: SCM_CREDENTIALS round trip on an AF_UNIX pair, printed field by field. */
static int
scm_probe(void)
{
    int pair[2], one = 1;
    char data[8] = "abcdefgh", control[CMSG_SPACE(sizeof(struct ucred))];
    struct iovec iov = { data, sizeof(data) };
    struct msghdr send = { .msg_iov = &iov, .msg_iovlen = 1 }, recv = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control,
        .msg_controllen = sizeof(control) };
    ssize_t sent, got;
    struct ucred *cred = NULL;
    struct cmsghdr *c;

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0 || setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof(one)) != 0)
        return step("socketpair", -1);
    sent = sendmsg(pair[0], &send, MSG_NOSIGNAL);
    got = recvmsg(pair[1], &recv, MSG_DONTWAIT);
    c = CMSG_FIRSTHDR(&recv);
    if (c != NULL && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS)
        cred = (struct ucred *)CMSG_DATA(c);
    printf("{\"fixture\":\"k5_setup\",\"check\":\"scm-probe\",\"sent\":%zd,\"got\":%zd,\"controllen\":%zu,\"level\":%d,\"type\":%d,"
        "\"cred_pid\":%d,\"cred_uid\":%u,\"cred_gid\":%u,\"getpid\":%d,\"getuid\":%u,\"getgid\":%u,\"flags\":%d}\n", sent, got,
        (size_t)recv.msg_controllen, c ? c->cmsg_level : -1, c ? c->cmsg_type : -1, cred ? cred->pid : -1, cred ? cred->uid : 0, cred ? cred->gid : 0,
        getpid(), getuid(), getgid(), recv.msg_flags);
    fflush(stdout);
    return 0;
}

int
main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "tty") == 0)
        return setup_tty() != 0;
    if (argc == 2 && strcmp(argv[1], "scm-probe") == 0)
        return scm_probe();
    if (argc == 2 && strcmp(argv[1], "stdin-probe") == 0)
        return stdin_probe();
    if (argc == 2 && strcmp(argv[1], "desktop") == 0)
        return setup_desktop();
    if (argc == 2 && strcmp(argv[1], "socket") == 0)
        return setup_socket();
    fprintf(stderr, "usage: k5_setup tty|socket|desktop\n");
    return 2;
}
