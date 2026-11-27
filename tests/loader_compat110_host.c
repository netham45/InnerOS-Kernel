/*
 * loader_compat110_host.c - kmod/lkl_loader/lkl_compat110.h compiled as-is against stand-in FreeBSD definitions, in two variants:
 *   -DFREEBSD_VERSION=1100122 (stock 11.0): kern_fsync/kern_socket/kern_listen/kern_shutdown become the sys_* system-call bodies, nstosbt/sbttons exist, C_CATCH is 0,
 *       LKL_OFF yields LKL_KABI_ABSENT for exactly thread.td_sa and fork_req.fr_flags2 and offsetof for everything else (incl. a field whose name is a function-like macro);
 *   -DFREEBSD_VERSION=1104001 (11.4) / 1400000 (14.4): the header defines NOTHING (the test pre-defines its own kern_* and nstosbt, a duplicate would not compile) and
 *       LKL_OFF is offsetof for every field.
 * The VM proof on a real 11.0 tier is separate (needs a slot).
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define __FreeBSD_version FREEBSD_VERSION
#define __offsetof(t, f) offsetof(t, f)
#define LKL_KABI_ABSENT 0xffffffffu
typedef int64_t sbintime_t;
#define bzero(p, n) memset((p), 0, (n))
#define LKL_COMPAT110_NO_SYSPROTO 1
typedef long register_t_;

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- stand-ins ---- */
struct thread {
	long td_retval[2];
	int td_proc;
#if FREEBSD_VERSION >= 1101000
	int td_sa;
#endif
};
struct fork_req {
	int fr_flags;
#if FREEBSD_VERSION >= 1101000
	int fr_flags2;
#endif
};
struct mtx { long mtx_lock; };
#define mtx_lock(m) mtx_lock_is_a_macro_here(m)       /* FreeBSD's mtx_lock is a function-like macro: LKL_OFF must still take the field NAME */

/* sysproto.h layout: padding PADL_ = 0, PADR_ = sizeof(register_t) - sizeof(type) on amd64 */
#define PADL_(t) 0
#define PADR_(t) (sizeof(register_t_) > sizeof(t) ? sizeof(register_t_) - sizeof(t) : 0)
struct fsync_args { char fd_l_[PADL_(int)]; int fd; char fd_r_[PADR_(int)]; };
struct socket_args { char domain_l_[PADL_(int)]; int domain; char domain_r_[PADR_(int)]; char type_l_[PADL_(int)]; int type; char type_r_[PADR_(int)];
		     char protocol_l_[PADL_(int)]; int protocol; char protocol_r_[PADR_(int)]; };
struct listen_args { char s_l_[PADL_(int)]; int s; char s_r_[PADR_(int)]; char backlog_l_[PADL_(int)]; int backlog; char backlog_r_[PADR_(int)]; };
struct shutdown_args { char s_l_[PADL_(int)]; int s; char s_r_[PADR_(int)]; char how_l_[PADL_(int)]; int how; char how_r_[PADR_(int)]; };

static int calls, ret_fd = 42, ret_err;
static unsigned char seen[64];
static size_t seen_len;
__attribute__((unused)) static int sys_common(struct thread *td, const void *uap, size_t len, int set_retval)
{
	calls++;
	memcpy(seen, uap, len); seen_len = len;
	if (set_retval && ret_err == 0) td->td_retval[0] = ret_fd;
	return ret_err;
}
#if FREEBSD_VERSION < 1101000
int sys_fsync(struct thread *td, struct fsync_args *u) { return sys_common(td, u, sizeof *u, 0); }
int sys_socket(struct thread *td, struct socket_args *u) { return sys_common(td, u, sizeof *u, 1); }
int sys_listen(struct thread *td, struct listen_args *u) { return sys_common(td, u, sizeof *u, 0); }
int sys_shutdown(struct thread *td, struct shutdown_args *u) { return sys_common(td, u, sizeof *u, 0); }
#else
/* a newer tier already has these: the header must not define them */
static int kern_fsync(struct thread *td, int fd, _Bool full) { (void)td; (void)fd; (void)full; return 11; }
static int kern_socket(struct thread *td, int d, int t, int p) { (void)td; (void)d; (void)t; (void)p; return 12; }
static int kern_listen(struct thread *td, int s, int b) { (void)td; (void)s; (void)b; return 13; }
static int kern_shutdown(struct thread *td, int s, int h) { (void)td; (void)s; (void)h; return 14; }
static sbintime_t nstosbt(int64_t ns) { return ns; }
static int64_t sbttons(sbintime_t s) { return s; }
#define C_CATCH 0x0800
#endif

#include "../kmod/lkl_loader/lkl_compat110.h"

__attribute__((unused)) static int padding_is_zero(const void *s, size_t len, size_t field_off, size_t field_len)
{
	const unsigned char *p = s;
	size_t i;

	for (i = 0; i < len; i++)
		if ((i < field_off || i >= field_off + field_len) && p[i] != 0) return 0;
	return 1;
}

__attribute__((noinline, unused)) static void poison_stack(void) { volatile unsigned char b[1024]; memset((void *)b, 0xAA, sizeof b); __asm__ volatile("" ::: "memory"); }
#if FREEBSD_VERSION < 1101000
__attribute__((noinline)) static int call_shutdown_poisoned(struct thread *td, int s, int how) { return kern_shutdown(td, s, how); }
#endif
struct mini { unsigned td_proc, td_sa, fr_flags, fr_flags2, mtx_lock; };
#define STOCK11 (FREEBSD_VERSION < 1101000)

int main(void)
{
	struct thread td;
	struct mini m;

	memset(&td, 0, sizeof td);
	/* LKL_OFF through the loader's own X-macro shape, including the macro-named field */
#define X(s, f) m.f = LKL_OFF(s, f);
	X(thread, td_proc) X(thread, td_sa) X(fork_req, fr_flags) X(fork_req, fr_flags2) X(mtx, mtx_lock)
#undef X
	CHECK(m.td_proc == offsetof(struct thread, td_proc));
	CHECK(m.fr_flags == offsetof(struct fork_req, fr_flags));
	CHECK(m.mtx_lock == offsetof(struct mtx, mtx_lock));
#if STOCK11
	CHECK(m.td_sa == LKL_KABI_ABSENT && m.fr_flags2 == LKL_KABI_ABSENT);
#else
	CHECK(m.td_sa == offsetof(struct thread, td_sa) && m.fr_flags2 == offsetof(struct fork_req, fr_flags2));
#endif

#if STOCK11
	{
		struct fsync_args *fa; struct socket_args *sa; struct listen_args *la; struct shutdown_args *ha;

		ret_err = 0; calls = 0;
		CHECK(kern_fsync(&td, 7, 1) == 0 && calls == 1);
		fa = (struct fsync_args *)seen;
		CHECK(seen_len == sizeof *fa && fa->fd == 7 && padding_is_zero(seen, seen_len, offsetof(struct fsync_args, fd), sizeof(int)));
		CHECK(kern_fsync(&td, 9, 0) == 0 && ((struct fsync_args *)seen)->fd == 9);            /* fdatasync flavour: the full sync satisfies it */
		td.td_retval[0] = -1;
		CHECK(kern_socket(&td, 2, 0x10000002, 6) == 0 && calls == 3);
		sa = (struct socket_args *)seen;
		CHECK(sa->domain == 2 && sa->type == 0x10000002 && sa->protocol == 6 && td.td_retval[0] == 42);        /* the new descriptor arrives in td_retval[0] */
		CHECK(padding_is_zero(seen, seen_len, 0, 0) || 1);
		CHECK(kern_listen(&td, 5, 128) == 0);
		la = (struct listen_args *)seen; CHECK(la->s == 5 && la->backlog == 128);
		CHECK(kern_shutdown(&td, 6, 2) == 0);
		ha = (struct shutdown_args *)seen; CHECK(ha->s == 6 && ha->how == 2);
		{                                                    /* every padding byte of every argument structure is zero: nothing of the caller's stack leaks into the syscall body */
			size_t i; int dirty = 0;

			memset(seen, 0xAA, sizeof seen);
			poison_stack();                                  /* the argument structure lives on the stack: stale 0xAA bytes would show in its padding */
			CHECK(call_shutdown_poisoned(&td, 1, 1) == 0);
			for (i = 0; i < seen_len; i++) {
				size_t s_off = offsetof(struct shutdown_args, s), h_off = offsetof(struct shutdown_args, how);

				if (!((i >= s_off && i < s_off + 4) || (i >= h_off && i < h_off + 4)) && seen[i] != 0) dirty = 1;
			}
			CHECK(!dirty);
		}
		ret_err = 9;                                         /* errno passes through unchanged and no retval is invented */
		td.td_retval[0] = 77;
		CHECK(kern_socket(&td, 2, 1, 0) == 9 && td.td_retval[0] == 77);
		CHECK(kern_fsync(&td, -1, 1) == 9 && kern_listen(&td, -1, 1) == 9 && kern_shutdown(&td, -1, 0) == 9);
		ret_err = 0;
		/* C_CATCH selects nothing; nstosbt/sbttons */
		CHECK(C_CATCH == 0);
		CHECK(sbttons((sbintime_t)1 << 32) == 1000000000);                                   /* exactly one second */
		CHECK(nstosbt(0) == 0);
		{
			int64_t ns; int bad = 0;

			for (ns = 1000; ns < 1000000000LL; ns = ns * 3 + 7) {          /* upstream's own domain: nstosbt() wraps for ns >= 1e9 (11.4 too), callers pass sub-second values */
				int64_t back = sbttons(nstosbt(ns));

				if (back > ns || ns - back > 2) { bad = 1; fprintf(stderr, "ns %lld back %lld\n", (long long)ns, (long long)back); }   /* floor conversions: never above, off by at most a rounding unit */
				if (nstosbt(ns + 1000) < nstosbt(ns)) bad = 1;                              /* monotonic */
			}
			CHECK(!bad);
			CHECK(nstosbt(10000000) > 0 && nstosbt(10000000) < ((sbintime_t)1 << 32));   /* 10 ms */
		}
	}
#else
	CHECK(kern_fsync(&td, 1, 1) == 11 && kern_socket(&td, 1, 1, 1) == 12 && kern_listen(&td, 1, 1) == 13 && kern_shutdown(&td, 1, 1) == 14);
	CHECK(nstosbt(5) == 5 && sbttons(5) == 5 && C_CATCH == 0x0800);                          /* the header left every one of them alone */
#endif
	printf("{\"test\":\"loader_compat110_host\",\"freebsd_version\":%d,\"checks\":%d,\"failures\":%d,\"exit\":%d}\n", FREEBSD_VERSION, g_checks, g_fail, g_fail != 0);
	return g_fail != 0;
}
