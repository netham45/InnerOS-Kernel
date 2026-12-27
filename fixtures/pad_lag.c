/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pad_lag.c - how long does a controller's input take to a guest program, beside a mouse's through usbipd (scripts/core-pad-lag.py)?
 *
 * pad_lag_host.c on the FreeBSD side plays both devices. Each report carries the CPU's time stamp counter from the moment it was read, which is the same
 * counter here: the controller's as ABS_X, the mouse's as REL_X. ABS_Y and REL_Y count the reports.
 *
 *   pad_lag lag SECONDS LOAD   one JSON line: for both devices the time from the read to evdev, and to a program of normal priority that waits for it.  A mouse keeps
 *                              only its newest report while the guest asks for none: the ones before arrive with it ("late").  With LOAD, more
 *                              threads than CPUs compute (first_use starve) and GPU_LOAD programs send the GPU fenced work without a pause (gpu_probe fence)
 *   pad_lag replug             the controller goes and comes back with a button held down: the new device has to know the button
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#include "pad_lag.h"

#define SAMPLES (1u << 16)
#define GPU_LOAD 4
#define FIXTURE(name) "/mnt/fixtures/" name "-linux"

struct device {
    const char *label, *name;
    uint16_t type;
    int fd;
    unsigned n, late, dropped;
    int32_t last;
    float evdev[SAMPLES], program[SAMPLES];     /* us */
};
static struct device pad = { .label = "pad", .name = PAD_LAG_PAD, .type = EV_ABS }, mouse = { .label = "usbipd", .name = PAD_LAG_MOUSE, .type = EV_REL };
static double tick_us;                          /* one step of a report's stamp */
static volatile int measuring, stop;

static uint64_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static void need(int ok, const char *what)
{
    if (ok)
        return;
    printf("{\"fixture\":\"pad_lag\",\"ok\":false,\"error\":\"%s\",\"errno\":%d}\n", what, errno);
    exit(1);
}

/* The event device of this name, opened; -1: there is none. PID 1's /dev has no nodes. */
static int find(const char *name)
{
    DIR *d = opendir("/sys/class/input");
    struct dirent *e;
    int fd = -1;

    while (fd < 0 && d && (e = readdir(d))) {
        char path[320], text[128] = "", node[64];
        unsigned major, minor;
        FILE *f;

        if (strncmp(e->d_name, "event", 5))
            continue;
        snprintf(path, sizeof(path), "/sys/class/input/%s/device/name", e->d_name);
        if ((f = fopen(path, "r"))) {
            if (!fgets(text, sizeof(text), f))
                text[0] = 0;
            fclose(f);
        }
        if (!strstr(text, name))
            continue;
        snprintf(path, sizeof(path), "/sys/class/input/%s/dev", e->d_name);
        if (!(f = fopen(path, "r")))
            continue;
        if (fscanf(f, "%u:%u", &major, &minor) == 2) {
            snprintf(node, sizeof(node), "/mnt/pad-lag-%d", (int)getpid());
            unlink(node);
            if (mknod(node, S_IFCHR | 0600, makedev(major, minor)) == 0)
                fd = open(node, O_RDWR | O_NONBLOCK);
            unlink(node);
        }
        fclose(f);
    }
    if (d)
        closedir(d);
    return fd;
}
static int wait_for(const char *name, unsigned ms)
{
    int fd;

    while ((fd = find(name)) < 0 && ms > 20) {
        usleep(20000);
        ms -= 20;
    }
    return fd;
}

static void *reader(void *arg)
{
    struct device *d = arg;
    struct input_event ev[64];
    int32_t stamp = 0;

    while (!stop) {
        struct pollfd p = { .fd = d->fd, .events = POLLIN };
        uint64_t tsc, after, ns;
        ssize_t got;

        if (poll(&p, 1, 100) != 1)
            continue;
        got = read(d->fd, ev, sizeof(ev));
        do {                                    /* both clocks at one moment */
            tsc = __rdtsc();
            ns = now();
            after = __rdtsc();
        } while (after - tsc > 20000);
        for (ssize_t i = 0; i < got / (ssize_t)sizeof(ev[0]); i++) {
            const struct input_event *e = &ev[i];

            if (e->type == EV_SYN && e->code == SYN_DROPPED)
                d->dropped += (unsigned)measuring;
            if (e->type == d->type && e->code == 0)
                stamp = e->value;
            if (e->type != d->type || e->code != 1)
                continue;
            for (int32_t late = 0; measuring && d->last && late < e->value - d->last && d->n < SAMPLES; late++) {
                const double total = ((PAD_LAG_STAMP(tsc) - stamp) & 0x7fffffff) * tick_us + late * PAD_LAG_PERIOD_US;
                const double age = (double)(int64_t)(ns - ((uint64_t)e->input_event_sec * 1000000000u + (uint64_t)e->input_event_usec * 1000u)) / 1000;

                d->program[d->n] = (float)total;
                d->evdev[d->n++] = (float)(total - age);
                d->late += late != 0;
            }
            d->last = e->value;
        }
    }
    return NULL;
}

static pid_t run(const char *path, char *const argv[])
{
    const pid_t pid = fork();

    need(pid >= 0, "fork");
    if (pid == 0) {
        execv(path, argv);
        _exit(127);
    }
    return pid;
}
static pid_t gpu_load(void)
{
    const pid_t pid = fork();

    need(pid >= 0, "fork");
    if (pid == 0) {
        setpgid(0, 0);
        for (;;) {
            int status;

            waitpid(run(FIXTURE("gpu_probe"), (char *[]){ "gpu_probe", "fence", "8", "64", NULL }), &status, 0);
            if (status)
                _exit(1);
        }
    }
    return pid;
}

static int cmp(const void *a, const void *b) { const float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static void row(const char *name, float *us, unsigned n)
{
    double sum = 0;

    qsort(us, n, sizeof(us[0]), cmp);
    for (unsigned i = 0; i < n; i++)
        sum += us[i];
    printf("\"%s\":{\"mean_us\":%.0f,\"p50\":%.0f,\"p90\":%.0f,\"p99\":%.0f,\"max\":%.0f}", name, sum / n, us[n / 2], us[(uint64_t)n * 9 / 10], us[(uint64_t)n * 99 / 100], us[n - 1]);
}

static int lag(unsigned seconds, int load)
{
    struct device *devices[] = { &pad, &mouse };
    pid_t gpu[GPU_LOAD], hogs = 0;
    pthread_t t[2];
    int status = 0, gpu_ok = 1;
    uint64_t ns, tsc;

    for (int i = 0; i < 2; i++) {
        int clock = CLOCK_MONOTONIC;

        devices[i]->fd = wait_for(devices[i]->name, 30000);
        need(devices[i]->fd >= 0, devices[i]->label);
        need(ioctl(devices[i]->fd, EVIOCSCLOCKID, &clock) == 0, "EVIOCSCLOCKID");
    }
    ns = now(); tsc = __rdtsc();
    usleep(500000);
    tick_us = (double)(now() - ns) / 1000 / (double)(__rdtsc() - tsc) * (1 << PAD_LAG_SHIFT);
    if (load) {
        char duration[16];

        snprintf(duration, sizeof(duration), "%u", seconds + 2);
        hogs = run(FIXTURE("first_use"), (char *[]){ "first_use", "starve", duration, "8", "12", "500", "500", NULL });
        for (int i = 0; i < GPU_LOAD; i++)
            gpu[i] = gpu_load();
    }
    for (int i = 0; i < 2; i++)
        need(pthread_create(&t[i], NULL, reader, devices[i]) == 0, "pthread_create");
    sleep(2);
    measuring = 1;
    sleep(seconds);
    measuring = 0;
    stop = 1;
    for (int i = 0; i < 2; i++)
        pthread_join(t[i], NULL);
    for (int i = 0; load && i < GPU_LOAD; i++) {
        gpu_ok &= waitpid(gpu[i], NULL, WNOHANG) == 0;
        kill(-gpu[i], SIGKILL);
        waitpid(gpu[i], NULL, 0);
    }
    if (load)
        waitpid(hogs, &status, 0);
    need(pad.n > 100 && mouse.n > 100, "too few reports arrived");
    printf("{\"fixture\":\"pad_lag\",\"event\":\"lag\",\"ok\":%s,\"load\":%d", status == 0 && gpu_ok ? "true" : "false", load);
    for (int i = 0; i < 2; i++) {
        struct device *d = devices[i];

        printf(",\"%s\":{\"reports\":%u,\"late\":%u,\"dropped\":%u,", d->label, d->n, d->late, d->dropped);
        row("evdev", d->evdev, d->n);
        printf(",");
        row("program", d->program, d->n);
        printf("}");
    }
    printf("}\n");
    return 0;
}

static int replug(void)
{
    unsigned char keys[KEY_MAX / 8 + 1] = { 0 };
    struct input_event ev[64];
    int fd = wait_for(pad.name, 30000), waited;

    need(fd >= 0, "no controller");
    printf("{\"fixture\":\"pad_lag\",\"event\":\"plugged\",\"ok\":true}\n");
    for (waited = 0; waited < 20000 && (read(fd, ev, sizeof(ev)) >= 0 || errno == EAGAIN); waited++)
        usleep(1000);
    need(errno == ENODEV, "it did not go");
    close(fd);
    need((fd = wait_for(pad.name, 10000)) >= 0, "it did not come back");
    for (waited = 0; waited < 500 && !(keys[BTN_SOUTH / 8] >> BTN_SOUTH % 8 & 1); waited++) {
        usleep(1000);
        need(ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) >= 0, "EVIOCGKEY");
    }
    need(waited < 500, "the button was lost");
    printf("{\"fixture\":\"pad_lag\",\"event\":\"replug\",\"ok\":true}\n");
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "lag"))
        return lag((unsigned)atoi(argv[2]), atoi(argv[3]));
    if (argc == 2 && !strcmp(argv[1], "replug"))
        return replug();
    fprintf(stderr, "usage: see the top of pad_lag.c\n");
    return 2;
}
