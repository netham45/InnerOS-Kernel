/*
 * hostexecd - the spawn helper of the FreeBSD host backend (docs/HOST_FS.md "Host programs").
 *
 * The guest's binfmt_host hands a host program's path, argv and envp to the core; the FreeBSD backend (kmod/lkl_loader/lkl_hostfs.c) connects here and this process
 * does the plain spawn: posix_spawn with stdin on /dev/null and stdout / stderr on pipes, forwarding what the program writes and finally its status (the wire is
 * core/include/lkl_hostexec_proto.h).  A connection that closes while its program still runs kills the program.
 *
 *   hostexecd [-s socket-path] [-f]       default /var/run/lkl-hostexecd.sock; -f stays in the foreground
 *
 * One process per connection, so a program that never exits ties up only its own handler.  The socket is mode 0600: the helper runs as the user whose programs the guest
 * may start (root on the test VM).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../core/include/lkl_hostexec_proto.h"

extern char **environ;

static int
read_full(int fd, void *p, size_t n)
{
	char *c = p;

	while (n > 0) {
		ssize_t r = read(fd, c, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return (-1);
		c += r;
		n -= (size_t)r;
	}
	return (0);
}

static int
write_full(int fd, const void *p, size_t n)
{
	const char *c = p;

	while (n > 0) {
		ssize_t r = write(fd, c, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return (-1);
		c += r;
		n -= (size_t)r;
	}
	return (0);
}

static int
send_frame(int fd, uint8_t type, const void *p, uint32_t len)
{
	struct lkl_hx_frame f = { .type = type, .len = len };

	if (write_full(fd, &f, sizeof(f)) != 0)
		return (-1);
	return (len ? write_full(fd, p, len) : 0);
}

/* The Linux number of a host signal (FreeBSD numbering) a program was killed by. */
static int
linux_signal(int bsd)
{
	switch (bsd) {
	case 7: return (7);		/* SIGEMT: no Linux twin; SIGBUS below */
	case 10: return (7);		/* SIGBUS */
	case 12: return (31);		/* SIGSYS */
	case 16: return (23);		/* SIGURG */
	case 17: return (19);		/* SIGSTOP */
	case 18: return (20);		/* SIGTSTP */
	case 19: return (18);		/* SIGCONT */
	case 20: return (17);		/* SIGCHLD */
	case 21: return (21);		/* SIGTTIN */
	case 22: return (22);		/* SIGTTOU */
	case 23: return (29);		/* SIGIO */
	case 24: return (24);		/* SIGXCPU */
	case 25: return (25);		/* SIGXFSZ */
	case 26: return (26);		/* SIGVTALRM */
	case 27: return (27);		/* SIGPROF */
	case 28: return (28);		/* SIGWINCH */
	case 30: return (10);		/* SIGUSR1 */
	case 31: return (12);		/* SIGUSR2 */
	default: return (bsd);		/* 1-6, 8, 9, 11, 13-15 are the same */
	}
}

static int32_t
linux_status(int st)
{
	if (WIFEXITED(st))
		return ((int32_t)(WEXITSTATUS(st) << 8));
	if (WIFSIGNALED(st))
		return ((int32_t)linux_signal(WTERMSIG(st)));
	return (127 << 8);
}

/* Split @n NUL terminated strings out of @buf (len bytes) into a NULL terminated vector. */
static char **
vector(char *buf, uint32_t len, uint32_t n)
{
	char **v = calloc(n + 1, sizeof(char *));
	uint32_t i, off = 0;

	if (v == NULL)
		return (NULL);
	for (i = 0; i < n; i++) {
		size_t l;

		if (off >= len || (l = strnlen(buf + off, len - off)) >= len - off) {
			free(v);
			return (NULL);
		}
		v[i] = buf + off;
		off += (uint32_t)l + 1;
	}
	return (v);
}

static void
handle(int cs)
{
	struct lkl_hx_req rq;
	char *body = NULL, *path, *args, *env;
	char **argv = NULL, **envp = NULL;
	int po[2] = { -1, -1 }, pe[2] = { -1, -1 };
	posix_spawn_file_actions_t fa;
	pid_t pid;
	int err, st = 0, status_known = 0, open_out, open_err;
	uint32_t total;

	signal(SIGCHLD, SIG_DFL);
	signal(SIGPIPE, SIG_IGN);
	if (read_full(cs, &rq, sizeof(rq)) != 0 || rq.magic != LKL_HX_MAGIC || rq.version != LKL_HX_VERSION)
		_exit(1);
	total = rq.path_len + rq.args_len + rq.env_len;
	if (rq.path_len < 2 || total < rq.path_len || total > LKL_HX_MAX_BODY || rq.argc == 0 || rq.argc > 65536 || rq.envc > 65536)
		_exit(1);
	body = malloc(total + 1);
	if (body == NULL || read_full(cs, body, total) != 0)
		_exit(1);
	body[total] = 0;
	path = body;
	args = body + rq.path_len;
	env = args + rq.args_len;
	if (path[rq.path_len - 1] != 0 || (rq.args_len && args[rq.args_len - 1] != 0) || (rq.env_len && env[rq.env_len - 1] != 0)) {
		err = EINVAL;
		goto fail;
	}
	argv = vector(args, rq.args_len, rq.argc);
	envp = vector(env, rq.env_len, rq.envc);
	if (argv == NULL || envp == NULL) {
		err = EINVAL;
		goto fail;
	}
	if (pipe(po) != 0 || pipe(pe) != 0) {
		err = errno;
		goto fail;
	}
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, po[1], 1);
	posix_spawn_file_actions_adddup2(&fa, pe[1], 2);
	posix_spawn_file_actions_addclose(&fa, po[0]);
	posix_spawn_file_actions_addclose(&fa, pe[0]);
	posix_spawn_file_actions_addclose(&fa, cs);
	{
		posix_spawnattr_t at;
		sigset_t def;

		sigemptyset(&def);
		sigaddset(&def, SIGPIPE);		/* the helper ignores it; a program must see the default */
		posix_spawnattr_init(&at);
		posix_spawnattr_setsigdefault(&at, &def);
		posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF);
		err = posix_spawn(&pid, path, &fa, &at, argv, envp);
		posix_spawnattr_destroy(&at);
	}
	posix_spawn_file_actions_destroy(&fa);
	if (err != 0)
		goto fail;
	close(po[1]);
	close(pe[1]);
	open_out = open_err = 1;
	for (;;) {
		struct pollfd p[3] = {
			{ .fd = open_out ? po[0] : -1, .events = POLLIN },
			{ .fd = open_err ? pe[0] : -1, .events = POLLIN },
			{ .fd = cs, .events = POLLIN },		/* the backend never sends after the request: readable = it closed */
		};
		char buf[4096];
		int i;

		if (!open_out && !open_err)
			break;
		if (poll(p, 3, -1) < 0 && errno != EINTR)
			break;
		if (p[2].revents & (POLLIN | POLLHUP | POLLERR)) {
			char c;

			if (read(cs, &c, 1) <= 0) {		/* the guest's stand-in was killed: so is the program */
				kill(pid, SIGKILL);
				while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
					;
				_exit(0);
			}
		}
		for (i = 0; i < 2; i++) {
			int *open = i ? &open_err : &open_out;
			int fd = i ? pe[0] : po[0];
			ssize_t r;

			if (!*open || !(p[i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			r = read(fd, buf, sizeof(buf));
			if (r > 0) {
				if (send_frame(cs, i ? LKL_HX_F_ERR : LKL_HX_F_OUT, buf, (uint32_t)r) != 0) {
					kill(pid, SIGKILL);
					while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
						;
					_exit(0);
				}
			} else if (r == 0 || errno != EINTR) {
				*open = 0;
				close(fd);
			}
		}
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	status_known = 1;
	{
		int32_t ls = linux_status(st);

		(void)send_frame(cs, LKL_HX_F_EXIT, &ls, 4);
	}
	(void)status_known;
	_exit(0);
fail:
	{
		int32_t e = err;

		(void)send_frame(cs, LKL_HX_F_FAIL, &e, 4);
	}
	_exit(0);
}

int
main(int argc, char **argv)
{
	const char *sock = LKL_HX_SOCK_PATH;
	int foreground = 0, ch, ls;
	struct sockaddr_un sun;

	closefrom(3);				/* a launcher's inherited descriptors must not keep its session open behind us */
	while ((ch = getopt(argc, argv, "fs:")) != -1) {
		if (ch == 'f')
			foreground = 1;
		else if (ch == 's')
			sock = optarg;
		else {
			fprintf(stderr, "usage: hostexecd [-f] [-s socket-path]\n");
			return (2);
		}
	}
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlen(sock) >= sizeof(sun.sun_path)) {
		fprintf(stderr, "hostexecd: socket path too long\n");
		return (2);
	}
	strcpy(sun.sun_path, sock);
	ls = socket(AF_UNIX, SOCK_STREAM, 0);
	if (ls < 0) {
		perror("socket");
		return (1);
	}
	(void)unlink(sock);
	umask(077);
	if (bind(ls, (struct sockaddr *)&sun, sizeof(sun)) != 0 || listen(ls, 16) != 0) {
		perror(sock);
		return (1);
	}
	signal(SIGCHLD, SIG_IGN);		/* the handlers are reaped by the kernel */
	signal(SIGPIPE, SIG_IGN);
	if (!foreground && daemon(0, 0) != 0) {
		perror("daemon");
		return (1);
	}
	for (;;) {
		int cs = accept(ls, NULL, NULL);
		pid_t p;

		if (cs < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			perror("accept");
			return (1);
		}
		p = fork();
		if (p == 0) {
			close(ls);
			handle(cs);
		}
		close(cs);
	}
}
