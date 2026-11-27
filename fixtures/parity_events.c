/* Guarded disposable-Linux-guest fixtures; no host feature qualification.
 * Build: cc -O2 -Wall -Wextra fixtures/parity_events.c -o parity-events
 * Run through fixtures/guest-checks/parity-events.py, as guest root.
 * Linux 6.12 UAPI, libc, procfs maps/smaps and /bin/true are required.
 * Configfs uses only a newly-created, permanently disabled netconsole target.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/cn_proc.h>
#include <linux/connector.h>
#include <linux/magic.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fanotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif
#define WAIT_MS 4000
#define TEST_ID 65534
/* Linux v6.12 fs/configfs/mount.c; intentionally not exported by magic.h. */
#define PARITY_CONFIGFS_SUPER_MAGIC 0x62656570
#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s (errno=%d: %s)\n", __func__, __LINE__, \
            #expr, errno, strerror(errno)); goto out; } } while (0)

static volatile sig_atomic_t cancelled;
static int supervisor_fd = -1;
static uint32_t request_ack;
static void interrupt(int sig) { cancelled = sig; }

static int64_t milliseconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int readable(int fd, int64_t deadline, short allowed)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    while (!cancelled) {
        int64_t now = milliseconds();
        if (now < 0 || now >= deadline) { errno = ETIMEDOUT; return -1; }
        int n = poll(&p, 1, (int)(deadline - now));
        if (n < 0 && errno == EINTR) continue;
        if (n != 1 || !(p.revents & POLLIN) || (p.revents & ~allowed)) {
            errno = n == 0 ? ETIMEDOUT : EIO;
            return -1;
        }
        return 0;
    }
    errno = EINTR;
    return -1;
}

static int reap(pid_t *pid, int expected)
{
    int status;
    int64_t deadline = milliseconds() + WAIT_MS;
    while (!cancelled) {
        pid_t n = waitpid(*pid, &status, WNOHANG);
        if (n == *pid) {
            *pid = -1;
            return WIFEXITED(status) && WEXITSTATUS(status) == expected ? 0 : -1;
        }
        if (n < 0 || milliseconds() >= deadline) return -1;
        struct timespec delay = { .tv_nsec = 10000000 };
        nanosleep(&delay, NULL);
    }
    return -1;
}

static int stop_child(pid_t *pid)
{
    if (*pid <= 0) return 0;
    if (kill(*pid, SIGKILL) && errno != ESRCH) return -1;
    /* A killed owned child is reaped with a bounded WNOHANG wait too. */
    int status;
    int64_t end = milliseconds() + WAIT_MS;
    for (;;) {
        pid_t n = waitpid(*pid, &status, WNOHANG);
        if (n == *pid || (n < 0 && errno == ECHILD)) { *pid = -1; return 0; }
        if (n < 0 || milliseconds() >= end) return -1;
        struct timespec delay = { .tv_nsec = 10000000 };
        nanosleep(&delay, NULL);
    }
}

static int drop_ids(void)
{
    return setgroups(0, NULL) || setresgid(TEST_ID, TEST_ID, TEST_ID) ||
           setresuid(TEST_ID, TEST_ID, TEST_ID) ? -1 : 0;
}

static int fs_type(const char *root, long type)
{
    struct statfs fs;
    return statfs(root, &fs) == 0 && fs.f_type == type;
}

static int fan_event(int group, pid_t child, uint64_t mask, const struct stat *file,
                     unsigned response)
{
    union { struct fanotify_event_metadata align; char bytes[4096]; } buffer;
    if (readable(group, milliseconds() + WAIT_MS, POLLIN)) return -1;
    ssize_t size = read(group, buffer.bytes, sizeof(buffer.bytes));
    if (size < (ssize_t)sizeof(struct fanotify_event_metadata)) return -1;
    struct fanotify_event_metadata *m = (void *)buffer.bytes;
    int good = size == (ssize_t)sizeof(*m) && m->event_len == sizeof(*m) &&
        m->metadata_len == sizeof(*m) && m->vers == FANOTIFY_METADATA_VERSION &&
        m->reserved == 0 && m->mask == mask && m->pid == child && m->fd >= 0;
    struct stat actual;
    if (m->fd >= 0) {
        good = good && fstat(m->fd, &actual) == 0 && actual.st_dev == file->st_dev &&
            actual.st_ino == file->st_ino;
        if (response) {
            struct fanotify_response answer = { .fd = m->fd, .response = response };
            if (write(group, &answer, sizeof(answer)) != (ssize_t)sizeof(answer)) good = 0;
        }
        if (close(m->fd)) good = 0;
    }
    if (!good) fprintf(stderr, "invalid/lost/unexpected fanotify event mask=%llx pid=%d size=%zd\n",
                       (unsigned long long)m->mask, m->pid, size);
    return good ? 0 : -1;
}

static int fanotify_case(const char *root, int permission)
{
    int rc = -1, file = -1, group = -1, pipefd[2] = {-1, -1}, owned = 0;
    pid_t child = -1;
    char path[4096];
    struct stat st;
    REQUIRE(fs_type(root, TMPFS_MAGIC));
    REQUIRE(snprintf(path, sizeof(path), "%s/probe", root) < (int)sizeof(path));
    file = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    REQUIRE(file >= 0);
    owned = 1;
    REQUIRE(write(file, "p", 1) == 1 && fstat(file, &st) == 0);
    REQUIRE(close(file) == 0); file = -1;
    group = fanotify_init((permission ? FAN_CLASS_CONTENT : FAN_CLASS_NOTIF) |
                          FAN_CLOEXEC | FAN_NONBLOCK, O_RDONLY | O_CLOEXEC);
    REQUIRE(group >= 0);
    REQUIRE(fanotify_mark(group, FAN_MARK_ADD | FAN_MARK_MOUNT,
                         permission ? FAN_OPEN_PERM : FAN_OPEN, AT_FDCWD, root) == 0);
    for (int attempt = 0; attempt < (permission ? 2 : 1); ++attempt) {
        REQUIRE(pipe2(pipefd, O_CLOEXEC) == 0);
        child = fork(); REQUIRE(child >= 0);
        if (!child) {
            close(pipefd[0]); close(group);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            int error = fd < 0 ? errno : 0;
            if (fd >= 0) {
                char byte;
                if (read(fd, &byte, 1) != 1 || byte != 'p') error = EIO;
                if (close(fd)) error = EIO;
            }
            _exit(write(pipefd[1], &error, sizeof(error)) == (ssize_t)sizeof(error) ? 0 : 91);
        }
        close(pipefd[1]); pipefd[1] = -1;
        REQUIRE(fan_event(group, child, permission ? FAN_OPEN_PERM : FAN_OPEN, &st,
                          permission ? (attempt ? FAN_DENY : FAN_ALLOW) : 0) == 0);
        REQUIRE(readable(pipefd[0], milliseconds() + WAIT_MS, POLLIN | POLLHUP) == 0);
        int error = -1;
        REQUIRE(read(pipefd[0], &error, sizeof(error)) == (ssize_t)sizeof(error));
        REQUIRE(error == (permission && attempt ? EPERM : 0)); /* FAN_DENY returns EPERM */
        REQUIRE(reap(&child, 0) == 0);
        REQUIRE(close(pipefd[0]) == 0); pipefd[0] = -1;
        struct pollfd pending = { .fd = group, .events = POLLIN };
        REQUIRE(poll(&pending, 1, 0) == 0);
    }
    rc = 0;
out:
    /* Closing the permission group releases any blocked open before killing. */
    if (group >= 0 && close(group)) rc = -1;
    if (stop_child(&child)) rc = -1;
    if (file >= 0 && close(file)) rc = -1;
    for (int i = 0; i < 2; ++i) if (pipefd[i] >= 0 && close(pipefd[i])) rc = -1;
    if (owned && unlink(path)) rc = -1;
    return rc;
}

static int mapping_name(void *address, const char *name)
{
    const char *files[] = { "/proc/self/maps", "/proc/self/smaps" };
    for (unsigned i = 0; i < 2; ++i) {
        FILE *f = fopen(files[i], "re");
        if (!f) return -1;
        char *line = NULL;
        size_t capacity = 0;
        int found = 0;
        while (getline(&line, &capacity, f) >= 0) {
            unsigned long start, end;
            if (sscanf(line, "%lx-%lx", &start, &end) != 2 ||
                (uintptr_t)address < start || (uintptr_t)address >= end) continue;
            char expected[128];
            if (name) {
                snprintf(expected, sizeof(expected), "[anon:%s]\n", name);
                char *label = strstr(line, "[anon:");
                found = label && strcmp(label, expected) == 0;
            } else found = strstr(line, "[anon:") == NULL;
            break;
        }
        free(line);
        int error = ferror(f);
        if (fclose(f) || error || !found) return -1;
    }
    return 0;
}

static int name_vma(void *address, size_t size, const char *name)
{
    return prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, (unsigned long)address,
                 (unsigned long)size, (unsigned long)name);
}

static int vma_case(void)
{
    int rc = -1;
    long page = sysconf(_SC_PAGESIZE);
    void *area = MAP_FAILED;
    REQUIRE(page > 0);
    /* Guard pages prevent adjacent anonymous VMAs from obscuring the range. */
    area = mmap(NULL, (size_t)page * 3, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(area != MAP_FAILED);
    char *middle = (char *)area + page;
    REQUIRE(mprotect(middle, page, PROT_READ | PROT_WRITE) == 0);
    *middle = 'v';
    REQUIRE(name_vma(middle, page, "parity-first") == 0);
    REQUIRE(mapping_name(middle, "parity-first") == 0);
    REQUIRE(name_vma(middle, page, "parity-renamed") == 0);
    REQUIRE(mapping_name(middle, "parity-renamed") == 0);
    const char *invalid[] = { "bad[name", "bad]name", "bad\\name", "bad`name", "bad\nname" };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        errno = 0;
        REQUIRE(name_vma(middle, page, invalid[i]) == -1 && errno == EINVAL);
        REQUIRE(mapping_name(middle, "parity-renamed") == 0);
    }
    char longname[81]; memset(longname, 'x', 80); longname[80] = 0;
    errno = 0;
    REQUIRE(name_vma(middle, page, longname) == -1 && errno == EINVAL);
    errno = 0;
    REQUIRE(name_vma(middle + 1, page, "unaligned") == -1 && errno == EINVAL);
    errno = 0;
    REQUIRE(name_vma(middle, page, (const char *)1) == -1 && errno == EFAULT);
    REQUIRE(mapping_name(middle, "parity-renamed") == 0);
    REQUIRE(name_vma(middle, page, NULL) == 0 && mapping_name(middle, NULL) == 0);
    /* An owned unmapped hole, not a guessed address. */
    REQUIRE(munmap(middle, page) == 0);
    errno = 0;
    REQUIRE(name_vma(middle, page, "hole") == -1 && errno == ENOMEM);
    rc = 0;
out:
    if (area != MAP_FAILED && munmap(area, (size_t)page * 3)) rc = -1;
    return rc;
}

/* Transfer a reference before LISTEN, and wait until a detached, recorded cleanup
 * owner holds this socket and its sender pidfd. That owner survives caller timeout
 * and issues final IGNORE only after actual sender termination, never on timeout.
 */
static int retain_connector(int fd)
{
    /* Resolve self while alive, never ask the receiver to reopen a numeric PID. */
    int owner = (int)syscall(SYS_pidfd_open, getpid(), 0);
    if (owner < 0) return -1;
    uint32_t registration[2] = { 1, (uint32_t)getpgrp() };
    int descriptors[2] = { fd, owner };
    struct iovec iov = { .iov_base = registration, .iov_len = sizeof(registration) };
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(descriptors))]; } control;
    memset(&control, 0, sizeof(control));
    struct msghdr message = { .msg_iov = &iov, .msg_iovlen = 1,
                             .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes) };
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(descriptors));
    memcpy(CMSG_DATA(header), descriptors, sizeof(descriptors));
    ssize_t sent = sendmsg(supervisor_fd, &message, MSG_NOSIGNAL);
    int error = errno;
    if (close(owner)) return -1;
    errno = error;
    if (sent != (ssize_t)sizeof(registration) ||
        readable(supervisor_fd, milliseconds() + WAIT_MS, POLLIN)) return -1;
    char byte;
    return recv(supervisor_fd, &byte, 1, 0) == 1 && byte == 'R' ? 0 : -1;
}

static int connector_open(unsigned groups)
{
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_CONNECTOR);
    if (fd < 0) return -1;
    struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_pid = 0,
                                  .nl_groups = groups };
    int size = 1024 * 1024;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) ||
        bind(fd, (struct sockaddr *)&address, sizeof(address)) ||
        (groups == (1U << (CN_IDX_PROC - 1)) && retain_connector(fd))) {
        int error = errno; close(fd); errno = error; return -1;
    }
    return fd;
}

static int connector_control(int fd, enum proc_cn_mcast_op op)
{
    union { struct nlmsghdr align; unsigned char bytes[NLMSG_SPACE(sizeof(struct cn_msg) + sizeof(op))]; } request;
    memset(&request, 0, sizeof(request));
    struct nlmsghdr *h = (void *)request.bytes;
    h->nlmsg_len = NLMSG_LENGTH(sizeof(struct cn_msg) + sizeof(op));
    h->nlmsg_type = NLMSG_DONE;
    struct sockaddr_nl own;
    socklen_t own_size = sizeof(own);
    if (getsockname(fd, (struct sockaddr *)&own, &own_size) || own_size != sizeof(own)) return -1;
    h->nlmsg_pid = own.nl_pid;
    struct cn_msg *msg = NLMSG_DATA(h);
    msg->id.idx = CN_IDX_PROC; msg->id.val = CN_VAL_PROC;
    msg->seq = 17; msg->ack = request_ack; msg->len = sizeof(op);
    memcpy(msg->data, &op, sizeof(op));
    struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
    return sendto(fd, h, h->nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) ==
        (ssize_t)h->nlmsg_len ? 0 : -1;
}

struct sequence { uint32_t last[4096]; unsigned char seen[4096]; };

/* Every datagram/header/flag is checked. ENOBUFS, OVERRUN, truncation and per-CPU
 * sequence gaps are errors, not a reason to skip missing events.
 */
static int connector_receive(int fd, struct proc_event *event, struct sequence *sequence,
                             uint32_t *ack, int64_t deadline)
{
    union { struct nlmsghdr align; unsigned char bytes[4096]; } buffer;
    struct sockaddr_nl source;
    struct iovec iov = { .iov_base = buffer.bytes, .iov_len = sizeof(buffer.bytes) };
    struct msghdr receive = { .msg_name = &source, .msg_namelen = sizeof(source),
                             .msg_iov = &iov, .msg_iovlen = 1 };
    if (readable(fd, deadline, POLLIN)) return -1;
    ssize_t n = recvmsg(fd, &receive, 0);
    if (n < (ssize_t)NLMSG_HDRLEN || receive.msg_flags ||
        receive.msg_namelen != sizeof(source) || source.nl_family != AF_NETLINK ||
        source.nl_pid != 0 || source.nl_groups != (1U << (CN_IDX_PROC - 1))) return -1;
    struct nlmsghdr *h = (void *)buffer.bytes;
    if (h->nlmsg_len != (unsigned)n || h->nlmsg_flags || h->nlmsg_type != NLMSG_DONE ||
        h->nlmsg_pid != 0 || h->nlmsg_len != NLMSG_LENGTH(sizeof(struct cn_msg) + sizeof(*event))) return -1;
    struct cn_msg *msg = NLMSG_DATA(h);
    if (msg->id.idx != CN_IDX_PROC || msg->id.val != CN_VAL_PROC || msg->flags ||
        msg->len != sizeof(*event) || h->nlmsg_seq != msg->seq) return -1;
    memcpy(event, msg->data, sizeof(*event));
    if (!event->timestamp_ns || event->cpu >= 4096) return -1;
    if (sequence->seen[event->cpu] && msg->seq != sequence->last[event->cpu] + 1) {
        fprintf(stderr, "connector loss/duplicate cpu=%u previous=%u current=%u\n",
                event->cpu, sequence->last[event->cpu], msg->seq);
        return -1;
    }
    sequence->seen[event->cpu] = 1; sequence->last[event->cpu] = msg->seq;
    *ack = msg->ack;
    if (event->what == PROC_EVENT_NONE)
        return event->event_data.ack.err <= 4095 ? 0 : -1;
    if (msg->ack) return -1;
    switch (event->what) {
    case PROC_EVENT_FORK: case PROC_EVENT_EXEC: case PROC_EVENT_UID:
    case PROC_EVENT_GID: case PROC_EVENT_SID: case PROC_EVENT_PTRACE:
    case PROC_EVENT_COMM: case PROC_EVENT_COREDUMP: case PROC_EVENT_EXIT: return 0;
    default: return -1;
    }
}

static int connector_ack(int fd, struct sequence *sequence)
{
    struct proc_event event;
    uint32_t ack;
    int64_t deadline = milliseconds() + WAIT_MS;
    for (;;) {
        if (connector_receive(fd, &event, sequence, &ack, deadline)) return -1;
        /* ACKs are multicast; unrelated subscriptions share this sequence stream. */
        if (event.what == PROC_EVENT_NONE && ack == request_ack + 1)
            return event.event_data.ack.err == 0 ? 0 : -1;
    }
}

static int connector_unprivileged(void)
{
    if (drop_ids()) return 81;
    /* v6.12 deliberately permits unprivileged PROC group subscription. */
    int fd = connector_open(1U << (CN_IDX_PROC - 1));
    if (fd < 0) return 82;
    int status = 82, listening = 0;
    struct sequence sequence = {0};
    if (connector_control(fd, PROC_CN_MCAST_LISTEN)) goto out;
    listening = 1;
    if (connector_ack(fd, &sequence)) goto out;
    if (connector_control(fd, PROC_CN_MCAST_IGNORE)) goto out;
    listening = 0;
    /* cn_proc_ack emits no ACK after removal of the final listener. */
    if (close(fd)) { fd = -1; status = 83; goto out; }
    fd = -1;
    errno = 0;
    fd = connector_open(1U << CN_IDX_PROC); /* unrelated group requires CAP_NET_ADMIN */
    status = fd >= 0 ? 84 : (errno == EPERM ? 0 : 85);
out:
    if (listening && connector_control(fd, PROC_CN_MCAST_IGNORE)) status = 83;
    if (fd >= 0 && close(fd)) status = 83;
    return status;
}

static int connector_privilege_case(void)
{
    int rc = -1;
    pid_t child = fork();
    REQUIRE(child >= 0);
    if (!child) _exit(connector_unprivileged());
    REQUIRE(reap(&child, 0) == 0);
    rc = 0;
out:
    if (stop_child(&child)) rc = -1;
    return rc;
}

static int connector_events_case(void)
{
    int rc = -1, fd = -1, listening = 0;
    pid_t child = -1;
    struct sequence sequence = {0};
    struct proc_event event;
    fd = connector_open(1U << (CN_IDX_PROC - 1)); REQUIRE(fd >= 0);
    REQUIRE(connector_control(fd, PROC_CN_MCAST_LISTEN) == 0); listening = 1;
    REQUIRE(connector_ack(fd, &sequence) == 0);
    child = fork(); REQUIRE(child >= 0);
    if (!child) {
        close(fd);
        if (drop_ids()) _exit(86);
        execl("/bin/true", "true", (char *)NULL);
        _exit(87);
    }
    unsigned observed = 0;
    int64_t deadline = milliseconds() + WAIT_MS;
    while (observed != 31) {
        uint32_t ack;
        REQUIRE(connector_receive(fd, &event, &sequence, &ack, deadline) == 0);
        unsigned bit = 0;
        switch (event.what) {
        case PROC_EVENT_NONE: continue; /* Validated/accounted unrelated ACK. */
        case PROC_EVENT_FORK:
            if (event.event_data.fork.child_pid != child) break;
            REQUIRE(event.event_data.fork.child_tgid == child &&
                    event.event_data.fork.parent_pid == getpid() &&
                    event.event_data.fork.parent_tgid == getpid());
            bit = 1; break;
        case PROC_EVENT_GID: case PROC_EVENT_UID:
            if (event.event_data.id.process_pid != child) break;
            REQUIRE(event.event_data.id.process_tgid == child &&
                    event.event_data.id.r.ruid == TEST_ID && event.event_data.id.e.euid == TEST_ID);
            bit = event.what == PROC_EVENT_GID ? 2 : 4; break;
        case PROC_EVENT_EXEC:
            if (event.event_data.exec.process_pid != child) break;
            REQUIRE(event.event_data.exec.process_tgid == child);
            bit = 8; break;
        case PROC_EVENT_EXIT:
            if (event.event_data.exit.process_pid != child) break;
            REQUIRE(event.event_data.exit.process_tgid == child &&
                    event.event_data.exit.exit_code == 0 && event.event_data.exit.exit_signal == SIGCHLD &&
                    event.event_data.exit.parent_pid == getpid() &&
                    event.event_data.exit.parent_tgid == getpid());
            bit = 16; break;
        case PROC_EVENT_COMM:
            if (event.event_data.comm.process_pid == child) {
                static const char expected[16] = "true";
                REQUIRE(event.event_data.comm.process_tgid == child &&
                        memcmp(event.event_data.comm.comm, expected, sizeof(expected)) == 0);
            }
            break;
        default:
            /* SID/ptrace/coredump for our child were not requested. */
            REQUIRE(event.event_data.exec.process_pid != child);
            break;
        }
        if (bit) {
            REQUIRE(!(observed & bit));
            REQUIRE((bit == 1 && observed == 0) || (bit == 2 && observed == 1) ||
                    (bit == 4 && observed == 3) || (bit == 8 && observed == 7) ||
                    (bit == 16 && observed == 15));
            observed |= bit;
        }
    }
    REQUIRE(reap(&child, 0) == 0);
    REQUIRE(connector_control(fd, PROC_CN_MCAST_IGNORE) == 0);
    listening = 0; /* The final unsubscribe has no ACK in upstream 6.12. */
    rc = 0;
out:
    if (stop_child(&child)) rc = -1;
    if (fd >= 0) {
        if (listening && connector_control(fd, PROC_CN_MCAST_IGNORE)) rc = -1;
        if (close(fd)) rc = -1;
    }
    return rc;
}

static int connector_loss_case(void)
{
    int rc = -1, fd = -1, listening = 0;
    pid_t child = -1;
    struct sequence sequence = {0};
    fd = connector_open(1U << (CN_IDX_PROC - 1)); REQUIRE(fd >= 0);
    REQUIRE(connector_control(fd, PROC_CN_MCAST_LISTEN) == 0); listening = 1;
    REQUIRE(connector_ack(fd, &sequence) == 0);
    /* Deliberately overflow this separate socket, never the correlation socket.
     * One owned child generates a fixed 512 credential events while we do not
     * consume them. No global policy, IDs of other tasks or sysctls are changed.
     */
    int small = 1024;
    REQUIRE(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)) == 0);
    child = fork(); REQUIRE(child >= 0);
    if (!child) {
        close(fd);
        for (unsigned i = 0; i < 256; ++i)
            if (setresgid(TEST_ID, TEST_ID, TEST_ID) || setresgid(0, 0, 0)) _exit(92);
        _exit(0);
    }
    REQUIRE(reap(&child, 0) == 0);
    struct pollfd pending = { .fd = fd, .events = POLLIN };
    REQUIRE(poll(&pending, 1, WAIT_MS) == 1 && (pending.revents & POLLERR) &&
            !(pending.revents & ~(POLLIN | POLLERR)));
    char byte;
    errno = 0;
    REQUIRE(recv(fd, &byte, sizeof(byte), MSG_DONTWAIT) == -1 && errno == ENOBUFS);
    REQUIRE(connector_control(fd, PROC_CN_MCAST_IGNORE) == 0); listening = 0;
    rc = 0;
out:
    if (stop_child(&child)) rc = -1;
    if (fd >= 0) {
        if (listening && connector_control(fd, PROC_CN_MCAST_IGNORE)) rc = -1;
        if (close(fd)) rc = -1;
    }
    return rc;
}

static int attribute_write(int object, const char *name, const char *value)
{
    int fd = openat(object, name, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t size = strlen(value);
    ssize_t n = write(fd, value, size);
    int error = errno;
    if (close(fd) && n == (ssize_t)size) return -1;
    errno = error;
    return n == (ssize_t)size ? 0 : -1;
}

static int attribute_read(int object, const char *name, const char *expected)
{
    char value[128];
    int fd = openat(object, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, value, sizeof(value));
    int ok = n == (ssize_t)strlen(expected) && memcmp(value, expected, n) == 0;
    if (close(fd)) ok = 0;
    return ok ? 0 : -1;
}

static int configfs_case(const char *root, const char *name)
{
    int rc = -1, subsystem = -1, object = -1, created = 0;
    pid_t child = -1;
    REQUIRE(fs_type(root, PARITY_CONFIGFS_SUPER_MAGIC));
    int dir = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    REQUIRE(dir >= 0);
    subsystem = openat(dir, "netconsole", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    REQUIRE(close(dir) == 0);
    REQUIRE(subsystem >= 0);
    REQUIRE(mkdirat(subsystem, name, 0755) == 0); created = 1;
    object = openat(subsystem, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    REQUIRE(object >= 0);
    REQUIRE(attribute_read(object, "enabled", "0\n") == 0);
    REQUIRE(attribute_write(object, "remote_port", "16666\n") == 0);
    REQUIRE(attribute_read(object, "remote_port", "16666\n") == 0);
    REQUIRE(attribute_write(object, "local_port", "16665\n") == 0);
    REQUIRE(attribute_read(object, "local_port", "16665\n") == 0);
    REQUIRE(attribute_write(object, "remote_ip", "192.0.2.1\n") == 0);
    REQUIRE(attribute_read(object, "remote_ip", "192.0.2.1\n") == 0);
    REQUIRE(attribute_write(object, "remote_mac", "02:00:00:00:00:01\n") == 0);
    REQUIRE(attribute_read(object, "remote_mac", "02:00:00:00:00:01\n") == 0);
    errno = 0;
    REQUIRE(attribute_write(object, "remote_port", "65536\n") == -1 && errno == ERANGE);
    REQUIRE(attribute_read(object, "remote_port", "16666\n") == 0);
    errno = 0;
    /* Fail before in6_pton() partially modifies the shared IPv4/IPv6 address. */
    REQUIRE(attribute_write(object, "remote_ip", "g::1\n") == -1 && errno == EINVAL);
    REQUIRE(attribute_read(object, "remote_ip", "192.0.2.1\n") == 0);
    child = fork(); REQUIRE(child >= 0);
    if (!child) {
        if (drop_ids()) _exit(88);
        errno = 0;
        if (attribute_write(object, "remote_port", "17777\n") != -1 || errno != EACCES) _exit(89);
        char denied[256];
        if (snprintf(denied, sizeof(denied), "%s-denied", name) >= (int)sizeof(denied)) _exit(90);
        errno = 0;
        if (mkdirat(subsystem, denied, 0755) == 0) {
            unlinkat(subsystem, denied, AT_REMOVEDIR);
            _exit(90);
        }
        if (errno != EACCES) _exit(90);
        _exit(0);
    }
    REQUIRE(reap(&child, 0) == 0);
    REQUIRE(attribute_read(object, "remote_port", "16666\n") == 0);
    REQUIRE(attribute_read(object, "enabled", "0\n") == 0);
    REQUIRE(close(object) == 0); object = -1;
    REQUIRE(unlinkat(subsystem, name, AT_REMOVEDIR) == 0); created = 0;
    struct stat st;
    errno = 0;
    REQUIRE(fstatat(subsystem, name, &st, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT);
    /* Recreate the same name and prove a fresh default object, not stale state. */
    REQUIRE(mkdirat(subsystem, name, 0755) == 0); created = 1;
    object = openat(subsystem, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    REQUIRE(object >= 0 && attribute_read(object, "enabled", "0\n") == 0);
    REQUIRE(attribute_read(object, "remote_port", "6666\n") == 0);
    rc = 0;
out:
    if (stop_child(&child)) rc = -1;
    if (object >= 0 && close(object)) rc = -1;
    if (created && unlinkat(subsystem, name, AT_REMOVEDIR)) rc = -1;
    if (subsystem >= 0 && close(subsystem)) rc = -1;
    return rc;
}

static int guard(const char *hostname, const char *release)
{
    struct utsname u;
    char own[128], init[128];
    ssize_t a = readlink("/proc/self/ns/mnt", own, sizeof(own));
    ssize_t b = readlink("/proc/1/ns/mnt", init, sizeof(init));
    return getuid() == 0 && geteuid() == 0 && uname(&u) == 0 &&
        strcmp(u.sysname, "Linux") == 0 && strcmp(u.nodename, hostname) == 0 &&
        strcmp(u.release, release) == 0 && a > 0 && b > 0 &&
        (a != b || memcmp(own, init, a) != 0);
}

int main(int argc, char **argv)
{
    /* Positional interface is deliberately narrow; no accidental default run. */
    if (argc != 10 || strcmp(argv[1], "--disposable-guest") || !guard(argv[2], argv[3]) ||
        strncmp(argv[7], "parity-events-", 14) || strchr(argv[7], '/') || argv[5][0] != '/' ||
        strcmp(argv[6], "--object") || strcmp(argv[8], "--supervisor-fd")) {
        fprintf(stderr, "requires guarded guest arguments and an owned cleanup supervisor socket\n");
        return 2;
    }
    char *end;
    long descriptor = strtol(argv[9], &end, 10);
    if (!*argv[9] || *end || descriptor < 0 || descriptor > 0x7fffffff) return 2;
    supervisor_fd = (int)descriptor;
    int type;
    socklen_t type_size = sizeof(type);
    if (getsockopt(supervisor_fd, SOL_SOCKET, SO_TYPE, &type, &type_size) ||
        type != SOCK_SEQPACKET || fcntl(supervisor_fd, F_SETFD, FD_CLOEXEC)) return 2;
    if (getrandom(&request_ack, sizeof(request_ack), GRND_NONBLOCK) != (ssize_t)sizeof(request_ack)) return 2;
    if (request_ack == UINT32_MAX) --request_ack;
    struct sigaction action = { .sa_handler = interrupt };
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL); sigaction(SIGINT, &action, NULL);
    int rc;
    if (!strcmp(argv[4], "fanotify_notify")) rc = fanotify_case(argv[5], 0);
    else if (!strcmp(argv[4], "fanotify_permission")) rc = fanotify_case(argv[5], 1);
    else if (!strcmp(argv[4], "anon_vma_name")) rc = vma_case();
    else if (!strcmp(argv[4], "connector_events")) rc = connector_events_case();
    else if (!strcmp(argv[4], "connector_privilege")) rc = connector_privilege_case();
    else if (!strcmp(argv[4], "connector_loss")) rc = connector_loss_case();
    else if (!strcmp(argv[4], "configfs_netconsole")) rc = configfs_case(argv[5], argv[7]);
    else return 2;
    printf("GUESTCHK %s %s\nGUESTCHK_DONE total=1 fail=%d\n", argv[4],
           rc == 0 ? "PASS" : "FAIL", rc == 0 ? 0 : 1);
    return rc == 0 ? 0 : 1;
}
