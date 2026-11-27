#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

/* Real native-console <-> Linux PTY shell bridge. Browser input enters the
 * kernel /dev/console tty; native WINSIZE delivers SIGWINCH to this foreground
 * session. Copy its actual TIOCGWINSZ to the PTY, letting Linux signal the shell.
 * No browser control frames, host descriptors or fabricated size markers enter
 * the guest. The unchanged websocket client checks stty, stdio and fork/exec. */
static volatile sig_atomic_t resized;

static void on_resize(int signal_number)
{
    (void)signal_number;
    resized = 1;
}

static int copy_size(int console, int master)
{
    struct winsize size;

    return ioctl(console, TIOCGWINSZ, &size) < 0 ? -1 : ioctl(master, TIOCSWINSZ, &size);
}

static int write_all(int fd, const char *buffer, size_t length)
{
    while (length != 0) {
        ssize_t count = write(fd, buffer, length);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return -1;
        buffer += count;
        length -= (size_t)count;
    }
    return 0;
}

int main(void)
{
    struct termios original, raw;
    struct sigaction action = { .sa_handler = on_resize };
    struct pollfd fds[2];
    char slave_name[128], buffer[4096];
    int console = -1, master = -1, saved_termios = 0, result = 1, status;
    pid_t child = -1;

    if (setsid() < 0 || (console = open("/dev/console", O_RDWR)) < 0 ||
        ioctl(console, TIOCSCTTY, 1) < 0 || tcgetattr(console, &original) < 0)
        goto out;
    raw = original;
    cfmakeraw(&raw);
    if (tcsetattr(console, TCSANOW, &raw) < 0)
        goto out;
    saved_termios = 1;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGWINCH, &action, NULL) < 0)
        goto out;
    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
        ptsname_r(master, slave_name, sizeof(slave_name)) != 0 || copy_size(console, master) < 0)
        goto out;
    child = fork();
    if (child < 0)
        goto out;
    if (child == 0) {
        int slave;
        close(master);
        close(console);
        if (setsid() < 0 || (slave = open(slave_name, O_RDWR)) < 0 ||
            ioctl(slave, TIOCSCTTY, 0) < 0)
            _exit(125);
        if (dup2(slave, STDIN_FILENO) < 0 || dup2(slave, STDOUT_FILENO) < 0 ||
            dup2(slave, STDERR_FILENO) < 0)
            _exit(125);
        if (slave > STDERR_FILENO)
            close(slave);
        execl("/bin/sh", "sh", "-i", (char *)NULL);
        _exit(126);
    }
    fds[0] = (struct pollfd){ .fd = console, .events = POLLIN };
    fds[1] = (struct pollfd){ .fd = master, .events = POLLIN };
    for (;;) {
        if (resized) {
            resized = 0;
            if (copy_size(console, master) < 0)
                goto out;
        }
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            goto out;
        }
        for (int i = 0; i != 2; ++i) {
            ssize_t count;
            if (fds[i].revents & (POLLERR | POLLNVAL))
                goto out;
            if (!(fds[i].revents & (POLLIN | POLLHUP)))
                continue;
            count = read(fds[i].fd, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR)
                continue;
            if (i == 1 && (count == 0 || (count < 0 && errno == EIO)))
                goto finished;
            if (count <= 0 || write_all(fds[1 - i].fd, buffer, (size_t)count) < 0)
                goto out;
        }
    }
finished:
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            goto out;
    }
    child = -1;
    result = WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1;
out:
    if (result != 0)
        perror("console_pty");
    if (child > 0) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }
    if (saved_termios)
        tcsetattr(console, TCSANOW, &original);
    if (master >= 0)
        close(master);
    if (console >= 0)
        close(console);
    return result;
}
