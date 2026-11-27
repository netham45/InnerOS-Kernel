/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#define _LARGEFILE64_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifdef __i386__
#include <asm/ipcbuf.h>
#include <asm/msgbuf.h>
#include <asm/sembuf.h>
#include <asm/shmbuf.h>
#endif

#define MARK UINT32_C(0x61b2c3d4)
#define GUARDED(type) struct { uint32_t before; type data; uint32_t after; }
#define INIT(g) do { memset(&(g), 0xa5, sizeof(g)); (g).before = (g).after = MARK; } while (0)
#define GUARD(g) CHECK((g).before == MARK && (g).after == MARK, "buffer bounds")
#define CHECK(ok, what) do { checks++; if (!(ok)) { \
	fprintf(stderr, "FAIL %s:%d %s errno=%d (%s)\n", __func__, __LINE__, \
		(what), errno, strerror(errno)); failed++; } } while (0)
static unsigned checks, failed;
static volatile sig_atomic_t caught;

#ifdef __i386__
struct wire_stat64 {
	uint64_t dev;
	uint8_t pad0[4];
	uint32_t old_ino, mode, nlink, uid, gid;
	uint64_t rdev;
	uint8_t pad3[4];
	int64_t size;
	uint32_t blksize;
	int64_t blocks;
	uint32_t atime_sec, atime_nsec, mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
	uint64_t ino;
} __attribute__((packed));
struct wire_statfs64 {
	uint32_t type, bsize;
	uint64_t blocks, bfree, bavail, files, ffree;
	int32_t fsid[2];
	uint32_t namelen, frsize, flags, spare[4];
} __attribute__((packed, aligned(4)));
struct wire_time32 { int32_t sec, subsec; };
struct wire_time64 { int64_t sec, subsec; };
struct wire_rusage32 { struct wire_time32 user, system; int32_t counters[14]; };
struct wire_sigaction32 { uint32_t handler, flags, restorer, mask[2]; };
_Static_assert(sizeof(struct wire_stat64) == 96, "i386 stat64 size");
_Static_assert(offsetof(struct wire_stat64, size) == 44, "i386 stat64 size offset");
_Static_assert(offsetof(struct wire_stat64, blocks) == 56, "i386 stat64 blocks offset");
_Static_assert(offsetof(struct wire_stat64, ino) == 88, "i386 stat64 inode offset");
_Static_assert(sizeof(struct wire_statfs64) == 84, "i386 statfs64 size");
_Static_assert(sizeof(struct statfs64) == 84, "glibc i386 statfs64 size");
_Static_assert(sizeof(struct wire_rusage32) == 72, "i386 rusage size");
_Static_assert(sizeof(struct wire_sigaction32) == 20, "i386 rt_sigaction size");
_Static_assert(sizeof(struct ipc64_perm) == 36, "i386 IPC permission size");
_Static_assert(sizeof(struct semid64_ds) == 64, "i386 semaphore size");
_Static_assert(sizeof(struct msqid64_ds) == 88, "i386 message queue size");
_Static_assert(sizeof(struct shmid64_ds) == 84, "i386 shared memory size");
_Static_assert(sizeof(struct flock64) == 24, "i386 flock64 size");
_Static_assert(offsetof(struct flock64, l_start) == 4, "i386 flock64 start offset");
_Static_assert(sizeof(struct sysinfo) == 64, "i386 sysinfo size");
_Static_assert(sizeof(struct msghdr) == 28, "i386 msghdr size");
_Static_assert(sizeof(struct cmsghdr) == 12, "i386 cmsghdr size");
_Static_assert(sizeof(struct iovec) == 8, "i386 iovec size");
#endif
_Static_assert(sizeof(struct epoll_event) == 12, "x86 epoll event stride");

static void filesystem(int fd, int dirfd, const char *path)
{
	GUARDED(struct stat64) libc_stat;
	GUARDED(struct statvfs64) sv;
	GUARDED(struct statfs64) sf;
	const int64_t size = (INT64_C(1) << 32) + 17;
	CHECK(ftruncate64(fd, size) == 0, "sparse file above 4GiB");
	INIT(libc_stat);
	CHECK(fstat64(fd, &libc_stat.data) == 0, "glibc fstat64");
	CHECK(libc_stat.data.st_size == size, "glibc 64-bit file length");
	GUARD(libc_stat);
	INIT(sv);
	CHECK(statvfs64(".", &sv.data) == 0, "glibc statvfs64 current directory");
	CHECK(sv.data.f_bsize && sv.data.f_frsize && sv.data.f_blocks, "statvfs64 fields");
	GUARD(sv);
	INIT(sv);
	CHECK(fstatvfs64(fd, &sv.data) == 0, "glibc fstatvfs64");
	CHECK(sv.data.f_bsize && sv.data.f_blocks, "fstatvfs64 fields");
	GUARD(sv);
	INIT(sf);
	CHECK(statfs64(".", &sf.data) == 0, "glibc statfs64");
	GUARD(sf);
	INIT(sf);
	CHECK(fstatfs64(fd, &sf.data) == 0, "glibc fstatfs64");
	GUARD(sf);
#ifdef __i386__
	GUARDED(struct wire_stat64) st;
	GUARDED(struct wire_statfs64) fs;
	INIT(st);
	CHECK(syscall(SYS_stat64, path, &st.data) == 0, "raw stat64");
	CHECK(st.data.size == size && st.data.ino == libc_stat.data.st_ino, "raw stat64 offsets");
	GUARD(st);
	INIT(st);
	CHECK(syscall(SYS_lstat64, path, &st.data) == 0, "raw lstat64");
	CHECK(st.data.size == size, "raw lstat64 file size");
	GUARD(st);
	INIT(st);
	CHECK(syscall(SYS_fstat64, fd, &st.data) == 0, "raw fstat64");
	CHECK(st.data.size == size, "raw fstat64 file size");
	GUARD(st);
	INIT(st);
	CHECK(syscall(SYS_fstatat64, dirfd, "file", &st.data, 0) == 0, "raw fstatat64");
	CHECK(st.data.size == size, "raw fstatat64 file size");
	GUARD(st);
	INIT(fs);
	CHECK(syscall(SYS_statfs64, ".", sizeof(fs.data), &fs.data) == 0, "raw statfs64 size84");
	CHECK(fs.data.bsize && fs.data.blocks && fs.data.namelen, "raw statfs64 offsets");
	GUARD(fs);
	INIT(fs);
	CHECK(syscall(SYS_fstatfs64, fd, sizeof(fs.data), &fs.data) == 0, "raw fstatfs64 size84");
	CHECK(fs.data.bsize && fs.data.blocks, "raw fstatfs64 offsets");
	GUARD(fs);
	errno = 0;
	CHECK(syscall(SYS_statfs64, ".", 88, &fs.data) == -1 && errno == EINVAL,
		"statfs64 rejects LP64 tail padding");
	GUARD(fs);
	errno = 0;
	CHECK(syscall(SYS_fstatfs64, fd, 88, &fs.data) == -1 && errno == EINVAL,
		"fstatfs64 rejects LP64 tail padding");
	GUARD(fs);
#else
	(void)dirfd;
	(void)path;
#endif
}

static void locking(int fd)
{
	struct flock64 lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET,
		.l_start = (INT64_C(1) << 32) + 1, .l_len = 7 };
	int status;
	pid_t child, parent = getpid();
#ifdef __i386__
	CHECK(syscall(SYS_fcntl64, fd, F_SETLK64, &lock) == 0, "raw flock64 offset4");
#else
	CHECK(fcntl64(fd, F_SETLK64, &lock) == 0, "native flock64");
#endif
	child = fork();
	CHECK(child >= 0, "fork lock observer");
	if (!child) {
		struct flock64 got = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
#ifdef __i386__
		int e = syscall(SYS_fcntl64, fd, F_GETLK64, &got);
#else
		int e = fcntl64(fd, F_GETLK64, &got);
#endif
		_exit(e || got.l_type != F_WRLCK || got.l_pid != parent ||
			got.l_start != lock.l_start || got.l_len != lock.l_len);
	}
	if (child > 0)
		CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
			!WEXITSTATUS(status), "flock64 high-offset output fields");
	lock.l_type = F_UNLCK;
	CHECK(fcntl64(fd, F_SETLK64, &lock) == 0, "unlock own fixture file");
}

static void directory(int fd)
{
	unsigned char buffer[4096];
	long n;
	int found = 0;
	CHECK(lseek(fd, 0, SEEK_SET) == 0, "rewind directory");
	n = syscall(SYS_getdents64, fd, buffer, sizeof(buffer));
	CHECK(n > 0, "getdents64");
	for (long off = 0; off < n;) {
		uint16_t len;
		if (off + 19 > n) { CHECK(0, "getdents64 header bounds"); break; }
		memcpy(&len, buffer + off + 16, sizeof(len));
		if (len < 20 || off + len > n) { CHECK(0, "getdents64 record stride"); break; }
		if (!memchr(buffer + off + 19, 0, len - 19)) {
			CHECK(0, "getdents64 name bounds"); break;
		}
		if (!strcmp((char *)buffer + off + 19, "file")) found = 1;
		off += len;
	}
	CHECK(found, "getdents64 name offset19");
	CHECK(lseek(fd, 0, SEEK_SET) == 0, "rewind legacy directory");
	n = syscall(SYS_getdents, fd, buffer, sizeof(buffer));
	CHECK(n > 0, "getdents");
	found = 0;
	for (long off = 0; off < n;) {
		uint16_t len;
		const size_t name = 2 * sizeof(unsigned long) + sizeof(len);
		if (off + (long)name > n) { CHECK(0, "getdents header bounds"); break; }
		memcpy(&len, buffer + off + 2 * sizeof(unsigned long), sizeof(len));
		if (len <= name || off + len > n) { CHECK(0, "getdents record stride"); break; }
		if (!memchr(buffer + off + name, 0, len - name)) {
			CHECK(0, "getdents name bounds"); break;
		}
		if (!strcmp((char *)buffer + off + name, "file")) found = 1;
		off += len;
	}
	CHECK(found, "getdents architecture word stride");
}

static void accounting_and_time(void)
{
	GUARDED(struct sysinfo) si;
	GUARDED(struct rusage) ru;
	struct timespec ts;
	struct sigevent event = { .sigev_notify = SIGEV_NONE };
	struct itimerspec it = {0};
	timer_t timer;
	INIT(si);
	CHECK(sysinfo(&si.data) == 0, "sysinfo");
	CHECK(si.data.totalram && si.data.mem_unit && si.data.procs, "sysinfo offsets");
	GUARD(si);
	INIT(ru);
	CHECK(getrusage(RUSAGE_SELF, &ru.data) == 0, "glibc getrusage");
	CHECK(ru.data.ru_utime.tv_usec >= 0 && ru.data.ru_utime.tv_usec < 1000000,
		"rusage timeval offsets");
	GUARD(ru);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_nsec >= 0 &&
		ts.tv_nsec < 1000000000, "glibc timespec");
	int e = timer_create(CLOCK_MONOTONIC, &event, &timer);
	CHECK(e == 0, "timer_create sigevent");
	if (!e) {
		CHECK(timer_settime(timer, 0, &it, NULL) == 0, "timer_settime itimerspec");
		CHECK(timer_gettime(timer, &it) == 0 && !it.it_value.tv_sec, "timer_gettime itimerspec");
		CHECK(timer_delete(timer) == 0, "timer_delete");
	}
#ifdef __i386__
	GUARDED(struct wire_rusage32) raw_ru;
	GUARDED(struct wire_time32) t32;
	GUARDED(struct wire_time64) t64;
	INIT(raw_ru);
	CHECK(syscall(SYS_getrusage, RUSAGE_SELF, &raw_ru.data) == 0, "raw rusage32");
	CHECK(raw_ru.data.user.subsec >= 0 && raw_ru.data.user.subsec < 1000000,
		"raw rusage32 offsets");
	GUARD(raw_ru);
	INIT(t32);
	CHECK(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t32.data) == 0,
		"raw clock_gettime time32");
	CHECK(t32.data.subsec >= 0 && t32.data.subsec < 1000000000, "raw timespec32 offsets");
	GUARD(t32);
	INIT(t32);
	CHECK(syscall(SYS_gettimeofday, &t32.data, NULL) == 0, "raw timeval32");
	CHECK(t32.data.sec > 0 && t32.data.subsec >= 0 && t32.data.subsec < 1000000,
		"raw timeval32 offsets");
	GUARD(t32);
	INIT(t64);
	CHECK(syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &t64.data) == 0,
		"raw clock_gettime64");
	CHECK(t64.data.subsec >= 0 && t64.data.subsec < 1000000000, "raw timespec64 offsets");
	GUARD(t64);
#endif
}

static void handler(int sig)
{
	caught = sig;
}

static void signal_layout(void)
{
#ifdef __i386__
	GUARDED(struct wire_sigaction32) old;
	struct wire_sigaction32 act = { .handler = (uintptr_t)handler };
	INIT(old);
	CHECK(syscall(SYS_rt_sigaction, SIGUSR1, &act, &old.data, 8) == 0,
		"raw rt_sigaction32 size20");
	GUARD(old);
	CHECK(raise(SIGUSR1) == 0 && caught == SIGUSR1, "raw sigaction handler delivery");
	CHECK(syscall(SYS_rt_sigaction, SIGUSR1, &old.data, NULL, 8) == 0,
		"restore raw rt_sigaction32");
#else
	struct sigaction act = { .sa_handler = handler }, old;
	CHECK(sigaction(SIGUSR1, &act, &old) == 0, "native sigaction");
	CHECK(raise(SIGUSR1) == 0 && caught == SIGUSR1, "native handler delivery");
	CHECK(sigaction(SIGUSR1, &old, NULL) == 0, "restore native sigaction");
#endif
}

static void epoll_layout(void)
{
	int ep = epoll_create1(EPOLL_CLOEXEC), ev = eventfd(0, EFD_CLOEXEC);
	struct epoll_event in = { .events = EPOLLIN, .data.u64 = UINT64_C(0x123456789abcdef0) };
	struct epoll_event out[2] = {0};
	uint64_t value = 1;
	CHECK(ep >= 0 && ev >= 0, "epoll and eventfd setup");
	if (ep >= 0 && ev >= 0) {
		CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ev, &in) == 0, "epoll_event input stride12");
		CHECK(write(ev, &value, sizeof(value)) == sizeof(value), "eventfd write");
		CHECK(epoll_wait(ep, out, 2, 1000) == 1, "epoll_event output stride12");
		CHECK(out[0].data.u64 == in.data.u64 && out[0].events == EPOLLIN,
			"epoll_event unaligned64 data");
	}
	if (ep >= 0) close(ep);
	if (ev >= 0) close(ev);
}

static void socket_layout(void)
{
	int fd[2] = {-1, -1};
	char c = 0;
#ifdef __i386__
	uint32_t args[6] = { AF_UNIX, SOCK_STREAM, 0, (uintptr_t)fd };
	CHECK(syscall(SYS_socketcall, 8, args) == 0, "socketcall32 argument vector");
	if (fd[0] >= 0 && fd[1] >= 0) {
		char out = 'q';
		args[0] = fd[0]; args[1] = (uintptr_t)&out; args[2] = 1; args[3] = 0;
		CHECK(syscall(SYS_socketcall, 9, args) == 1, "socketcall send");
		args[0] = fd[1]; args[1] = (uintptr_t)&c;
		args[3] = MSG_DONTWAIT;
		CHECK(syscall(SYS_socketcall, 10, args) == 1 && c == 'q', "socketcall recv");
	}
#else
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0, "native socketpair");
	if (fd[0] >= 0 && fd[1] >= 0) {
		CHECK(send(fd[0], "q", 1, 0) == 1, "native send");
		CHECK(recv(fd[1], &c, 1, MSG_DONTWAIT) == 1 && c == 'q', "native recv");
	}
#endif
	if (fd[0] >= 0) close(fd[0]);
	if (fd[1] >= 0) close(fd[1]);
}

union test_semun { int val; struct semid_ds *buf; unsigned short *array; };

static void messages(void)
{
	int fd[2], sent = open("/dev/null", O_RDONLY | O_CLOEXEC), received = -1;
	char out = 'm', in = 0;
	struct iovec siov = { .iov_base = &out, .iov_len = 1 };
	struct iovec riov = { .iov_base = &in, .iov_len = 1 };
	union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } sc = {0}, rc = {0};
	struct msghdr sm = { .msg_iov = &siov, .msg_iovlen = 1,
		.msg_control = sc.data, .msg_controllen = sizeof(sc) };
	struct msghdr rm = { .msg_iov = &riov, .msg_iovlen = 1,
		.msg_control = rc.data, .msg_controllen = sizeof(rc) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&sm);
	int e = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fd);
	CHECK(e == 0 && sent >= 0, "message packing setup");
	if (e || sent < 0) {
		if (!e) { close(fd[0]); close(fd[1]); }
		if (sent >= 0) close(sent);
		return;
	}
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &sent, sizeof(sent));
#ifdef __i386__
	uint32_t args[3] = { fd[0], (uintptr_t)&sm, 0 };
	CHECK(syscall(SYS_socketcall, 16, args) == 1, "socketcall sendmsg iovec/cmsg32");
	args[0] = fd[1]; args[1] = (uintptr_t)&rm;
	args[2] = MSG_CMSG_CLOEXEC | MSG_DONTWAIT;
	CHECK(syscall(SYS_socketcall, 17, args) == 1, "socketcall recvmsg iovec/cmsg32");
#else
	CHECK(sendmsg(fd[0], &sm, 0) == 1, "native sendmsg");
	CHECK(recvmsg(fd[1], &rm, MSG_CMSG_CLOEXEC | MSG_DONTWAIT) == 1, "native recvmsg");
#endif
	c = CMSG_FIRSTHDR(&rm);
	CHECK(in == 'm' && !(rm.msg_flags & MSG_CTRUNC) && c &&
		c->cmsg_len == CMSG_LEN(sizeof(int)) && c->cmsg_level == SOL_SOCKET &&
		c->cmsg_type == SCM_RIGHTS, "msghdr/iovec/cmsghdr field offsets");
	if (c && c->cmsg_len == CMSG_LEN(sizeof(int)) &&
		c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
		memcpy(&received, CMSG_DATA(c), sizeof(received));
		CHECK(received >= 0 && (fcntl(received, F_GETFD) & FD_CLOEXEC),
			"SCM_RIGHTS descriptor32 and flags");
	}
	if (received >= 0) close(received);
	close(sent);
	close(fd[0]);
	close(fd[1]);
}

static void ipc_layout(void)
{
	int sem = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
	int msg = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	int shm = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
	GUARDED(struct semid_ds) s;
	GUARDED(struct msqid_ds) m;
	GUARDED(struct shmid_ds) h;
	CHECK(sem >= 0 && msg >= 0 && shm >= 0, "private IPC objects");
	if (sem >= 0) {
		INIT(s);
		union test_semun arg = { .buf = &s.data };
		CHECK(semctl(sem, 0, IPC_STAT, arg) == 0 && s.data.sem_nsems == 1,
			"glibc semctl IPC_STAT");
		GUARD(s);
	}
	if (msg >= 0) {
		INIT(m);
		CHECK(msgctl(msg, IPC_STAT, &m.data) == 0 && m.data.msg_qnum == 0,
			"glibc msgctl IPC_STAT");
		GUARD(m);
	}
	if (shm >= 0) {
		void *p = shmat(shm, NULL, 0);
		CHECK(p != (void *)-1, "glibc shmat");
		INIT(h);
		CHECK(shmctl(shm, IPC_STAT, &h.data) == 0 && h.data.shm_segsz == 4096 &&
			h.data.shm_nattch == 1, "glibc shmctl IPC_STAT");
		GUARD(h);
		if (p != (void *)-1) CHECK(shmdt(p) == 0, "glibc shmdt");
	}
#ifdef __i386__
	GUARDED(struct semid64_ds) rs;
	GUARDED(struct msqid64_ds) rm;
	GUARDED(struct shmid64_ds) rh;
	if (sem >= 0) {
		INIT(rs);
		CHECK(syscall(SYS_semctl, sem, 0, IPC_STAT, &rs.data) == 0 &&
			rs.data.sem_nsems == 1, "raw semctl compat64 layout");
		GUARD(rs);
		uint32_t arg = (uintptr_t)&rs.data;
		CHECK(syscall(SYS_ipc, 3, sem, 0, IPC_STAT | 0x100, &arg, 0) == 0 &&
			rs.data.sem_nsems == 1, "IPC multiplexer semctl pointer32");
		GUARD(rs);
	}
	if (msg >= 0) {
		INIT(rm);
		CHECK(syscall(SYS_msgctl, msg, IPC_STAT, &rm.data) == 0 &&
			rm.data.msg_qnum == 0, "raw msgctl compat64 layout");
		GUARD(rm);
		CHECK(syscall(SYS_ipc, 14, msg, IPC_STAT | 0x100, 0, &rm.data, 0) == 0,
			"IPC multiplexer msgctl");
		GUARD(rm);
	}
	if (shm >= 0) {
		INIT(rh);
		CHECK(syscall(SYS_shmctl, shm, IPC_STAT, &rh.data) == 0 &&
			rh.data.shm_segsz == 4096, "raw shmctl compat64 layout");
		GUARD(rh);
		CHECK(syscall(SYS_ipc, 24, shm, IPC_STAT | 0x100, 0, &rh.data, 0) == 0,
			"IPC multiplexer shmctl");
		GUARD(rh);
	}
#endif
	if (sem >= 0) CHECK(semctl(sem, 0, IPC_RMID) == 0, "remove private semaphore");
	if (msg >= 0) CHECK(msgctl(msg, IPC_RMID, NULL) == 0, "remove private queue");
	if (shm >= 0) CHECK(shmctl(shm, IPC_RMID, NULL) == 0, "remove private segment");
}

int main(void)
{
	char dir[] = "/tmp/lkl-layout-XXXXXX", path[sizeof(dir) + 6];
	int dfd, fd;
	if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
	dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	fd = dfd < 0 ? -1 : openat(dfd, "file", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0) { perror("open fixture file"); if (dfd >= 0) close(dfd); rmdir(dir); return 1; }
	snprintf(path, sizeof(path), "%s/file", dir);
	filesystem(fd, dfd, path);
	locking(fd);
	directory(dfd);
	accounting_and_time();
	signal_layout();
	epoll_layout();
	socket_layout();
	messages();
	ipc_layout();
	CHECK(close(fd) == 0, "close file");
	CHECK(unlinkat(dfd, "file", 0) == 0, "remove fixture file");
	CHECK(close(dfd) == 0 && rmdir(dir) == 0, "remove fixture directory");
	printf("ABI layout pointer_bits=%zu time_bits=%zu checks=%u failed=%u\n",
		sizeof(void *) * 8, sizeof(time_t) * 8, checks, failed);
	return failed != 0;
}
