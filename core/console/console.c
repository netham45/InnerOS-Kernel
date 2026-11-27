/*
 * console.c - see lkl_console.h.
 *
 * Each ring: one host mutex (short critical sections, no copies to/from user memory under it) and one 32-bit
 * wake word `seq` that every put and take advances; waiters sleep on it with lkl_host_wait_ms.
 */
#include <stddef.h>
#include "lkl_console.h"
#include "lkl_kimports.h"
#include "lkl_host.h"
#include "lkl_mw.h"
#include "lkl_ft.h"
#include "uapi/asm/host_ops.h"

extern struct lkl_kimports lkl_core_imports __attribute__((visibility("hidden")));
#define KI (&lkl_core_imports)
#define OPS (&lkl_core_host_ops)

/* kernel/tools/lkl/include/lkl_external_task.h */
struct lkl_external_console_ops {
    long (*read)(lkl_u64 cookie, char *buffer, unsigned long length);
    long (*write)(lkl_u64 cookie, const char *buffer, unsigned long length);
};
extern int lkl_external_console_install(unsigned int fd, const struct lkl_external_console_ops *ops, lkl_u64 cookie,
                                        int flags);
extern long lkl_syscall(long no, long *params);
extern int lkl_trigger_irq(int irq);
/* kernel/arch/lkl/include/asm/lkl_tty.h */
struct lkl_tty_bridge {
    long (*read)(char *buffer, unsigned long length);
    long (*write)(const char *buffer, unsigned long length);
    int (*winsize)(unsigned short *ws);
};
extern int lkl_tty_bridge_attach(const struct lkl_tty_bridge *bridge);
struct lkl_external_task;
extern int lkl_external_task_bind(struct lkl_external_task *task);
extern int lkl_external_task_unbind(struct lkl_external_task *task);

#define LX_O_RDONLY 0
#define LX_O_WRONLY 1
#define LX_NR_CLOSE 57
#define LX_EAGAIN   11
#define LX_EINVAL   22

#define E_NXIO   6
#define E_BUSY   16
#define E_IO     5
#define E_INTR   4
#define E_INVAL  22
#define E_NOMEM  12
#define E_FAULT  14
#define E_AGAIN  35

#define RING_MASK (LKL_CONSOLE_RING_BYTES - 1u)
#define XFER      2048u                         /* bounce chunk for copyin/copyout */

enum { R_IN, R_OUT, R_ERR, R_TTYIN, R_N };      /* R_TTYIN: input of the kernel's /dev/console tty (separate from SPAWN stdin) */

struct ring {
    void    *lock;              /* lkl_host_hlock: ring_put/ring_take are short, non-sleeping, and run inside the users gate (an unwound caller would leak a gate user and wedge fini) */
    lkl_u8  *buf;
    lkl_u32  head, tail;                        /* monotonic byte counters; used = head - tail */
    lkl_u32  seq;                               /* wake word */
    lkl_u32  hup;                               /* stdin only */
    lkl_u64  put_bytes, got_bytes, full_events;
};

static struct {
    int ready;
    int tty_src;                                /* lkl-irq source that tells the kernel tty about new input; -1 = none */
    struct ring r[R_N];
    lkl_u64 ws_val;                             /* WINSIZE: rows | cols << 16 | xpixel << 32 | ypixel << 48 (one atomic word) */
    lkl_u32 ws_pending;                         /* set after ws_val is stored; consumed by the kernel tty (tty_winsize) */
} g;

/* Use gate.  Every path that touches the rings (ctl ops, the Linux-side file/tty callbacks, stats) is counted in `users`
 * while it runs; lkl_console_fini() clears `ready`, wakes every ring sleeper and waits for `users` to reach zero BEFORE it
 * frees the ring mutexes/buffers and zeroes `g` (a ctl CONSOLE op or an LKL kthread writing to the tty is routinely still
 * inside a ring op when HALT/RESET tears the console down: the registry-header + mutex use-after-free). */
static lkl_u32 users;
#define READY() __atomic_load_n(&g.ready, __ATOMIC_SEQ_CST)

static void
gate_leave(void)
{
    if (__atomic_sub_fetch(&users, 1, __ATOMIC_SEQ_CST) == 0)
        lkl_host_wake(&users);
}

static int
gate_enter(void)
{
    __atomic_add_fetch(&users, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g.ready, __ATOMIC_SEQ_CST))
        return 1;
    gate_leave();
    return 0;
}

static void
zero(void *p, unsigned long n)
{
    lkl_u8 *d = p;

    while (n--)
        *d++ = 0;
}

/* Everything except `ready`, which late gate_enter() callers read concurrently (always via atomics). */
static void
reset_state(void)
{
    zero(&g.tty_src, sizeof(g) - __builtin_offsetof(__typeof__(g), tty_src));
}

static void
cp(void *dst, const void *src, unsigned long n)
{
    lkl_u8 *d = dst;
    const lkl_u8 *s = src;

    while (n--)
        *d++ = *s++;
}

static void
ring_wake(struct ring *r)
{
    __atomic_add_fetch(&r->seq, 1, __ATOMIC_SEQ_CST);
    lkl_host_wake(&r->seq);
}

/* Bytes waiting in the ring: a lock-free diagnostic read (stale by at most one put/take) for the missed-wake check of a timed-out wait. */
static lkl_u32
ring_used(struct ring *r)
{
    return __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) - __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
}

/* Append up to n bytes; returns the number accepted.  Never blocks. */
/* atomic_max: a write of at most that many bytes is accepted whole or not at all (like PIPE_BUF), so concurrent
 * writers' short lines never interleave; 0 = partial accepts are fine. */
static lkl_u32
ring_put(struct ring *r, const void *src, lkl_u32 n, lkl_u32 atomic_max)
{
    lkl_u32 free_, i, pos;

    lkl_host_hlock_lock(r->lock);
    free_ = LKL_CONSOLE_RING_BYTES - (r->head - r->tail);
    if (n > free_) {
        n = n <= atomic_max ? 0 : free_;
        r->full_events++;
    }
    pos = r->head & RING_MASK;
    for (i = 0; i < n; i++)
        r->buf[(pos + i) & RING_MASK] = ((const lkl_u8 *)src)[i];
    r->head += n;
    r->put_bytes += n;
    lkl_host_hlock_unlock(r->lock);
    if (n != 0)
        ring_wake(r);
    return n;
}

/* Take up to n bytes; returns the number taken (0 when empty). */
static lkl_u32
ring_take(struct ring *r, void *dst, lkl_u32 n)
{
    lkl_u32 used, i, pos;

    lkl_host_hlock_lock(r->lock);
    used = r->head - r->tail;
    if (n > used)
        n = used;
    pos = r->tail & RING_MASK;
    for (i = 0; i < n; i++)
        ((lkl_u8 *)dst)[i] = r->buf[(pos + i) & RING_MASK];
    r->tail += n;
    r->got_bytes += n;
    lkl_host_hlock_unlock(r->lock);
    if (n != 0)
        ring_wake(r);
    return n;
}

/* ---- Linux side: the console file callbacks --------------------------------------------- */

static long
in_read_body(lkl_u64 cookie, char *buffer, unsigned long length)
{
    struct ring *r = &g.r[R_IN];
    lkl_u32 n;

    (void)cookie;
    if (!READY())
        return -LX_EINVAL;
    n = ring_take(r, buffer, length > 0x7fffffffu ? 0x7fffffffu : (lkl_u32)length);
    if (n != 0)
        return (long)n;
    return __atomic_load_n(&r->hup, __ATOMIC_ACQUIRE) != 0 && r->head == r->tail ? 0 : -LX_EAGAIN;
}

static long
out_write_body(lkl_u64 cookie, const char *buffer, unsigned long length)
{
    struct ring *r;
    lkl_u32 n;

    if (!READY() || (cookie != R_OUT && cookie != R_ERR))
        return -LX_EINVAL;
    r = &g.r[cookie];
    if (length == 0)
        return 0;
    n = ring_put(r, buffer, length > 0x7fffffffu ? 0x7fffffffu : (lkl_u32)length, LKL_CONSOLE_ATOMIC_WRITE);
    return n != 0 ? (long)n : -LX_EAGAIN;
}

static long
in_read(lkl_u64 cookie, char *buffer, unsigned long length)
{
    long r;

    if (!gate_enter())
        return -LX_EINVAL;
    r = in_read_body(cookie, buffer, length);
    gate_leave();
    return r;
}

static long
out_write(lkl_u64 cookie, const char *buffer, unsigned long length)
{
    long r;
    lkl_u64 ft0 = lkl_ft_tsc();

    if (!gate_enter())
        return -LX_EINVAL;
    r = out_write_body(cookie, buffer, length);
    gate_leave();
    LKL_FT_END("con.write", ft0);               /* function timers: the guest's console output into the ring (+ the reader's wake) */
    return r;
}

/* ---- /dev/console: the kernel tty's bridge (kernel/arch/lkl/kernel/console.c) ---------------- */

static int tty_irq;

static long
tty_read_body(char *buffer, unsigned long length)
{
    struct ring *r = &g.r[R_TTYIN];
    lkl_u32 n;

    if (!READY())
        return -LX_EINVAL;
    n = ring_take(r, buffer, length > 0x7fffffffu ? 0x7fffffffu : (lkl_u32)length);
    return n != 0 ? (long)n : -LX_EAGAIN;
}

static long
tty_write_body(const char *buffer, unsigned long length)
{
    struct ring *r = &g.r[R_OUT];
    lkl_u32 n;

    if (!READY())
        return -LX_EINVAL;
    if (length == 0)
        return 0;
    n = ring_put(r, buffer, length > 0x7fffffffu ? 0x7fffffffu : (lkl_u32)length, LKL_CONSOLE_ATOMIC_WRITE);
    return n != 0 ? (long)n : -LX_EAGAIN;
}

static long
tty_read(char *buffer, unsigned long length)
{
    long r;

    if (!gate_enter())
        return -LX_EINVAL;
    r = tty_read_body(buffer, length);
    gate_leave();
    return r;
}

static long
tty_write(const char *buffer, unsigned long length)
{
    long r;
    lkl_u64 ft0 = lkl_ft_tsc();

    if (!gate_enter())
        return -LX_EINVAL;
    r = tty_write_body(buffer, length);
    gate_leave();
    LKL_FT_END("con.write", ft0);
    return r;
}

/* Pending WINSIZE for the kernel tty: ws == NULL peeks (1 = a new size is pending), else consumes it into ws[4] = rows, cols,
 * xpixel, ypixel and returns 1; 0 = nothing pending.  Lock-free: ws_val is stored before ws_pending is set, so a consume that
 * wins a racing second op sees the newer value, and one that loses just re-reads the same size (tty_do_resize ignores equal). */
static int
tty_winsize(unsigned short *ws)
{
    lkl_u64 v;
    int r = 0;

    if (!gate_enter())
        return 0;
    if (ws == NULL) {
        r = __atomic_load_n(&g.ws_pending, __ATOMIC_ACQUIRE) != 0;
    } else if (__atomic_exchange_n(&g.ws_pending, 0, __ATOMIC_ACQ_REL) != 0) {
        v = __atomic_load_n(&g.ws_val, __ATOMIC_ACQUIRE);
        ws[0] = (unsigned short)(v & 0xffff);
        ws[1] = (unsigned short)((v >> 16) & 0xffff);
        ws[2] = (unsigned short)((v >> 32) & 0xffff);
        ws[3] = (unsigned short)((v >> 48) & 0xffff);
        r = 1;
    }
    gate_leave();
    return r;
}

static const struct lkl_tty_bridge tty_bridge = { .read = tty_read, .write = tty_write, .winsize = tty_winsize };

static void
tty_irq_fn(void *unused)                        /* lkl-irq kthread: takes the lease itself */
{
    lkl_u64 ft0 = lkl_ft_tsc();

    (void)unused;
    if (tty_irq > 0)
        (void)lkl_trigger_irq(tty_irq);
    LKL_FT_END("irq.tty", ft0);
}

int
lkl_console_attach_tty(void)
{
    int src, irq;

    if (!READY())
        return E_NXIO;
    if (g.tty_src >= 0)
        return 0;
    src = lkl_host_irq_src_alloc(tty_irq_fn, NULL, NULL);
    if (src < 0)
        return E_NOMEM;
    irq = lkl_tty_bridge_attach(&tty_bridge);
    if (irq <= 0) {
        lkl_host_irq_src_free(src);
        return E_NXIO;                          /* the kernel has no tty: SPAWN consoles still work */
    }
    tty_irq = irq;
    __atomic_store_n(&g.tty_src, src, __ATOMIC_RELEASE);
    return 0;
}

/* New stdin bytes / HUP: let the kernel tty (if /dev/console is open) pull them. */
static void
tty_input_raised(void)
{
    int src = __atomic_load_n(&g.tty_src, __ATOMIC_ACQUIRE);

    if (src >= 0)
        lkl_host_irq_raise(src);
}

static const struct lkl_external_console_ops stdin_ops = { .read = in_read, .write = NULL };
static const struct lkl_external_console_ops stdout_ops = { .read = NULL, .write = out_write };

int
lkl_console_install_stdio(void)
{
    long p[6] = { 0, 0, 0, 0, 0, 0 };
    int r;

    if (!READY())
        return -LX_EINVAL;
    /* The task inherits fds 0-2 from the launcher (a clone of the kernel's init task, which opened /dev/console now that the
     * kernel has a console tty): replace them, the install refuses an occupied fd (EBUSY).  EBADF is fine. */
    for (p[0] = 0; p[0] < 3; p[0]++)
        (void)lkl_syscall(LX_NR_CLOSE, p);
    p[0] = 0;
    r = lkl_external_console_install(0, &stdin_ops, 0, LX_O_RDONLY);
    if (r != 0)
        return r;
    r = lkl_external_console_install(1, &stdout_ops, R_OUT, LX_O_WRONLY);
    if (r != 0) {
        p[0] = 0;
        (void)lkl_syscall(LX_NR_CLOSE, p);
        return r;
    }
    r = lkl_external_console_install(2, &stdout_ops, R_ERR, LX_O_WRONLY);
    if (r != 0) {
        p[0] = 1;
        (void)lkl_syscall(LX_NR_CLOSE, p);
        p[0] = 0;
        (void)lkl_syscall(LX_NR_CLOSE, p);
    }
    return r;
}

int
lkl_console_spawn_prepare(void *child_handle, lkl_u32 spawn_flags)
{
    int r, u;

    if ((spawn_flags & LKL_SPAWN_F_CONSOLE) == 0)
        return 0;
    if (!READY())
        return E_NXIO;
    r = lkl_external_task_bind(child_handle);
    if (r != 0)
        return E_IO;
    r = lkl_console_install_stdio();
    u = lkl_external_task_unbind(child_handle);
    return r != 0 || u != 0 ? E_IO : 0;
}

/* ---- ctl side -------------------------------------------------------------------------------- */

static int
ctl_copyin(lkl_u32 cf, void *dst, const void *src, lkl_u32 n)
{
    if (cf == LKL_CALL_KERNEL) {
        cp(dst, src, n);
        return 0;
    }
    return KI->copyin(src, dst, n) != 0 ? E_FAULT : 0;
}

static int
ctl_copyout(lkl_u32 cf, void *dst, const void *src, lkl_u32 n)
{
    if (cf == LKL_CALL_KERNEL) {
        cp(dst, src, n);
        return 0;
    }
    return KI->copyout(src, dst, n) != 0 ? E_FAULT : 0;
}

static int
wait_result(int w)
{
    return w == 1 ? E_NXIO : 0;                 /* 1: DEAD; 2: timeout is handled by the caller */
}

static int
op_read(lkl_u32 cf, struct ring *r, struct lkl_ctl_console_args *a)
{
    lkl_u8 chunk[XFER];
    lkl_u32 total = 0;
    int e;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("console.read"));

    for (;;) {
        lkl_u32 seq = __atomic_load_n(&r->seq, __ATOMIC_ACQUIRE), n;

        if (!READY())
            return E_NXIO;                      /* sampled `seq` first: fini's ring_wake after this check moves it */

        while (total < a->buf_len) {
            lkl_u32 want = a->buf_len - total < XFER ? a->buf_len - total : XFER;

            n = ring_take(r, chunk, want);
            if (n == 0)
                break;
            e = ctl_copyout(cf, (lkl_u8 *)a->buf + total, chunk, n);
            if (e != 0) {
                a->out_len = total;
                return e;
            }
            total += n;
        }
        if (total != 0 || total == a->buf_len || a->timeout_ms == 0)
            break;
        /* nothing yet: sleep until the ring's word moves (a producer), then retry */
        e = lkl_mw_wait_ms(&mw, &r->seq, seq, a->timeout_ms);
        if (e == 2) {
            if (ring_used(r) != 0)              /* timed out with the word unmoved and bytes waiting: a put that did not wake us */
                lkl_mw_found(&mw, &r->seq);
            break;
        }
        if (e != 0)
            return wait_result(e);
        if (!__atomic_load_n(&g.ready, __ATOMIC_SEQ_CST))
            return E_NXIO;                      /* lkl_console_fini woke us: the rings are going away */
        a->timeout_ms = a->timeout_ms;          /* spurious/other wake: loop; total remains 0 */
    }
    a->out_len = total;
    return 0;
}

static int
op_write_in(lkl_u32 cf, struct ring *r, struct lkl_ctl_console_args *a)
{
    lkl_u8 chunk[XFER];
    lkl_u32 total = 0;
    int e;
    struct lkl_mw_w mw = LKL_MW_W(LKL_MW_SITE("console.write"));

    if (__atomic_load_n(&r->hup, __ATOMIC_ACQUIRE) != 0)
        return E_INVAL;                         /* after HUP_IN the stream is closed */
    while (total < a->buf_len) {
        lkl_u32 want = a->buf_len - total < XFER ? a->buf_len - total : XFER, n, seq;

        e = ctl_copyin(cf, chunk, (const lkl_u8 *)a->buf + total, want);
        if (e != 0) {
            a->out_len = total;
            return total != 0 ? 0 : e;
        }
        seq = __atomic_load_n(&r->seq, __ATOMIC_ACQUIRE);
        if (!READY())
            return E_NXIO;
        n = ring_put(r, chunk, want, 0);
        total += n;
        if (n == want)
            continue;
        /* the ring is full: the part of this chunk that did not fit is retried after the reader makes room.
         * Re-copying from the caller's buffer keeps the accounting exact (total counts accepted bytes only). */
        if (a->timeout_ms == 0)
            break;
        e = lkl_mw_wait_ms(&mw, &r->seq, seq, a->timeout_ms);
        if (e == 2) {
            if (ring_used(r) < LKL_CONSOLE_RING_BYTES)      /* timed out with the word unmoved and room in the ring: a take that did not wake us */
                lkl_mw_found(&mw, &r->seq);
            break;
        }
        if (e != 0)
            return wait_result(e);
        if (!__atomic_load_n(&g.ready, __ATOMIC_SEQ_CST))
            return E_NXIO;
    }
    a->out_len = total;
    if (total == 0 && a->buf_len != 0)
        return E_AGAIN;
    return 0;
}

/* WINSIZE: remember the size and raise the tty irq; the kernel's irq handler hands the resize to a worker (tty_do_resize needs
 * a task: it takes the tty's winsize mutex) which delivers SIGWINCH to the foreground group like TIOCSWINSZ.  ENXIO without a
 * kernel tty (never attached: CONFIG_TTY off). */
static int
op_winsize(const struct lkl_ctl_console_args *a)
{
    int src = __atomic_load_n(&g.tty_src, __ATOMIC_ACQUIRE);

    if (src < 0)
        return E_NXIO;
    __atomic_store_n(&g.ws_val, (lkl_u64)a->ws_rows | ((lkl_u64)a->ws_cols << 16) | ((lkl_u64)a->ws_xpixel << 32) |
                     ((lkl_u64)a->ws_ypixel << 48), __ATOMIC_RELEASE);
    __atomic_store_n(&g.ws_pending, 1, __ATOMIC_RELEASE);
    lkl_host_irq_raise(src);
    return 0;
}

static int
console_op_body(lkl_u32 callflags, struct lkl_ctl_console_args *a)
{
    lkl_u32 f;
    int hup, tty, e;

    if (a == NULL || a->size < sizeof(*a) || callflags > LKL_CALL_KERNEL)
        return E_INVAL;
    if (!READY() || lkl_host_is_dead())
        return E_NXIO;
    f = a->flags;
    a->out_len = 0;
    if ((f & LKL_CONSOLE_WINSIZE) != 0)
        return f == LKL_CONSOLE_WINSIZE ? op_winsize(a) : E_INVAL;
    hup = (f & LKL_CONSOLE_HUP_IN) != 0;
    tty = (f & LKL_CONSOLE_TTY) != 0;
    f &= ~(LKL_CONSOLE_HUP_IN | LKL_CONSOLE_TTY);
    if (tty && (f != LKL_CONSOLE_WRITE_IN || hup))
        return E_INVAL;                         /* the tty never hangs up; TTY only qualifies WRITE_IN */
    if (f != 0 && f != LKL_CONSOLE_READ_OUT && f != LKL_CONSOLE_READ_ERR && f != LKL_CONSOLE_WRITE_IN)
        return E_INVAL;
    if (f != 0 && a->buf_len != 0 && a->buf == NULL)
        return callflags == LKL_CALL_KERNEL ? E_INVAL : E_FAULT;
    if (f == 0 && !hup)
        return E_INVAL;
    switch (f) {
    case LKL_CONSOLE_READ_OUT: e = op_read(callflags, &g.r[R_OUT], a); break;
    case LKL_CONSOLE_READ_ERR: e = op_read(callflags, &g.r[R_ERR], a); break;
    case LKL_CONSOLE_WRITE_IN: e = op_write_in(callflags, &g.r[tty ? R_TTYIN : R_IN], a); break;
    default: e = 0; break;
    }
    if (hup && (e == 0 || (f == LKL_CONSOLE_WRITE_IN && a->out_len != 0))) {       /* WRITE_IN|HUP_IN: close after the write */
        __atomic_store_n(&g.r[R_IN].hup, 1, __ATOMIC_RELEASE);
        ring_wake(&g.r[R_IN]);
    }
    /* The console irq also wakes Linux readers sleeping on a SPAWN stdin file (kernel external_console_read_iter): raise it
     * for every input byte and for a hangup, tty or not (the tty irq handler only pulls the tty ring while /dev/console is
     * open).  After the ring state is final: the woken reader re-reads it. */
    if ((f == LKL_CONSOLE_WRITE_IN && a->out_len != 0) || (hup && g.r[R_IN].hup))
        tty_input_raised();
    return e;
}

int
lkl_console_op(lkl_u32 callflags, struct lkl_ctl_console_args *a)
{
    int e;

    if (!gate_enter())
        return E_NXIO;
    e = console_op_body(callflags, a);
    gate_leave();
    return e;
}

/* ---- lifecycle ------------------------------------------------------------------------------- */

int
lkl_console_init(void)
{
    int i;

    if (READY())
        return 0;
    reset_state();
    for (i = 0; i < R_N; i++) {
        g.r[i].lock = lkl_host_hlock_alloc();
        g.r[i].buf = OPS->mem_alloc(LKL_CONSOLE_RING_BYTES);
        if (g.r[i].lock == NULL || g.r[i].buf == NULL)
            goto fail;
    }
    g.tty_src = -1;
    __atomic_store_n(&g.ready, 1, __ATOMIC_SEQ_CST);
    return 0;
fail:
    for (i = 0; i < R_N; i++) {
        if (g.r[i].lock != NULL)
            lkl_host_hlock_free(g.r[i].lock);
        if (g.r[i].buf != NULL)
            OPS->mem_free(g.r[i].buf);
    }
    reset_state();
    return E_NOMEM;
}

int
lkl_console_fini(void)
{
    int i;
    lkl_u32 left = 10000, u;

    if (!READY())
        return 0;
    __atomic_store_n(&g.ready, 0, __ATOMIC_SEQ_CST);
    /* No new user can get in.  Wake the ones asleep in a ring wait (they sampled `seq` before re-checking `ready`, so a
     * wake after this store cannot be missed) and sleep until the last user leaves (gate_leave wakes `users`). */
    for (i = 0; i < R_N; i++)
        ring_wake(&g.r[i]);
    while ((u = __atomic_load_n(&users, __ATOMIC_SEQ_CST)) != 0) {
        if (left == 0 || lkl_host_wait_ms_teardown(&users, u, left) == 2) {
            if (__atomic_load_n(&users, __ATOMIC_SEQ_CST) != 0) {
                __atomic_store_n(&g.ready, 1, __ATOMIC_SEQ_CST);        /* state intact: HALT reports EBUSY and can be retried */
                return E_BUSY;
            }
        }
        left = left > 100 ? left - 100 : 0;
    }
    if (g.tty_src >= 0)
        lkl_host_irq_src_free(g.tty_src);
    for (i = 0; i < R_N; i++) {
        lkl_host_hlock_free(g.r[i].lock);
        OPS->mem_free(g.r[i].buf);
    }
    reset_state();
    return 0;
}

void
lkl_console_stats(struct lkl_console_stats *out)
{
    zero(out, sizeof(*out));
    if (!gate_enter())
        return;
    out->in_bytes = g.r[R_IN].put_bytes;
    out->out_bytes = g.r[R_OUT].put_bytes;
    out->err_bytes = g.r[R_ERR].put_bytes;
    out->in_read = g.r[R_IN].got_bytes;
    out->out_read = g.r[R_OUT].got_bytes;
    out->err_read = g.r[R_ERR].got_bytes;
    out->full_events = g.r[R_IN].full_events + g.r[R_OUT].full_events + g.r[R_ERR].full_events + g.r[R_TTYIN].full_events;
    out->tty_in_bytes = g.r[R_TTYIN].put_bytes;
    out->tty_in_read = g.r[R_TTYIN].got_bytes;
    out->tty_in_pending = g.r[R_TTYIN].head - g.r[R_TTYIN].tail;
    out->in_pending = g.r[R_IN].head - g.r[R_IN].tail;
    out->out_pending = g.r[R_OUT].head - g.r[R_OUT].tail;
    out->err_pending = g.r[R_ERR].head - g.r[R_ERR].tail;
    out->in_hup = g.r[R_IN].hup;
    gate_leave();
}
