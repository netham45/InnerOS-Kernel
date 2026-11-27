/*
 * evread.c - guest-side check of the virtio-input devices (plan 3.20): finds the evdev node by device name, prints its capabilities and reads events.
 *   evread NAME-SUBSTRING info            "name", event node, bit counts
 *   evread NAME-SUBSTRING read N SECS     N events (or SECS seconds): one JSON line per event
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int open_by_name(const char *want, char *namebuf, size_t n)
{
    char path[64];
    int i;

    for (i = 0; i < 32; i++) {
        int fd;

        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (ioctl(fd, EVIOCGNAME((int)n), namebuf) >= 0 && strstr(namebuf, want) != NULL) {
            printf("{\"node\":\"%s\",\"name\":\"%s\"}\n", path, namebuf);
            return fd;
        }
        close(fd);
    }
    return -1;
}

static int bits(int fd, int type, unsigned char *buf, int n)
{
    memset(buf, 0, (size_t)n);
    return ioctl(fd, EVIOCGBIT(type, n), buf);
}

int main(int argc, char **argv)
{
    char name[128];
    int fd, i;

    if (argc < 3)
        return 2;
    fd = open_by_name(argv[1], name, sizeof(name));
    if (fd < 0) {
        printf("{\"error\":\"no such device\",\"want\":\"%s\"}\n", argv[1]);
        return 1;
    }
    if (!strcmp(argv[2], "info")) {
        unsigned char b[96];
        static const int types[] = { EV_KEY, EV_REL, EV_ABS, EV_LED };
        struct input_absinfo ai;
        int t, count;

        for (t = 0; t < 4; t++) {
            int n = bits(fd, types[t], b, sizeof(b));

            for (count = 0, i = 0; i < n * 8; i++)
                count += (b[i >> 3] >> (i & 7)) & 1;
            printf("{\"type\":%d,\"bytes\":%d,\"set\":%d}\n", types[t], n, count);
        }
        if (ioctl(fd, EVIOCGABS(ABS_X), &ai) == 0)
            printf("{\"abs_x\":{\"min\":%d,\"max\":%d}}\n", ai.minimum, ai.maximum);
        return 0;
    }
    if (!strcmp(argv[2], "read") && argc >= 5) {
        int want = atoi(argv[3]), secs = atoi(argv[4]), got = 0;
        time_t end = time(NULL) + secs;

        while (got < want && time(NULL) < end) {
            struct pollfd p = { fd, POLLIN, 0 };
            struct input_event ev;

            if (poll(&p, 1, 200) <= 0)
                continue;
            while (got < want && read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                printf("{\"type\":%u,\"code\":%u,\"value\":%d}\n", ev.type, ev.code, ev.value);
                got++;
            }
        }
        printf("{\"events\":%d}\n", got);
        return got >= want ? 0 : 1;
    }
    return 2;
}
