/*
 * modify_ldt(READ_LDT) into memory that is not mapped must fail with EFAULT at once.  Regression for lkl_ldt_read() holding mmap_lock for read across the
 * copy_to_user(): the fault path of an UNMAPPED destination ends in expand_stack(), which drops one read hold and takes mmap_lock for write, i.e. waits for
 * the reader that is itself (the task hung in D state, every reader of its mm queued behind it).  Build -m32 and -m64.  The hung task sleeps killable: the default-action SIGALRM after 20 s ends it (shell status 142) and fails the run.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <asm/ldt.h>

/* The x86-64 syscall returns an int-sized value, zero-extended (arch/x86 does the same); i386 returns the usual signed value. */
static int ml(int func, void *ptr, unsigned long count)
{
	long r = syscall(SYS_modify_ldt, func, ptr, count);

	return r == -1 ? -errno : (int)r;	/* i386: libc turned -errno into -1/errno; x86-64: -errno arrives zero-extended, (int) restores it */
}

int main(void)
{
	struct user_desc entry;
	static int segment[4];
	unsigned char *page;
	unsigned char good[64];
	int failures = 0, r;

	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(20);
	memset(&entry, 0, sizeof(entry));
	entry.base_addr = (unsigned long)segment;
	entry.limit = sizeof(segment);
	entry.seg_32bit = 1;
	if (ml(1, &entry, sizeof(entry)) != 0) {
		printf("FAIL: modify_ldt(write) errno %d\n", errno);
		return 1;
	}
	r = ml(0, good, sizeof(good));
	if (r != (int)sizeof(good)) {
		printf("FAIL: read_ldt into a good buffer returned %d\n", r);
		failures++;
	}
	page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED)
		return 1;
	r = ml(0, page, 8);
	if (r != -EFAULT) {
		printf("FAIL: read_ldt into a PROT_NONE page returned %d, expected %d\n", r, -EFAULT);
		failures++;
	}
	munmap(page, 4096);
	r = ml(0, page, 8);
	if (r != -EFAULT) {
		printf("FAIL: read_ldt into an unmapped page returned %d, expected %d\n", r, -EFAULT);
		failures++;
	}
	r = ml(0, (void *)((unsigned long)sbrk(0) + 0xfff), 8);
	if (r != -EFAULT) {
		printf("FAIL: read_ldt just above the break returned %d, expected %d\n", r, -EFAULT);
		failures++;
	}
	puts(failures ? "ldt_read_efault FAILED" : "ldt_read_efault ok");
	return failures != 0;
}
