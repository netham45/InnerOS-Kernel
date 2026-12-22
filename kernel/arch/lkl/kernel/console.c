#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/console.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/tty_port.h>
#include <asm/irq.h>
#include <asm/lkl_tty.h>
#include <asm/host_ops.h>

static void console_write(struct console *con, const char *str, unsigned len)
{
	if (lkl_ops->print)
		lkl_ops->print(str, len);
}

#ifdef CONFIG_LKL_EARLY_CONSOLE
static struct console lkl_boot_console = {
	.name	= "lkl_boot_console",
	.write	= console_write,
	.flags	= CON_PRINTBUFFER | CON_BOOT,
	.index	= -1,
};

int __init lkl_boot_console_init(void)
{
	register_console(&lkl_boot_console);
	return 0;
}
early_initcall(lkl_boot_console_init);
#endif

#ifdef CONFIG_TTY
/*
 * /dev/console.  The kernel console (printk) stays on the host print op (the core's log ring), but a process that
 * opens /dev/console (PID 1, systemd) needs a real tty behind lkl_console.  This is a minimal raw tty whose bytes
 * go through a bridge the core attaches (console relay, plan 2.4): output is handed to bridge->write (the console
 * stdout ring read by lklctl), input is pulled from bridge->read when the core raises the tty irq.  Without a
 * bridge (bare K1 boot, early boot) output goes to the host print op and there is no input.
 * The tty is raw (no echo, no line editing, no output post-processing): the terminal semantics belong to the
 * controller side that owns the PTY, exactly like the stdio files of a SPAWNed task.
 */
static const struct lkl_tty_bridge *tty_bridge;
static struct tty_driver *lkl_tty_driver;
static struct tty_port lkl_tty_port;
static int lkl_tty_irq_no;

/* Core entry (blob-internal): see asm/lkl_tty.h. */
int lkl_tty_bridge_attach(const struct lkl_tty_bridge *bridge)
{
	if (!lkl_tty_driver || lkl_tty_irq_no <= 0)
		return -ENODEV;
	WRITE_ONCE(tty_bridge, bridge);
	return lkl_tty_irq_no;
}

/* tty_port_open/close dereference port->ops unconditionally (tty_port_init leaves it NULL). */
static const struct tty_port_operations lkl_tty_port_ops = {};

/*
 * Window size (CONSOLE WINSIZE): the last size set through the core, applied to every tty that is opened later (a tty struct
 * only exists while /dev/console is open) and, when it is open, through tty_do_resize() = TIOCSWINSZ: it stores the size and
 * sends SIGWINCH to the foreground process group when the size changed, exactly as stock Linux.  tty_do_resize takes the tty's
 * winsize mutex, so it runs from a worker (task context), not from the tty irq.
 */
static struct winsize lkl_tty_ws;
static DEFINE_MUTEX(lkl_tty_ws_lock);

static void lkl_tty_resize_fn(struct work_struct *work)
{
	const struct lkl_tty_bridge *bridge = READ_ONCE(tty_bridge);
	unsigned short v[4];

	if (!bridge || !bridge->winsize)
		return;
	while (bridge->winsize(v) > 0) {
		struct tty_struct *tty;
		struct winsize ws = { .ws_row = v[0], .ws_col = v[1], .ws_xpixel = v[2], .ws_ypixel = v[3] };

		mutex_lock(&lkl_tty_ws_lock);
		lkl_tty_ws = ws;
		tty = tty_port_tty_get(&lkl_tty_port);
		if (tty) {
			tty_do_resize(tty, &ws);
			tty_kref_put(tty);
		}
		mutex_unlock(&lkl_tty_ws_lock);
	}
}
static DECLARE_WORK(lkl_tty_resize_work, lkl_tty_resize_fn);

static int lkl_tty_install(struct tty_driver *driver, struct tty_struct *tty)
{
	int ret = tty_port_install(&lkl_tty_port, driver, tty);

	if (!ret) {
		mutex_lock(&lkl_tty_ws_lock);
		tty->winsize = lkl_tty_ws;	/* not visible to anyone yet */
		mutex_unlock(&lkl_tty_ws_lock);
	}
	return ret;
}

static void lkl_tty_pump(void);

static int lkl_tty_open(struct tty_struct *tty, struct file *filp)
{
	int ret = tty_port_open(&lkl_tty_port, tty, filp);

	if (!ret)
		lkl_tty_pump();		/* input that arrived while nobody had /dev/console open */
	return ret;
}

static void lkl_tty_close(struct tty_struct *tty, struct file *filp)
{
	tty_port_close(&lkl_tty_port, tty, filp);
}

static ssize_t lkl_tty_write(struct tty_struct *tty, const u8 *buf, size_t count)
{
	const struct lkl_tty_bridge *bridge = READ_ONCE(tty_bridge);

	if (bridge && bridge->write)
		(void)bridge->write((const char *)buf, count);	/* a full ring drops: a console never blocks */
	else if (lkl_ops->print)
		lkl_ops->print((const char *)buf, count);
	return count;
}

static unsigned int lkl_tty_write_room(struct tty_struct *tty)
{
	return 4096;
}

static const struct tty_operations lkl_tty_ops = {
	.install	= lkl_tty_install,
	.open		= lkl_tty_open,
	.close		= lkl_tty_close,
	.write		= lkl_tty_write,
	.write_room	= lkl_tty_write_room,
};

static void lkl_tty_pump(void)
{
	const struct lkl_tty_bridge *bridge = READ_ONCE(tty_bridge);
	bool pushed = false;
	char buf[128];

	if (!bridge || !bridge->read)
		return;
	for (;;) {
		long n;
		size_t room = tty_buffer_request_room(&lkl_tty_port, sizeof(buf));

		if (!room)
			break;			/* flip buffer full: the bytes stay in the relay ring until the next raise */
		n = bridge->read(buf, room);
		if (n <= 0)
			break;			/* EOF is not forwarded: the console never hangs up */
		tty_insert_flip_string(&lkl_tty_port, buf, n);
		pushed = true;
	}
	if (pushed)
		tty_flip_buffer_push(&lkl_tty_port);
}

static irqreturn_t lkl_tty_interrupt(int irq, void *dev)
{
	const struct lkl_tty_bridge *bridge = READ_ONCE(tty_bridge);

	if (bridge && bridge->winsize && bridge->winsize(NULL) > 0)
		schedule_work(&lkl_tty_resize_work);	/* WINSIZE: needs task context */
	lkl_external_console_input_wake();	/* readers of a SPAWN console stdin ring sleep until the core raises this irq */
	/* The input ring is shared with SPAWNed tasks' stdin: only take bytes while /dev/console is open. */
	if (READ_ONCE(lkl_tty_port.count) > 0)
		lkl_tty_pump();
	return IRQ_HANDLED;
}

static struct tty_driver *lkl_console_device(struct console *con, int *index)
{
	*index = 0;
	return lkl_tty_driver;
}

static int __init lkl_tty_initialize(void)
{
	struct tty_driver *driver;
	struct device *dev;
	int ret;

	driver = tty_alloc_driver(1, TTY_DRIVER_REAL_RAW | TTY_DRIVER_DYNAMIC_DEV);
	if (IS_ERR(driver))
		return PTR_ERR(driver);
	driver->driver_name = "lkl_tty";
	driver->name = "ttyLKL";
	driver->type = TTY_DRIVER_TYPE_SERIAL;
	driver->subtype = SERIAL_TYPE_NORMAL;
	driver->init_termios = tty_std_termios;
	driver->init_termios.c_iflag = 0;
	driver->init_termios.c_oflag = 0;
	driver->init_termios.c_lflag = 0;
	driver->init_termios.c_cflag = B115200 | CS8 | CREAD | CLOCAL;
	tty_set_operations(driver, &lkl_tty_ops);
	tty_port_init(&lkl_tty_port);
	lkl_tty_port.ops = &lkl_tty_port_ops;
	ret = tty_register_driver(driver);
	if (ret)
		goto put_driver;
	dev = tty_port_register_device(&lkl_tty_port, driver, 0, NULL);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto unregister;
	}
	lkl_tty_irq_no = lkl_get_free_irq("inneros-tty");
	if (lkl_tty_irq_no > 0 &&
	    request_irq(lkl_tty_irq_no, lkl_tty_interrupt, 0, "inneros-tty", &lkl_tty_port)) {
		lkl_put_irq(lkl_tty_irq_no, "inneros-tty");
		lkl_tty_irq_no = 0;
	}
	lkl_tty_driver = driver;
	return 0;
unregister:
	tty_unregister_driver(driver);
put_driver:
	tty_driver_kref_put(driver);
	return ret;
}
late_initcall(lkl_tty_initialize);
#endif /* CONFIG_TTY */

static struct console lkl_console = {
	.name	= "ttyLKL",
	.write	= console_write,
	.flags	= CON_PRINTBUFFER,
	.index	= -1,
#ifdef CONFIG_TTY
	.device	= lkl_console_device,
#endif
};

static int __init lkl_console_init(void)
{
	register_console(&lkl_console);
	return 0;
}
core_initcall(lkl_console_init);

/*
 * BUG and panic reports are host diagnostics. They go straight to the host
 * print callback, independent of the guest's console log level; the kernel
 * log records themselves are unchanged.
 */
__printf(1, 2) void lkl_host_report(const char *fmt, ...)
{
	char buf[320];
	va_list ap;
	int len;

	if (!lkl_ops->print)
		return;
	va_start(ap, fmt);
	len = vscnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	lkl_ops->print(buf, len);
}

#ifdef LKL_IRQ_AUDIT
void lkl_irq_audit_dump(void (*emit)(const char *fmt, ...));
#endif

void __noreturn lkl_arch_bug(const char *file, int line, const char *func)
{
	lkl_host_report("lkl: BUG: failure at %s:%d/%s()! site %pS task %d/%d %s\n",
			file, line, func, __builtin_return_address(0),
			task_tgid_nr(current), task_pid_nr(current),
			current->comm);
#ifdef LKL_IRQ_AUDIT
	lkl_irq_audit_dump(lkl_host_report);
#endif
	printk("BUG: failure at %s:%d/%s()!\n", file, line, func);
	panic("BUG!");
}
EXPORT_SYMBOL(lkl_arch_bug);

void lkl_ext_user_panic_fault_report(void (*emit)(const char *fmt, ...));

static int lkl_panic_report(struct notifier_block *nb, unsigned long event,
			    void *msg)
{
	lkl_host_report("lkl: Kernel panic: %s task %d/%d %s\n",
			(const char *)msg, task_tgid_nr(current),
			task_pid_nr(current), current->comm);
	if (task_tgid_nr(current) == 1)
		lkl_ext_user_panic_fault_report(lkl_host_report);
	return NOTIFY_DONE;
}

static struct notifier_block lkl_panic_report_nb = {
	.notifier_call = lkl_panic_report,
	.priority = INT_MAX,
};

static int __init lkl_panic_report_init(void)
{
	atomic_notifier_chain_register(&panic_notifier_list,
				       &lkl_panic_report_nb);
	return 0;
}
early_initcall(lkl_panic_report_init);

