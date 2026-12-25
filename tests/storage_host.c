/* kernel/arch/lkl/kernel/storage.c with the kernel around it replaced by threads: every filesystem gets its sync, freeze and thaw in the right order, and one whose
 * disk hangs holds up neither the others nor a thaw. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

typedef uint32_t u32;
typedef int32_t s32;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* ---- the kernel's names ---- */
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_SEQ_CST)
#define smp_load_acquire(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define smp_store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define atomic_t atomic_int
#define atomic_read(p) atomic_load(p)
#define atomic_read_acquire(p) atomic_load(p)
static int atomic_inc_return(atomic_int *v) { return atomic_fetch_add(v, 1) + 1; }
#define jiffies ((unsigned long)now_ms())
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
#define SB_BORN 1
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD(n) struct list_head n = { &(n), &(n) }
#define list_entry(p, t, m) container_of(p, t, m)
#define list_for_each_entry(p, h, m) for (p = list_entry((h)->next, __typeof__(*p), m); &p->m != (h); p = list_entry(p->m.next, __typeof__(*p), m))
#define list_for_each_entry_safe(p, n, h, m) for (p = list_entry((h)->next, __typeof__(*p), m), n = list_entry(p->m.next, __typeof__(*p), m); &p->m != (h); \
	p = n, n = list_entry(n->m.next, __typeof__(*n), m))
static void list_add(struct list_head *e, struct list_head *h) { e->next = h->next; e->prev = h; h->next->prev = e; h->next = e; }
static void list_del(struct list_head *e) { e->next->prev = e->prev; e->prev->next = e->next; }
#define GFP_NOFS 0
#define kzalloc(n, f) calloc(1, (n))
#define kfree free
#define HZ 1000
#define FS_REQUIRES_DEV 1
#define FS_HAS_SUBTYPE 4
#define FREEZE_HOLDER_KERNEL 1
static void nap(void) { struct timespec t = { 0, 500000 }; nanosleep(&t, NULL); }
static long now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000 + t.tv_nsec; }
static long now_ms(void) { return now_ns() / 1000000; }
#define DECLARE_WAIT_QUEUE_HEAD(n) __attribute__((unused)) int n
#define wait_event_timeout(q, c, t) do { const long end_ = now_ms() + (t); while (!(c) && now_ms() < end_) nap(); } while (0)
#define wake_up_all(q) ((void)(q))

struct work_struct { void (*fn)(struct work_struct *); atomic_int pending; pthread_mutex_t *run; };
#define INIT_WORK(w, f) ((w)->fn = (f))
#define DECLARE_WORK(n, f) struct work_struct n = { .fn = f, .run = &(pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER }
#define system_unbound_wq 0
static void *work_main(void *p)
{
	struct work_struct *w = p;
	pthread_mutex_t *run = w->run;		/* one item runs once at a time; a queued one may free itself */

	if (run) pthread_mutex_lock(run);
	atomic_store(&w->pending, 0);
	w->fn(w);
	if (run) pthread_mutex_unlock(run);
	return NULL;
}
static void queue_work(int wq, struct work_struct *w)
{
	pthread_t t;

	(void)wq;
	if (atomic_exchange(&w->pending, 1)) return;
	CHECK(!pthread_create(&t, NULL, work_main, w));
	pthread_detach(t);
}

/* ---- filesystems ---- */
struct block_device { int unused; };
struct file_system_type { int fs_flags; };
struct super_block {
	struct file_system_type *s_type;
	struct block_device *s_bdev;
	atomic_int s_active;
	int s_umount;
	unsigned long s_flags;
	bool ro;
	atomic_int frozen, syncs, flushes, sync_err;
	atomic_bool hang;
};
static bool sb_rdonly(const struct super_block *sb) { return sb->ro; }
static void down_read(int *l) { (void)l; }
static void up_read(int *l) { (void)l; }
static int atomic_inc_not_zero(atomic_int *v) { atomic_fetch_add(v, 1); return 1; }
static void deactivate_super(struct super_block *sb) { CHECK(atomic_fetch_sub(&sb->s_active, 1) > 1); }
static struct super_block root, img;		/* img is in a file on root: it cannot write while root is frozen */
static void write_out(struct super_block *sb) { while (atomic_load(&sb->hang) || (sb == &img && atomic_load(&root.frozen))) nap(); }
static int sync_filesystem(struct super_block *sb)
{
	write_out(sb);
	atomic_fetch_add(&sb->syncs, 1);
	return atomic_load(&sb->sync_err);
}
static int freeze_super(struct super_block *sb, int who)
{
	(void)who;
	write_out(sb);
	if (atomic_load(&sb->sync_err)) return atomic_load(&sb->sync_err);
	CHECK(atomic_exchange(&sb->frozen, 1) == 0);
	return 0;
}
static int thaw_super(struct super_block *sb, int who)
{
	(void)who;
	write_out(sb);
	CHECK(atomic_exchange(&sb->frozen, 0) == 1);
	return 0;
}
static struct file_system_type disk_fs = { FS_REQUIRES_DEV }, fuse_fs = { FS_REQUIRES_DEV | FS_HAS_SUBTYPE }, net_fs = { 0 };
static struct block_device vda, sda, loop0;
static struct super_block root = { .s_type = &disk_fs, .s_bdev = &vda, .s_active = 1, .s_flags = SB_BORN },
	usb = { .s_type = &disk_fs, .s_bdev = &sda, .s_active = 1, .s_flags = SB_BORN },
	img = { .s_type = &disk_fs, .s_bdev = &loop0, .s_active = 1, .s_flags = SB_BORN },
	fuse = { .s_type = &fuse_fs, .s_active = 1, .s_flags = SB_BORN }, net = { .s_type = &net_fs, .s_active = 1, .s_flags = SB_BORN },
	rom = { .s_type = &disk_fs, .s_active = 1, .s_flags = SB_BORN, .ro = true };
static struct super_block *mounted[] = { &root, &usb, &img, &fuse, &net, &rom };
struct super_block *loop_backing_sb(struct block_device *b) { return b == &loop0 ? &root : NULL; }
static int blkdev_issue_flush(struct block_device *b)
{
	for (unsigned i = 0; i < 6; i++) if (mounted[i]->s_bdev == b) { CHECK(atomic_load(&mounted[i]->frozen)); atomic_fetch_add(&mounted[i]->flushes, 1); }
	return 0;
}
void __iterate_supers(void (*f)(struct super_block *)) { for (unsigned i = 0; i < 6; i++) f(mounted[i]); }
static atomic_bool net_hang;
static atomic_int all_syncs;
static void ksys_sync(void) { while (atomic_load(&net_hang)) nap(); atomic_fetch_add(&all_syncs, 1); }

struct task_struct { int unused; };
static struct task_struct launcher;
static long lkl_cpu_get(void) { return 0; }
static void lkl_cpu_put(void) { }
static struct task_struct *lkl_external_syscall_task(bool b, int *err) { (void)b; (void)err; return &launcher; }
static void switch_to_host_task(struct task_struct *t) { (void)t; }

#include "storage_body.inc"

static u32 ask(int freeze) { const u32 t = lkl_storage_want(freeze); CHECK(lkl_storage_kick() == 0); return t; }
static int answer_within(u32 ticket, int ms)
{
	const long end = now_ms() + ms;
	int r;

	while ((r = lkl_storage_answer(ticket)) > 0 && now_ms() < end) nap();
	return r;
}
#define SOON(c) do { const long end_ = now_ms() + 7000; while (!(c)) { CHECK(now_ms() < end_); nap(); } } while (0)
static int refs(void) { int n = 0; for (unsigned i = 0; i < 6; i++) n += atomic_load(&mounted[i]->s_active) - 1; return n; }

int main(void)
{
	u32 t;

	/* a sync leaves nothing behind */
	CHECK(answer_within(ask(0), 5000) == 0);
	CHECK(root.syncs && usb.syncs && img.syncs && !root.frozen && !refs() && all_syncs == 1);
	/* a freeze: the file on a disk before the disk; not FUSE, network, read-only.  Again: nothing changes.  A sync thaws. */
	CHECK(answer_within(ask(1), 5000) == 0);
	CHECK(root.frozen && usb.frozen && img.frozen && root.flushes == 1 && !fuse.frozen && !net.frozen && !rom.frozen);
	CHECK(answer_within(ask(1), 5000) == 0 && root.frozen && root.flushes == 1);
	CHECK(answer_within(ask(0), 5000) == 0);
	CHECK(!root.frozen && !usb.frozen && !img.frozen && !refs());

	/* to the background and the warning right after it: whatever the sync has done by then, the answer means frozen */
	for (int i = 0; i < 400; i++) {
		const long until = now_ns() + i * 2500;

		ask(0);
		while (now_ns() < until) ;
		CHECK(answer_within(ask(1), 5000) == 0 && root.frozen && usb.frozen && img.frozen);
	}
	CHECK(answer_within(ask(0), 5000) == 0 && !refs());

	/* back and warned again, at any moment of the first freeze */
	for (int i = 0; i < 400; i++) {
		const long until = now_ns() + i * 5000;

		ask(1);
		while (now_ns() < until) ;
		ask(0);
		if (i & 1) nap();
		CHECK(answer_within(ask(1), 5000) == 0 && root.frozen && usb.frozen && img.frozen);
	}
	CHECK(answer_within(ask(0), 5000) == 0 && !refs());

	/* a file on a disk takes long: that disk is synced meanwhile, but not frozen under it; the other disk does not wait */
	img.hang = true;
	const int syncs = root.syncs;
	t = ask(1);
	SOON(usb.frozen && root.syncs > syncs);
	CHECK(answer_within(t, 100) == 1 && !root.frozen);
	img.hang = false;
	CHECK(answer_within(t, 5000) == 0 && img.frozen && root.frozen);
	CHECK(answer_within(ask(0), 5000) == 0 && !refs());

	/* a disk that hangs: the others are frozen; the request has no answer; coming back thaws the others at once and that one when it wakes up */
	usb.hang = true;
	t = ask(1);
	SOON(root.frozen && img.frozen);
	CHECK(answer_within(t, 200) == 1);
	t = ask(0);
	SOON(!root.frozen && !img.frozen);
	CHECK(answer_within(t, 200) == 1);
	t = ask(1);					/* a second warning while it still hangs */
	SOON(root.frozen);
	t = ask(0);
	SOON(!root.frozen);
	usb.hang = false;
	CHECK(answer_within(t, 5000) == 0);
	CHECK(!usb.frozen && !root.frozen && !refs());

	/* a disk that was pulled out: an error, and the others stay frozen */
	usb.sync_err = -5;
	CHECK(answer_within(ask(1), 5000) == -5);
	CHECK(root.frozen && img.frozen && !usb.frozen);
	CHECK(answer_within(ask(1), 5000) == -5);
	usb.sync_err = 0;
	CHECK(answer_within(ask(0), 5000) == 0 && !root.frozen && !refs());

	/* a network server that never answers costs two seconds, not the disks */
	net_hang = true;
	CHECK(answer_within(ask(1), 4000) == 0 && root.frozen && usb.frozen);
	CHECK(answer_within(ask(0), 4000) == 0 && !root.frozen);
	net_hang = false;

	/* requests in any order and pace end in the state of the last one */
	for (int i = 0; i < 300; i++) {
		usb.hang = i % 7 == 3;
		t = ask(i & 1);
		if (i % 3 == 0) nap();
	}
	usb.hang = false;
	CHECK(answer_within(t, 8000) == 0 && root.frozen && usb.frozen && img.frozen);
	CHECK(answer_within(ask(0), 8000) == 0 && !root.frozen && !usb.frozen && !img.frozen && !refs());
	puts("storage_host: PASS");
	return 0;
}
