/*
 * lkl_console.h - the PTY/console relay between lklctl and Linux processes (plan 2.4, K5).
 *
 * Three byte rings in the core: stdin (lklctl -> Linux), stdout and stderr (Linux -> lklctl).  A SPAWNed task
 * created with LKL_SPAWN_F_CONSOLE gets fds 0/1/2 installed as lkl_external_console files whose callbacks
 * read/write these rings, exactly as src/lkl/console_bridge.c does with native descriptors.  lklctl drives
 * them with the CONSOLE ctl op and relays them to console_server.c / a PTY in user space.  Linux's own kernel
 * console (printk, lkl_ops->print) is separate: it goes to the log ring and LOG_READ.
 *
 * Semantics (the user-space bridge's, kept):
 *   - read callback: bytes if any; EOF (0) after HUP_IN once drained; otherwise -EAGAIN (the Linux file has no
 *     poll: the guest sees EAGAIN, as with the old non-blocking socket read).
 *   - write callback: a write of up to LKL_CONSOLE_ATOMIC_WRITE bytes is accepted whole or not at all (concurrent
 *     processes' short lines never interleave); larger writes may be partial; a full ring accepts 0 and returns
 *     -EAGAIN (the callback runs with the CPU lease and must never block).
 *   - all processes spawned with the flag share the rings.
 * CONSOLE op WINSIZE (alone): sets the /dev/console tty window size (ws_rows/ws_cols/ws_xpixel/ws_ypixel of the args, TIOCSWINSZ semantics):
 *   the core stores it and raises the tty irq, the kernel's irq handler schedules a worker that calls tty_do_resize() (size stored,
 *   SIGWINCH to the foreground process group when it changed).  A size set while /dev/console is closed applies to the next open.
 *   ENXIO when the kernel has no tty; EINVAL when ORed with any other flag.
 * CONSOLE op: WRITE_IN|TTY feeds the kernel's /dev/console tty (separate ring, raises the tty irq); plain WRITE_IN feeds SPAWN stdin
 *   and never reaches the tty.  (exactly one of READ_OUT/READ_ERR/WRITE_IN per call, optionally ORed with HUP_IN; or HUP_IN alone):
 *   READ_OUT / READ_ERR  drain up to buf_len bytes; timeout_ms 0 = poll, else sleep up to timeout_ms for data.
 *                        out_len = bytes (0 on timeout, return value 0).
 *   WRITE_IN             append buf_len bytes (waits up to timeout_ms for space; partial writes are reported
 *                        in out_len; nothing accepted and no timeout left = EAGAIN).
 *   HUP_IN               stdin reaches EOF once drained.  Alone (no buffer) or ORed with WRITE_IN (write, then close).
 * Return: FreeBSD errno of the ctl call (ENXIO not initialised/dead, EINVAL, EFAULT, EAGAIN, EINTR).
 *
 * Lifetime: lkl_console_init() at BOOT (needs lkl_host_init), lkl_console_fini() at RESET/unload only - the rings
 * stay readable after HALT so lklctl can drain the final output.
 */
#ifndef LKL_CONSOLE_H
#define LKL_CONSOLE_H

#include "lkl_core_abi.h"

#define LKL_CONSOLE_RING_BYTES 65536u           /* per ring; power of two */
#define LKL_CONSOLE_ATOMIC_WRITE 4096u          /* Linux writes up to this size are accepted whole or not at all */

/* After lkl_start_kernel: attach the relay behind the kernel's /dev/console tty (stdout ring for output; the stdin ring is
 * pulled into the tty while /dev/console is open and a CONSOLE WRITE_IN raises the tty irq).  0, ENXIO (not initialised or
 * the kernel has no tty: SPAWN consoles still work), ENOMEM.  Idempotent; undone by lkl_console_fini. */
int  lkl_console_attach_tty(void);

int  lkl_console_init(void);
/* 0, or EBUSY (state untouched, retryable) when a ctl op / callback is still inside a ring after ~10 s. */
int  lkl_console_fini(void);

/* core/proc's cfg.spawn_prepare: for LKL_SPAWN_F_CONSOLE binds the (unbound) child task, installs the stdio files, unbinds.
 * 0 or a FreeBSD errno (EIO: bind/install failed, ENXIO: not initialised).  No flag: no-op. */
int  lkl_console_spawn_prepare(void *child_handle, lkl_u32 spawn_flags);

/* Install fd 0 (stdin ring), 1 (stdout ring), 2 (stderr ring) in the Linux task bound to the CALLING thread
 * (the new child, bound like for exec).  0 or a negative Linux errno; on failure nothing stays installed. */
int  lkl_console_install_stdio(void);

/* CONSOLE ctl op: `a` is the KERNEL copy of the args; callflags = LKL_CALL_*. */
int  lkl_console_op(lkl_u32 callflags, struct lkl_ctl_console_args *a);

struct lkl_console_stats {
    lkl_u64 in_bytes, out_bytes, err_bytes;     /* accepted into the rings */
    lkl_u64 in_read, out_read, err_read;        /* taken out of the rings */
    lkl_u64 full_events;                        /* write callbacks/ops that found a ring full */
    lkl_u32 in_pending, out_pending, err_pending;
    lkl_u32 in_hup;
    lkl_u64 tty_in_bytes, tty_in_read;          /* the /dev/console tty input ring */
    lkl_u32 tty_in_pending;
};
void lkl_console_stats(struct lkl_console_stats *out);

#endif
