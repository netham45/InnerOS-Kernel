/*
 * i386 16-bit UID/GID system calls (sys_chown16 ... sys_setgroups16 of the i386 table): old_uid_t/old_gid_t must be 16 bits wide, so 0xFFFF means "leave
 * unchanged" and the group list is an array of 2-byte elements.  Build -m32, run as root.  Regression for the asm-generic posix_types default
 * (arch/lkl/include/uapi/asm/posix_types.h): with a 32-bit old_uid_t setregid16(-1,-1) set gid 65535 and the process lost root.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __i386__
#error "ia32_uid16.c is an i386 fixture (build with -m32)"
#endif

#define NR_getuid16 24
#define NR_setuid16 23
#define NR_getgid16 47
#define NR_getegid16 50
#define NR_geteuid16 49
#define NR_setreuid16 70
#define NR_setregid16 71
#define NR_getgroups16 80
#define NR_setgroups16 81
#define NR_chown16 182
#define NR_setresuid16 164
#define NR_getresuid16 165
#define NR_setresgid16 170
#define NR_getresgid16 171
#define NR_setfsuid16 138
#define NR_setfsgid16 139

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static long sc(long nr, long a, long b, long c)
{
	return syscall(nr, a, b, c);
}

int main(void)
{
	uint16_t groups[4] = { 7, 42, 43, 0xfffe }, back[4];	/* ascending: the kernel keeps the list sorted (groups_sort) */
	uint16_t r, e, s;
	char path[] = "/tmp/ia32-uid16-XXXXXX";
	struct stat st;
	int fd;
	long ret;

	if (geteuid() != 0) {
		printf("FAIL: must run as root\n");
		return 2;
	}
	/* "-1" in every id slot is a no-op: nothing changes, nothing fails. */
	CHECK(sc(NR_setreuid16, 0xffff, 0xffff, 0) == 0, "setreuid16(-1,-1) errno %d", errno);
	CHECK(sc(NR_setregid16, 0xffff, 0xffff, 0) == 0, "setregid16(-1,-1) errno %d", errno);
	CHECK(sc(NR_setresuid16, 0xffff, 0xffff, 0xffff) == 0, "setresuid16(-1,-1,-1) errno %d", errno);
	CHECK(sc(NR_setresgid16, 0xffff, 0xffff, 0xffff) == 0, "setresgid16(-1,-1,-1) errno %d", errno);
	CHECK(sc(NR_getuid16, 0, 0, 0) == 0, "uid after the no-ops is %ld, expected 0", sc(NR_getuid16, 0, 0, 0));
	CHECK(sc(NR_geteuid16, 0, 0, 0) == 0, "euid after the no-ops is %ld, expected 0", sc(NR_geteuid16, 0, 0, 0));
	CHECK(sc(NR_getgid16, 0, 0, 0) == 0, "gid after the no-ops is %ld, expected 0", sc(NR_getgid16, 0, 0, 0));
	CHECK(sc(NR_getegid16, 0, 0, 0) == 0, "egid after the no-ops is %ld, expected 0", sc(NR_getegid16, 0, 0, 0));
	/* a real change, read back through the 16-bit getters */
	CHECK(sc(NR_setresgid16, 1000, 1001, 1002) == 0, "setresgid16(1000,1001,1002) errno %d", errno);
	r = e = s = 0xabcd;
	CHECK(sc(NR_getresgid16, (long)&r, (long)&e, (long)&s) == 0, "getresgid16 errno %d", errno);
	CHECK(r == 1000 && e == 1001 && s == 1002, "getresgid16 returned %u %u %u", r, e, s);
	CHECK(sc(NR_setresgid16, 0, 0, 0) == 0, "setresgid16 back to 0");
	/* the group list is an array of 16-bit elements: 4-byte stride would read garbage / fault */
	CHECK(sc(NR_setgroups16, 4, (long)groups, 0) == 0, "setgroups16 errno %d", errno);
	memset(back, 0xee, sizeof(back));
	ret = sc(NR_getgroups16, 4, (long)back, 0);
	CHECK(ret == 4, "getgroups16 returned %ld errno %d", ret, errno);
	CHECK(memcmp(back, groups, sizeof(groups)) == 0, "group list round trip: %u %u %u %u", back[0], back[1], back[2], back[3]);
	/* chown16 with -1,-1 keeps owner and group */
	fd = mkstemp(path);
	CHECK(fd >= 0, "mkstemp");
	if (fd >= 0) {
		CHECK(fchown(fd, 1234, 4321) == 0, "fchown errno %d", errno);
		CHECK(sc(NR_chown16, (long)path, 0xffff, 0xffff) == 0, "chown16(-1,-1) errno %d", errno);
		CHECK(stat(path, &st) == 0 && st.st_uid == 1234 && st.st_gid == 4321, "owner after chown16(-1,-1): %u:%u", st.st_uid, st.st_gid);
		CHECK(sc(NR_chown16, (long)path, 0xffff, 77) == 0, "chown16(-1,77) errno %d", errno);
		CHECK(stat(path, &st) == 0 && st.st_uid == 1234 && st.st_gid == 77, "owner after chown16(-1,77): %u:%u", st.st_uid, st.st_gid);
		close(fd);
		unlink(path);
	}
	/* setfsuid16 reports the previous fsuid as a 16-bit value */
	CHECK(sc(NR_setfsuid16, 0xffff, 0, 0) == 0, "setfsuid16(-1) returned %ld", sc(NR_setfsuid16, 0xffff, 0, 0));
	/* finally drop to a real uid with the 16-bit call, both ids are really set */
	CHECK(sc(NR_setreuid16, 1000, 1000, 0) == 0, "setreuid16(1000,1000) errno %d", errno);
	CHECK(sc(NR_getuid16, 0, 0, 0) == 1000, "uid is %ld, expected 1000", sc(NR_getuid16, 0, 0, 0));
	puts(failures ? "ia32_uid16 FAILED" : "ia32_uid16 ok");
	return failures != 0;
}
