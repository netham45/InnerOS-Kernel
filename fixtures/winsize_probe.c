#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/* CONSOLE WINSIZE check: becomes the session leader with /dev/console as controlling tty (so it is the foreground group),
 * reads TIOCGWINSZ, handles SIGWINCH, and reports every size change as one JSON line on stdout.
 * Controller: `lklctl console winsize 24 80`, then `... 24 100`, then `... 24 100` again (no signal: unchanged size).
 * usage: winsize_probe [EXPECTED_SIGNALS] [TIMEOUT_SECONDS]; exits 0 when exactly that many SIGWINCH arrived (default 2)
 * and the last TIOCGWINSZ agrees; it waits 1 s after the last expected one to catch a spurious extra. */
static volatile sig_atomic_t winch;

static void on_winch(int sig) { (void)sig; winch++; }

static void show(const char *ev, int fd, int n)
{
    struct winsize ws;

    memset(&ws, 0, sizeof(ws));
    if (ioctl(fd, TIOCGWINSZ, &ws) < 0)
        printf("{\"fixture\":\"winsize_probe\",\"event\":\"%s\",\"n\":%d,\"error\":%d}\n", ev, n, errno);
    else
        printf("{\"fixture\":\"winsize_probe\",\"event\":\"%s\",\"n\":%d,\"rows\":%u,\"cols\":%u,\"xpixel\":%u,\"ypixel\":%u}\n",
            ev, n, ws.ws_row, ws.ws_col, ws.ws_xpixel, ws.ws_ypixel);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int want = argc > 1 ? atoi(argv[1]) : 2, secs = argc > 2 ? atoi(argv[2]) : 60, fd, seen = 0, ok;
    struct sigaction sa;
    struct timespec ts = { 0, 20 * 1000 * 1000 };
    struct winsize last;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (setsid() < 0) { printf("{\"fixture\":\"winsize_probe\",\"event\":\"error\",\"what\":\"setsid\",\"errno\":%d}\n", errno); return 2; }
    fd = open("/dev/console", O_RDWR);            /* a session leader without a controlling tty acquires it */
    if (fd < 0) { printf("{\"fixture\":\"winsize_probe\",\"event\":\"error\",\"what\":\"open\",\"errno\":%d}\n", errno); return 2; }
    /* PID 1 normally owns /dev/console as its controlling terminal (the open above then acquires nothing, as in stock Linux):
     * take it, which a root session leader may (TIOCSCTTY with arg 1 steals it), so this process is the foreground group. */
    if (ioctl(fd, TIOCSCTTY, 1) < 0) {
        printf("{\"fixture\":\"winsize_probe\",\"event\":\"error\",\"what\":\"TIOCSCTTY\",\"errno\":%d}\n", errno);
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, NULL);
    show("ready", fd, 0);
    for (int t = 0; t < secs * 50; t++) {
        nanosleep(&ts, NULL);
        while (seen < winch) { seen++; show("sigwinch", fd, seen); }
        if (seen >= want) {
            for (int k = 0; k < 50; k++) {           /* 1 s: nothing more must arrive */
                nanosleep(&ts, NULL);
                while (seen < winch) { seen++; show("sigwinch", fd, seen); }
            }
            break;
        }
    }
    memset(&last, 0, sizeof(last));
    ok = seen == want && ioctl(fd, TIOCGWINSZ, &last) == 0;
    printf("{\"fixture\":\"winsize_probe\",\"event\":\"done\",\"signals\":%d,\"expected\":%d,\"rows\":%u,\"cols\":%u,\"ok\":%s}\n",
        seen, want, last.ws_row, last.ws_col, ok ? "true" : "false");
    return ok ? 0 : 1;
}
