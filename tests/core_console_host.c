/*
 * core_console_host.c - user-space test of core/console (the lklctl <-> Linux console relay) on top of the
 * real core/host with mocked FreeBSD imports.  The Linux side is played by the callbacks that
 * lkl_console_install_stdio() hands to a stubbed lkl_external_console_install().
 * Build/run: python3 tests/core_console_host.py
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "lkl_host.h"
#include "lkl_console.h"

static int g_checks, g_fail;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

#include "core_host_mock.h"

/* ---- stubs for the kernel side of the console files ---------------------------------------- */
struct lkl_external_console_ops {
    long (*read)(uint64_t cookie, char *buffer, unsigned long length);
    long (*write)(uint64_t cookie, const char *buffer, unsigned long length);
};
static struct { const struct lkl_external_console_ops *ops; uint64_t cookie; int flags; int used; } con[3];
static int fail_fd = -1;
static long closed_fds[8];
static int nclosed;

struct lkl_tty_bridge { long (*read)(char *, unsigned long); long (*write)(const char *, unsigned long); int (*winsize)(unsigned short *); };
static const struct lkl_tty_bridge *tty_br;
static int tty_attach_ret = 7;
static int tty_irqs;                    /* written by the lkl-irq kthread, read by main: atomics only */
#define TTY_IRQS() __atomic_load_n(&tty_irqs, __ATOMIC_SEQ_CST)
int lkl_tty_bridge_attach(const struct lkl_tty_bridge *b) { tty_br = b; return tty_attach_ret; }
int lkl_trigger_irq(int irq) { if (irq == 7) __atomic_add_fetch(&tty_irqs, 1, __ATOMIC_SEQ_CST); return 0; }

static int bound_calls, unbound_calls, bind_fail;
int lkl_external_task_bind(void *t) { (void)t; bound_calls++; return bind_fail ? -16 : 0; }
int lkl_external_task_unbind(void *t) { (void)t; unbound_calls++; return 0; }
int lkl_external_console_install(unsigned int fd, const struct lkl_external_console_ops *ops, uint64_t cookie, int flags)
{
    if ((int)fd == fail_fd) return -16;                    /* EBUSY */
    if (fd > 2 || con[fd].used) return -22;
    con[fd].ops = ops; con[fd].cookie = cookie; con[fd].flags = flags; con[fd].used = 1;
    return 0;
}
long lkl_syscall(long no, long *p)
{
    if (no == 57 && nclosed < 8) { closed_fds[nclosed++] = p[0]; con[p[0]].used = 0; return 0; }
    return -38;
}

static int copy_fail;
static int k_copyin(const void *u, void *k, lki_ulong n) { if (copy_fail) return 14; memcpy(k, u, n); return 0; }
static int k_copyout(const void *k, void *u, lki_ulong n) { if (copy_fail) return 14; memcpy(u, k, n); return 0; }

/* ---- helpers ------------------------------------------------------------------------------ */
static int op(unsigned flags, void *buf, unsigned len, unsigned timeout_ms, unsigned *out)
{
    struct lkl_ctl_console_args a;
    int e;

    memset(&a, 0, sizeof(a));
    a.size = sizeof(a); a.flags = flags; a.buf = buf; a.buf_len = len; a.timeout_ms = timeout_ms;
    e = lkl_console_op(LKL_CALL_KERNEL, &a);
    if (out) *out = a.out_len;
    return e;
}
static long lx_write(int fd, const void *p, unsigned long n) { return con[fd].ops->write(con[fd].cookie, p, n); }
static long lx_read(int fd, void *p, unsigned long n) { return con[fd].ops->read(con[fd].cookie, p, n); }

static void *late_writer(void *arg)
{
    (void)arg;
    sleep_ms(40);
    lx_write(1, "late", 4);
    return NULL;
}

struct prod { int id; unsigned long n; };
static void *producer(void *p)
{
    struct prod *pr = p;
    char line[100];
    unsigned long i;

    for (i = 0; i < pr->n; i++) {
        char tag[32];
        int tl;

        memset(line, 'a' + pr->id, sizeof(line));
        tl = snprintf(tag, sizeof(tag), "P%d:%07lu|", pr->id, i);
        memcpy(line, tag, (size_t)tl);
        for (;;) {
            long r = lx_write(1, line, sizeof(line));
            if (r == (long)sizeof(line)) break;
            if (r != -11) { fprintf(stderr, "producer r=%ld\n", r); return (void *)1; }
            sched_yield();                                  /* ring full: Linux would see EAGAIN and retry */
        }
    }
    return NULL;
}

static void *stdin_filler(void *arg)
{
    static char big[1000];
    unsigned out = 0, *res = arg;
    int e;

    memset(big, 'z', sizeof(big));
    e = op(LKL_CONSOLE_WRITE_IN, big, sizeof(big), 5000, &out);
    res[0] = (unsigned)e;
    res[1] = out;
    return NULL;
}

static void *dead_reader(void *arg)
{
    char b[16];
    unsigned out = 0;

    *(int *)arg = op(LKL_CONSOLE_READ_OUT, b, sizeof(b), 20000, &out);
    return NULL;
}

static volatile int hammer_stop;
static volatile long hammer_bad;
static void *hammer(void *arg)           /* an LKL kthread / Linux task still writing the console while HALT tears it down */
{
    (void)arg;
    while (!__atomic_load_n(&hammer_stop, __ATOMIC_RELAXED)) {
        long r = lx_write(1, "h", 1), t = tty_br != NULL ? tty_br->write("t", 1) : 0;
        char c;
        long i = con[0].used ? con[0].ops->read(0, &c, 1) : 0;

        if ((r != 1 && r != -11 && r != -22) || (t != 1 && t != -11 && t != -22) || (i != 1 && i != 0 && i != -11 && i != -22))
            __atomic_add_fetch(&hammer_bad, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

int main(void)
{
    struct lkl_host_cfg cfg = { 0, 0, 0, 0 };
    struct lkl_console_stats st;
    char buf[70000], big[65536 + 100];
    unsigned out = 0, i;
    long r;
    long long t0;
    pthread_t th[4];
    long live_before;

    /* The slot4 panic: a CONSOLE op before BOOT ever brought the host layer up (INIT done, BOOT failed early).  The use gate fails, and its gate_leave()
     * wakes the host wait bucket: with host_wait_init never run (NULL host_kabi/host_ki, no bucket table) that dereferenced NULL + 0x1b0 inside FreeBSD. */
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 16, 0, &out) == 6 /* ENXIO */);
    CHECK(op(LKL_CONSOLE_WRITE_IN, buf, 16, 0, &out) == 6);

    setup_mock();
    ki.copyin = k_copyin;
    ki.copyout = k_copyout;
    lkl_core_imports = ki;
    lkl_core_kabi = kabi;
    CHECK(lkl_host_init(&ki, &kabi, &cfg) == 0);
    live_before = MOCK_LIVE();

    /* not initialised */
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 16, 0, &out) == 6 /* ENXIO */);
    CHECK(lkl_console_install_stdio() < 0);
    CHECK(lkl_console_init() == 0);
    CHECK(lkl_console_init() == 0);

    /* install: failure of fd 1 undoes fd 0; failure of fd 2 undoes fd 1 and 0 */
    fail_fd = 1;
    CHECK(lkl_console_install_stdio() == -16 && nclosed == 4 && closed_fds[0] == 0 && closed_fds[1] == 1 && closed_fds[2] == 2 &&
          closed_fds[3] == 0 && !con[0].used);      /* 0-2 inherited from the launcher are closed first, then the undo of fd 0 */
    fail_fd = 2;
    nclosed = 0;
    CHECK(lkl_console_install_stdio() == -16 && nclosed == 5 && closed_fds[3] == 1 && closed_fds[4] == 0 &&
          !con[0].used && !con[1].used);
    fail_fd = -1;
    memset(con, 0, sizeof(con));
    con[0].used = con[1].used = con[2].used = 1;                           /* the launcher's /dev/console descriptors */
    nclosed = 0;
    CHECK(lkl_console_install_stdio() == 0);
    CHECK(nclosed == 3 && closed_fds[0] == 0 && closed_fds[1] == 1 && closed_fds[2] == 2);
    memset(con, 0, sizeof(con));
    CHECK(lkl_console_install_stdio() == 0);
    CHECK(con[0].ops->read && !con[0].ops->write && !con[1].ops->read && con[1].ops->write && con[2].ops->write);
    CHECK((con[0].flags & 3) == 0 && (con[1].flags & 3) == 1 && (con[2].flags & 3) == 1);

    /* spawn_prepare: flag off = no-op; flag on binds the child around the install */
    {
        int b0 = bound_calls;

        memset(con, 0, sizeof(con));
        CHECK(lkl_console_spawn_prepare((void *)1, 0) == 0 && bound_calls == b0 && !con[0].used);
        CHECK(lkl_console_spawn_prepare((void *)1, LKL_SPAWN_F_CONSOLE) == 0 && bound_calls == b0 + 1 &&
              unbound_calls == bound_calls && con[0].used && con[1].used && con[2].used);
        memset(con, 0, sizeof(con));
        bind_fail = 1;
        CHECK(lkl_console_spawn_prepare((void *)1, LKL_SPAWN_F_CONSOLE) == 5 && !con[0].used);
        bind_fail = 0;
        fail_fd = 2;
        {
            int bb = bound_calls, uu = unbound_calls;

            CHECK(lkl_console_spawn_prepare((void *)1, LKL_SPAWN_F_CONSOLE) == 5 && bound_calls == bb + 1 && unbound_calls == uu + 1);
        }
        fail_fd = -1;
        memset(con, 0, sizeof(con));
        CHECK(lkl_console_install_stdio() == 0);
    }

    /* stdout / stderr -> lklctl */
    CHECK(lx_write(1, "hello ", 6) == 6 && lx_write(1, "world", 5) == 5 && lx_write(2, "oops", 4) == 4);
    CHECK(lx_write(1, "", 0) == 0);
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 4, 0, &out) == 0 && out == 4 && memcmp(buf, "hell", 4) == 0);     /* partial */
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 64, 0, &out) == 0 && out == 7 && memcmp(buf, "o world", 7) == 0);
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 64, 0, &out) == 0 && out == 0);                                   /* poll: empty */
    CHECK(op(LKL_CONSOLE_READ_ERR, buf, 64, 0, &out) == 0 && out == 4 && memcmp(buf, "oops", 4) == 0);
    t0 = now_ms();
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 64, 60, &out) == 0 && out == 0 && now_ms() - t0 >= 55 && now_ms() - t0 < 1500);
    pthread_create(&th[0], NULL, late_writer, NULL);
    t0 = now_ms();
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 64, 5000, &out) == 0 && out == 4 && memcmp(buf, "late", 4) == 0 && now_ms() - t0 < 2000);
    pthread_join(th[0], NULL);

    /* stdin: lklctl -> Linux */
    CHECK(lx_read(0, buf, 16) == -11);                                                                     /* empty: EAGAIN */
    CHECK(op(LKL_CONSOLE_WRITE_IN, "abcdef", 6, 0, &out) == 0 && out == 6);
    CHECK(lx_read(0, buf, 4) == 4 && memcmp(buf, "abcd", 4) == 0);
    CHECK(lx_read(0, buf, 16) == 2 && memcmp(buf, "ef", 2) == 0);
    CHECK(lx_read(0, buf, 16) == -11);
    CHECK(op(LKL_CONSOLE_WRITE_IN, "xy", 2, 0, &out) == 0 && out == 2);
    CHECK(op(LKL_CONSOLE_HUP_IN, NULL, 0, 0, &out) == 0);
    CHECK(lx_read(0, buf, 16) == 2);                                                                       /* drained first ... */
    CHECK(lx_read(0, buf, 16) == 0 && lx_read(0, buf, 16) == 0);                                           /* ... then EOF */
    CHECK(op(LKL_CONSOLE_WRITE_IN, "q", 1, 0, &out) == 22 /* EINVAL: stream closed */);

    /* ring full / wraparound: a callback gets a partial write, then EAGAIN; data comes back intact and in order */
    for (i = 0; i < sizeof(big); i++) big[i] = (char)(i * 31 + (i >> 8));
    r = lx_write(1, big, 40000);
    CHECK(r == 40000);
    r = lx_write(1, big + 40000, 40000);                                   /* only 25536 fit */
    CHECK(r == 65536 - 40000);
    CHECK(lx_write(1, big, 100) == -11);
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 30000, 0, &out) == 0 && out == 30000 && memcmp(buf, big, 30000) == 0);
    CHECK(lx_write(1, big + 65536, 100) == 100);                           /* room again; wraps around */
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 70000, 0, &out) == 0 && out == 65536 - 30000 + 100);
    CHECK(memcmp(buf, big + 30000, 65536 - 30000) == 0 && memcmp(buf + 65536 - 30000, big + 65536, 100) == 0);
    lkl_console_stats(&st);
    CHECK(st.full_events >= 2);

    /* /dev/console bridge: output into the stdout ring, input pulled from the stdin ring, irq raised by WRITE_IN */
    lkl_console_fini();
    CHECK(lkl_console_attach_tty() == 6 /* ENXIO: not initialised */);
    CHECK(lkl_console_init() == 0);
    tty_attach_ret = -19;
    CHECK(lkl_console_attach_tty() == 6 && tty_br != NULL);              /* kernel without a tty: not fatal, no irq source */
    { struct lkl_ctl_console_args w; memset(&w, 0, sizeof(w)); w.size = sizeof(w); w.flags = LKL_CONSOLE_WINSIZE; w.ws_rows = 24; w.ws_cols = 80;
      CHECK(lkl_console_op(LKL_CALL_KERNEL, &w) == 6 && tty_br->winsize(NULL) == 0); }   /* no kernel tty: ENXIO, nothing stored */
    tty_attach_ret = 7;
    __atomic_store_n(&tty_irqs, 0, __ATOMIC_SEQ_CST);
    CHECK(op(LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_TTY, "zz", 2, 0, &out) == 0 && out == 2);
    sleep_ms(30);
    CHECK(TTY_IRQS() == 0);                                                  /* no source: nothing raised */
    CHECK(tty_br->read(buf, 16) == 2);                                     /* drain it */
    CHECK(lkl_console_attach_tty() == 0 && lkl_console_attach_tty() == 0);
    CHECK(tty_br->write("login: ", 7) == 7 && tty_br->write("", 0) == 0);
    /* WINSIZE: stored, tty irq raised, consumed once by the kernel (peek does not consume); exclusive flag; sizes are u16 */
    { struct lkl_ctl_console_args a; unsigned short ws[4] = { 9, 9, 9, 9 }; int irq0 = TTY_IRQS();
      CHECK(tty_br->winsize != NULL && tty_br->winsize(NULL) == 0 && tty_br->winsize(ws) == 0 && ws[0] == 9);   /* nothing pending: ws untouched */
      memset(&a, 0, sizeof(a)); a.size = sizeof(a); a.flags = LKL_CONSOLE_WINSIZE; a.ws_rows = 24; a.ws_cols = 100; a.ws_xpixel = 1; a.ws_ypixel = 65535;
      CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 0);
      for (i = 0; i < 100 && TTY_IRQS() == irq0; i++) sleep_ms(5);
      CHECK(TTY_IRQS() > irq0);                                                /* the lkl-irq kthread raised the tty irq */
      CHECK(tty_br->winsize(NULL) == 1 && tty_br->winsize(NULL) == 1);       /* peek is not destructive */
      CHECK(tty_br->winsize(ws) == 1 && ws[0] == 24 && ws[1] == 100 && ws[2] == 1 && ws[3] == 65535);
      CHECK(tty_br->winsize(NULL) == 0 && tty_br->winsize(ws) == 0);         /* consumed once */
      a.ws_rows = 25; CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 0);       /* a second set while pending: the newest wins */
      a.ws_rows = 26; CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 0);
      CHECK(tty_br->winsize(ws) == 1 && ws[0] == 26 && tty_br->winsize(ws) == 0);
      a.flags = LKL_CONSOLE_WINSIZE | LKL_CONSOLE_HUP_IN; CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 22);   /* WINSIZE is exclusive */
      a.flags = LKL_CONSOLE_WINSIZE | LKL_CONSOLE_WRITE_IN; CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 22);
      a.flags = LKL_CONSOLE_WINSIZE | LKL_CONSOLE_TTY; CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 22);
      CHECK(tty_br->winsize(NULL) == 0);                                     /* rejected ops leave nothing pending */
    }
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 64, 0, &out) == 0 && out == 7 && memcmp(buf, "login: ", 7) == 0);
    CHECK(tty_br->read(buf, 16) < 0);                                      /* empty: nothing now */
    /* plain WRITE_IN feeds SPAWN stdin only: never the tty, no irq; WRITE_IN|TTY the reverse */
    { int irq0 = TTY_IRQS(); unsigned long long n0;
      CHECK(op(LKL_CONSOLE_WRITE_IN, "spawnin", 7, 0, &out) == 0 && out == 7);
      for (i = 0; i < 100 && TTY_IRQS() == irq0; i++) sleep_ms(5);
      CHECK(TTY_IRQS() > irq0 && tty_br->read(buf, 16) < 0);     /* the irq wakes blocked SPAWN-stdin readers; the tty ring stays empty */
      lkl_console_stats(&st); n0 = st.in_pending; CHECK(n0 == 7 && st.tty_in_pending == 0);
      CHECK(op(LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_TTY | LKL_CONSOLE_HUP_IN, "x", 1, 0, &out) == 22);   /* tty never hangs up */
      CHECK(op(LKL_CONSOLE_READ_OUT | LKL_CONSOLE_TTY, buf, 4, 0, &out) == 22);
      CHECK(op(LKL_CONSOLE_TTY, NULL, 0, 0, &out) == 22);
      CHECK(op(LKL_CONSOLE_HUP_IN, NULL, 0, 0, &out) == 0);              /* SPAWN stdin hup: the tty stream is unaffected */
      CHECK(op(LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_TTY, "t", 1, 0, &out) == 0 && out == 1);
      CHECK(tty_br->read(buf, 4) == 1 && buf[0] == 't');
      lkl_console_stats(&st); CHECK(st.tty_in_bytes >= 1 && st.tty_in_read == st.tty_in_bytes);
    }
    CHECK(op(LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_TTY, "root\n", 5, 0, &out) == 0 && out == 5);
    for (i = 0; i < 100 && TTY_IRQS() == 0; i++) sleep_ms(5);
    CHECK(TTY_IRQS() >= 1);                                                  /* the lkl-irq kthread ran lkl_trigger_irq(7) */
    CHECK(tty_br->read(buf, 3) == 3 && memcmp(buf, "roo", 3) == 0 && tty_br->read(buf, 16) == 2);
    {
        static char fill2[40000];

        memset(fill2, 'o', sizeof(fill2));
        CHECK(tty_br->write(fill2, sizeof(fill2)) == 40000);
        CHECK(tty_br->write(fill2, 40000) == 65536 - 40000);             /* ring full: partial, like the stdout files */
        CHECK(tty_br->write(fill2, 10) == -11);                            /* then refused; the kernel drops */
    }
    lkl_console_fini();                                                    /* frees the irq source */
    CHECK(tty_br->write("x", 1) < 0 && tty_br->read(buf, 1) < 0);        /* a stale bridge after fini is inert */
    CHECK(lkl_console_init() == 0);
    CHECK(op(LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_TTY, "a", 1, 0, &out) == 0);              /* no source after re-init: no raise */
    lkl_console_fini();
    CHECK(lkl_console_init() == 0);

    /* WRITE_IN|HUP_IN: write, then EOF */
    lkl_console_fini();
    CHECK(lkl_console_init() == 0);
    memset(con, 0, sizeof(con));
    CHECK(lkl_console_install_stdio() == 0);
    CHECK(op(LKL_CONSOLE_WRITE_IN | LKL_CONSOLE_HUP_IN, "end", 3, 0, &out) == 0 && out == 3);
    CHECK(lx_read(0, buf, 16) == 3 && lx_read(0, buf, 16) == 0);
    CHECK(op(LKL_CONSOLE_HUP_IN | LKL_CONSOLE_READ_OUT, buf, 4, 0, &out) == 0);          /* read + hup: hup already set */
    CHECK(op(LKL_CONSOLE_HUP_IN | LKL_CONSOLE_READ_ERR | LKL_CONSOLE_READ_OUT, buf, 4, 0, &out) == 22);
    /* short writes are atomic: a nearly full ring takes a 100-byte write whole or not at all, a big one partially */
    {
        static char fill[65536];

        memset(fill, 'f', sizeof(fill));
        CHECK(lx_write(1, fill, 65500) == 65500);
        CHECK(lx_write(1, fill, 100) == -11);                                  /* 36 bytes free: refused, not split */
        CHECK(lx_write(1, fill, 36) == 36);
        CHECK(op(LKL_CONSOLE_READ_OUT, fill, 70, 0, &out) == 0 && out == 70);
        CHECK(lx_write(1, fill, 5000) == 70);                                  /* > ATOMIC_WRITE: partial accept */
        CHECK(op(LKL_CONSOLE_READ_OUT, fill, 65536, 0, &out) == 0 && out == 65536);
        CHECK(op(LKL_CONSOLE_READ_OUT, fill, 65536, 0, &out) == 0 && out == 0);
    }
    lkl_console_fini();
    CHECK(lkl_console_init() == 0);
    memset(con, 0, sizeof(con));
    CHECK(lkl_console_install_stdio() == 0);

    /* WRITE_IN into a full ring: no timeout -> EAGAIN; with timeout waits for the Linux reader */
    memset(big, 'k', sizeof(big));
    lkl_console_fini();
    CHECK(lkl_console_init() == 0);                                         /* fresh rings, no HUP */
    memset(con, 0, sizeof(con));
    CHECK(lkl_console_install_stdio() == 0);
    CHECK(op(LKL_CONSOLE_WRITE_IN, big, 65536, 0, &out) == 0 && out == 65536);
    CHECK(op(LKL_CONSOLE_WRITE_IN, big, 10, 0, &out) == 35 /* EAGAIN */ && out == 0);
    {
        unsigned res[2] = { 99, 99 };
        long got = 0;

        pthread_create(&th[0], NULL, stdin_filler, res);
        sleep_ms(30);
        CHECK(res[0] == 99);                                                 /* still blocked on a full ring */
        while (got < 65536 + 1000) {
            r = lx_read(0, buf, 4096);
            if (r > 0) got += r; else sleep_ms(2);
        }
        pthread_join(th[0], NULL);
        CHECK(res[0] == 0 && res[1] == 1000);
    }
    CHECK(lx_read(0, buf, 4096) == -11);

    /* concurrent producers: per-write atomicity and per-producer order */
    {
        struct prod pr[3] = { { 0, 4000 }, { 1, 4000 }, { 2, 4000 } };
        unsigned long next[3] = { 0, 0, 0 }, total = 0, bad = 0;
        char acc[100 * 256];
        unsigned have = 0;
        void *rc[3];

        for (i = 0; i < 3; i++) pthread_create(&th[i], NULL, producer, &pr[i]);
        while (total < 3ul * 4000 * 100) {
            unsigned got = 0;
            if (op(LKL_CONSOLE_READ_OUT, acc + have, (unsigned)(sizeof(acc) - have), 200, &got) != 0) { bad++; break; }
            have += got;
            total += got;
            while (have >= 100) {
                int id; unsigned long n;
                if (sscanf(acc, "P%d:%lu", &id, &n) != 2 || id < 0 || id > 2 || n != next[id]) { bad++; have = 0; break; }
                next[id]++;
                memmove(acc, acc + 100, have - 100);
                have -= 100;
            }
            if (bad) break;
        }
        for (i = 0; i < 3; i++) pthread_join(th[i], &rc[i]);
        CHECK(bad == 0 && next[0] == 4000 && next[1] == 4000 && next[2] == 4000 && rc[0] == NULL && rc[1] == NULL && rc[2] == NULL);
    }

    /* argument validation, user-pointer path */
    {
        struct lkl_ctl_console_args a;

        memset(&a, 0, sizeof(a));
        CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 22);                      /* size 0 */
        a.size = sizeof(a);
        CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 22);                      /* flags 0 */
        a.flags = LKL_CONSOLE_READ_OUT | LKL_CONSOLE_READ_ERR;
        CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 22);                      /* two streams */
        a.flags = LKL_CONSOLE_READ_OUT; a.buf = NULL; a.buf_len = 10;
        CHECK(lkl_console_op(LKL_CALL_KERNEL, &a) == 22 && lkl_console_op(LKL_CALL_USER, &a) == 14);
        CHECK(lkl_console_op(9, &a) == 22);
        lx_write(1, "uu", 2);
        a.buf = buf; a.buf_len = 10;
        copy_fail = 1;
        CHECK(lkl_console_op(LKL_CALL_USER, &a) == 14);                        /* bytes already taken are reported */
        copy_fail = 0;
        CHECK(op(LKL_CONSOLE_READ_OUT, buf, 16, 0, &out) == 0);                /* (drain whatever is left) */
        a.flags = LKL_CONSOLE_WRITE_IN; a.buf = buf; a.buf_len = 5;
        copy_fail = 1;
        CHECK(lkl_console_op(LKL_CALL_USER, &a) == 14 && a.out_len == 0);
        copy_fail = 0;
        lx_write(1, "uu", 2);
        a.flags = LKL_CONSOLE_READ_OUT; a.buf_len = 10;
        CHECK(lkl_console_op(LKL_CALL_USER, &a) == 0 && a.out_len == 2 && memcmp(buf, "uu", 2) == 0);
    }

    /* DEAD wakes a sleeping reader with ENXIO; DEAD core refuses new ops */
    {
        int dr = -1;

        pthread_create(&th[0], NULL, dead_reader, &dr);
        sleep_ms(40);
        t0 = now_ms();
        lkl_host_dead_nounwind(LKL_HOST_DEAD_BUG);
        pthread_join(th[0], NULL);
        CHECK(dr == 6 && now_ms() - t0 < 2000);
        CHECK(op(LKL_CONSOLE_READ_OUT, buf, 4, 0, &out) == 6);
        lkl_host_dead_clear();
    }

    /* use-after-free regression: fini while a ctl reader sleeps in a ring wait and Linux-side callbacks keep writing.  fini
     * must wake the reader (ENXIO), wait for every in-flight user and only then free the rings; later callbacks fail with
     * EINVAL instead of touching freed ring memory. */
    {
        int dr = -1;

        con[0].used = con[1].used = con[2].used = 0;
        CHECK(lkl_console_init() == 0);
        CHECK(lkl_console_install_stdio() == 0);
        __atomic_store_n(&hammer_stop, 0, __ATOMIC_RELAXED); __atomic_store_n(&hammer_bad, 0, __ATOMIC_RELAXED);
        pthread_create(&th[0], NULL, dead_reader, &dr);
        pthread_create(&th[1], NULL, hammer, NULL);
        pthread_create(&th[2], NULL, hammer, NULL);
        sleep_ms(60);
        t0 = now_ms();
        lkl_console_fini();
        CHECK(now_ms() - t0 < 2000);
        pthread_join(th[0], NULL);
        CHECK(dr == 6 || dr == 0);                 /* data from the writers may satisfy the read before fini wakes it */
        sleep_ms(20);
        __atomic_store_n(&hammer_stop, 1, __ATOMIC_RELAXED);
        pthread_join(th[1], NULL);
        pthread_join(th[2], NULL);
        CHECK(__atomic_load_n(&hammer_bad, __ATOMIC_RELAXED) == 0);
        CHECK(lx_write(1, "x", 1) == -22);
    }

    /* fini */
    lkl_console_fini();
    lkl_console_fini();
    CHECK(op(LKL_CONSOLE_READ_OUT, buf, 4, 0, &out) == 6);
    CHECK(lkl_host_fini() == 0);
    CHECK(MOCK_LIVE() == 0 || MOCK_LIVE() < live_before);          /* the host layer frees its own on fini */

    printf("{\"test\":\"core_console_host\",\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", g_checks, g_fail, g_fail != 0);
    return g_fail != 0;
}
