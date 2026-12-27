/*
 * pad_lag_host.c - the FreeBSD side of pad_lag.c: a controller as the compositor posts it, and a USB mouse as usbipd exports it.  cc -O2 -pthread, run as root.
 *
 * Every 4 ms, the compositor's rhythm, the controller moves (LKL_CTL_BRIDGE, as session_ps5.c posts it), and 2 ms later the mouse.  Both carry the time at
 * which they were read (pad_lag.h).  Only one program can have port 3240: no real usbipd beside this.
 * SIGUSR1: the controller is unplugged and plugged in again, and a button goes down in the same moment.
 * With the argument "sticks" there is no mouse, and both sticks move as in a hand, for wineapps/wine_pad.c: it prints the time of report 0.
 */
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/endian.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#include "lkl_bridge_abi.h"
#include "pad_lag.h"

#define PERIOD_NS (PAD_LAG_PERIOD_US * 1000)
#define BTN_SOUTH 0x130

/* ---- the mouse, over USB/IP ---- */
static const uint8_t report_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,                 /* generic desktop, mouse, application, pointer, physical */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x75, 0x05, 0x95, 0x01, 0x81, 0x01,     /* three buttons, padding */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x17, 0x01, 0x00, 0x00, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x02, 0x81, 0x06,     /* X and Y, 32 bits, relative */
    0xc0, 0xc0,
};
static const uint8_t device_descriptor[] = { 18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 0, 1, 0, 1 };
static const uint8_t config_descriptor[] = {
    9, 2, 34, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 1, 3, 1, 2, 0,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(report_descriptor), 0,
    7, 5, 0x81, 3, 16, 0, 1,
};
static struct {
    pthread_mutex_t lock;
    int fd;                                     /* the import; -1: none */
    uint32_t urb;                               /* the guest's waiting request; 0: none */
    int due;                                    /* a report waits for a request */
    uint8_t report[9];
} usb = { .lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1 };

static int all(int fd, void *data, size_t n) { return n == 0 || recv(fd, data, n, MSG_WAITALL) == (ssize_t)n; }

static void answer(int fd, uint32_t command, uint32_t seq, int32_t status, const void *data, uint32_t n)
{
    uint32_t head[12] = { htobe32(command), htobe32(seq), 0, 0, 0, htobe32((uint32_t)status), htobe32(n) };
    struct iovec v[2] = { { head, sizeof(head) }, { (void *)(uintptr_t)data, n } };

    (void)writev(fd, v, n ? 2 : 1);
}
static void mouse_send(void)                    /* locked */
{
    if (!usb.due || !usb.urb)
        return;
    answer(usb.fd, 3, usb.urb, 0, usb.report, sizeof(usb.report));
    usb.urb = 0;
    usb.due = 0;
}

static void control(int fd, uint32_t seq, int in, const uint8_t setup[8])
{
    const unsigned value = setup[2] | setup[3] << 8, wanted = setup[6] | setup[7] << 8;
    uint8_t text[64] = { 0 };
    const void *data = text;
    unsigned n = 0;

    if (setup[1] == 6 && in) {                  /* GET_DESCRIPTOR */
        switch (value >> 8) {
        case 1: data = device_descriptor; n = sizeof(device_descriptor); break;
        case 2: data = config_descriptor; n = sizeof(config_descriptor); break;
        case 3:
            n = 4;
            text[1] = 3;
            if (value & 0xff) {
                n = 2 + 2 * (unsigned)strlen(PAD_LAG_MOUSE);
                for (unsigned i = 0; PAD_LAG_MOUSE[i]; i++)
                    text[2 + 2 * i] = (uint8_t)PAD_LAG_MOUSE[i];
            } else {
                text[2] = 0x09; text[3] = 0x04;
            }
            text[0] = (uint8_t)n;
            break;
        case 0x22: data = report_descriptor; n = sizeof(report_descriptor); break;
        default: answer(fd, 3, seq, -EPIPE, NULL, 0); return;
        }
    } else if (in) {
        n = wanted < sizeof(text) ? wanted : sizeof(text);
    }
    answer(fd, 3, seq, 0, data, n < wanted ? n : wanted);
}

/* The imported device's connection, until it ends. */
static void serve(int fd)
{
    uint32_t h[12];

    while (all(fd, h, sizeof(h))) {
        const uint32_t command = be32toh(h[0]), seq = be32toh(h[1]), in = be32toh(h[3]), endpoint = be32toh(h[4]);
        uint8_t out[1024];

        pthread_mutex_lock(&usb.lock);
        usb.fd = fd;
        if (command == 2) {                     /* UNLINK */
            const int waiting = usb.urb && usb.urb == be32toh(h[5]);

            if (waiting)
                usb.urb = 0;
            answer(fd, 4, seq, waiting ? -104 : 0, NULL, 0);
        } else if (endpoint) {
            usb.urb = seq;
            mouse_send();
        } else if (in || (be32toh(h[6]) <= sizeof(out) && all(fd, out, be32toh(h[6])))) {
            control(fd, seq, in != 0, (const uint8_t *)&h[10]);
        }
        pthread_mutex_unlock(&usb.lock);
    }
    pthread_mutex_lock(&usb.lock);
    if (usb.fd == fd) {
        usb.fd = -1;
        usb.urb = 0;
    }
    pthread_mutex_unlock(&usb.lock);
}

static void *connection(void *arg)
{
    const int fd = (int)(intptr_t)arg, one = 1;
    uint8_t op[8], busid[32], record[312] = { 0 };

    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    strcpy((char *)record, "/pad-lag");
    strcpy((char *)record + 256, "1-1");
    be32enc(record + 288, 1); be32enc(record + 292, 2); be32enc(record + 296, 2);       /* bus, device, full speed */
    be16enc(record + 300, 0x1209); be16enc(record + 302, 1); be16enc(record + 304, 0x100);
    record[309] = record[310] = record[311] = 1;
    while (all(fd, op, sizeof(op))) {
        const unsigned code = be16dec(op + 2);
        uint8_t said[8 + 4] = { 0x01, 0x11, 0, (uint8_t)code, 0, 0, 0, 0, 0, 0, 0, 1 };

        if (code == 0x8005) {                   /* the list, with one interface */
            static const uint8_t interface[4] = { 3, 1, 2, 0 };
            struct iovec v[3] = { { said, 12 }, { record, sizeof(record) }, { (void *)(uintptr_t)interface, 4 } };

            (void)writev(fd, v, 3);
        } else if (code == 0x8003 && all(fd, busid, sizeof(busid))) {
            struct iovec v[2] = { { said, 8 }, { record, sizeof(record) } };

            (void)writev(fd, v, 2);
            serve(fd);
            break;
        } else {
            break;
        }
    }
    close(fd);
    return NULL;
}
static void *listener(void *arg)
{
    for (;;) {
        const int fd = accept((int)(intptr_t)arg, NULL, NULL);
        pthread_t t;

        if (fd >= 0 && pthread_create(&t, NULL, connection, (void *)(intptr_t)fd) == 0)
            pthread_detach(t);
    }
}

/* ---- the controller ---- */
static int core;                                /* the core's system call */

static void bridge(struct lkl_ctl_bridge_args *a)
{
    a->size = sizeof(*a);
    if (syscall(core, LKL_CTL_BRIDGE, a) == -1) {
        perror("bridge");
        exit(1);
    }
}
static void plug(int present)
{
    struct lkl_ctl_bridge_args a = { .action = LKL_BRIDGE_A_PAD_PRESENT, .input_kind = LKL_INPUT_GAMEPAD, .input_n = (lkl_u32)present };

    strcpy(a.pad_name, present ? PAD_LAG_PAD : "");
    bridge(&a);
}
static void button(int down)
{
    struct lkl_ctl_bridge_args a = { .action = LKL_BRIDGE_A_INPUT, .input_kind = LKL_INPUT_GAMEPAD, .input_n = 1, .input = { { 1, BTN_SOUTH, down } } };

    bridge(&a);
}

static volatile sig_atomic_t replug;
static void on_signal(int n) { (void)n; replug = 1; }

#define PAD_LAG_FLIP 32

/* Every 4 ms on the dot, so that a report's number says when it was read.  Four axes change, each within its 0 to 255, and every 32nd report the button. */
static void sticks(void)
{
    struct timespec next;
    uint64_t start;

    clock_gettime(CLOCK_MONOTONIC, &next);
    start = __rdtsc();
    printf("start %llu\n", (unsigned long long)start);
    fflush(stdout);
    for (uint32_t n = 1;; n++) {
        struct lkl_ctl_bridge_args a = { .action = LKL_BRIDGE_A_INPUT, .input_kind = LKL_INPUT_GAMEPAD, .input_n = 4 };

        next.tv_nsec += PERIOD_NS;
        if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        a.input[0] = (struct lkl_input_event){ 3, 1, n >> 8 & 0xff };       /* the high byte first: never a number from the future */
        a.input[1] = (struct lkl_input_event){ 3, 0, n & 0xff };
        a.input[2] = (struct lkl_input_event){ 3, 3, n * 3 & 0xff };
        a.input[3] = (struct lkl_input_event){ 3, 4, n * 5 & 0xff };
        if (!(n % PAD_LAG_FLIP))
            a.input[a.input_n++] = (struct lkl_input_event){ 1, BTN_SOUTH, n / PAD_LAG_FLIP & 1 };
        bridge(&a);
    }
}

int main(int argc, char **argv)
{
    const struct sockaddr_in at = { .sin_len = sizeof(at), .sin_family = AF_INET, .sin_port = htons(3240), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    const int server = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    size_t size = sizeof(core);
    struct timespec next;
    pthread_t t;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, on_signal);
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(server, (const struct sockaddr *)&at, sizeof(at)) || listen(server, 8) || pthread_create(&t, NULL, listener, (void *)(intptr_t)server)) {
        perror("port 3240");
        return 1;
    }
    if (sysctlbyname("kern.lkl_loader.bootstrap", &core, &size, NULL, 0) || syscall(core, 0) != core) {
        perror("attach");
        return 1;
    }
    plug(1);
    if (argc == 2 && !strcmp(argv[1], "sticks"))
        sticks();
    printf("ready\n");
    fflush(stdout);
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (int32_t n = 1;; n++) {
        struct lkl_ctl_bridge_args a = { .action = LKL_BRIDGE_A_INPUT, .input_kind = LKL_INPUT_GAMEPAD, .input_n = 2 };

        next.tv_nsec += PERIOD_NS / 2;
        if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        if (n & 1) {
            a.input[0] = (struct lkl_input_event){ 3, 0, PAD_LAG_STAMP(__rdtsc()) };
            a.input[1] = (struct lkl_input_event){ 3, 1, n / 2 + 1 };
            bridge(&a);
        } else {
            const int32_t report[2] = { PAD_LAG_STAMP(__rdtsc()), n / 2 };

            pthread_mutex_lock(&usb.lock);
            memcpy(usb.report + 1, report, sizeof(report));
            usb.due = usb.fd >= 0;
            mouse_send();
            pthread_mutex_unlock(&usb.lock);
        }
        if (replug) {
            replug = 0;
            plug(0);
            sleep(1);
            plug(1);
            button(1);
            sleep(2);
            button(0);
            clock_gettime(CLOCK_MONOTONIC, &next);
        }
    }
}
