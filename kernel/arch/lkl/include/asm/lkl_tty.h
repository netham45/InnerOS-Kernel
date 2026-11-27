/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_TTY_H
#define _ASM_LKL_TTY_H

/*
 * Bridge behind /dev/console (arch/lkl/kernel/console.c, CONFIG_TTY): the in-kernel core attaches its console relay
 * (plan 2.4).  Output of the tty is handed to write(); when the core raises the returned irq, the tty pulls pending
 * input through read().  Both callbacks run with the CPU lease and must not block.
 */
struct lkl_tty_bridge {
	long (*read)(char *buffer, unsigned long length);	/* bytes, 0 = EOF (ignored), < 0 = nothing now */
	long (*write)(const char *buffer, unsigned long length);	/* bytes accepted; <= 0 = dropped */
	/* Window size: ws == NULL peeks (1 = a new size is pending), else consumes it into ws[4] = rows, cols, xpixel, ypixel
	 * and returns 1; 0 = none.  Called with the CPU lease, never blocks.  The core raises the tty irq after setting one. */
	int (*winsize)(unsigned short *ws);
};

/* The irq number the core raises on new input (> 0), or -ENODEV without a tty (CONFIG_TTY off / not initialised). */
int lkl_tty_bridge_attach(const struct lkl_tty_bridge *bridge);

/* Wake readers blocked on a console stdin file (called when the core raised the console irq). */
void lkl_external_console_input_wake(void);

#endif
