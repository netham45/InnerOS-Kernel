/*
 * lkl_compat110.h - the stock FreeBSD 11.0 build variant of the native loader (and of the interface-test module).
 *
 * Why: the PS5 kernel is 11.0-based (docs/PS5_PORT_PLAN.md, section 0 item 3; module dependency metadata 1100122 = 11.0-RELEASE).  Stock 11.0 lacks several KPI
 * entries the 11.4 and 14.4 tiers have.  Everything version specific stays in the loader layer (plan: portable core directories get no #if); this header selects
 * the 11.0 adapters at COMPILE time from __FreeBSD_version.  No runtime detection: a 11.4 or 14.4 build includes this file and gets exactly nothing from it.
 *
 * Stock 11.0 line = __FreeBSD_version < 1101000 (11.0-RELEASE is 1100122; the supported tiers are 11.0, 11.4 and 14.4, 11.1-11.3 are not claimed).
 *
 *   kern_fsync(td, fd, fullsync)     11.0 has only sys_fsync(): the body of the system call, VOP_FSYNC(MNT_WAIT).  fullsync == false (fdatasync) asks for LESS than
 *                                    that, so doing the full sync satisfies it; 11.0 has no VOP_FDATASYNC.
 *   kern_socket(td, d, t, p)         11.0: sys_socket() does the work, returns the errno and leaves the new descriptor in td->td_retval[0], exactly the contract
 *                                    of 11.4's kern_socket (td_retval[0] = fd).
 *   kern_listen(td, s, backlog)      11.0: sys_listen().
 *   kern_shutdown(td, s, how)        11.0: sys_shutdown().
 *   nstosbt / sbttons                absent from 11.0 <sys/time.h>; copied from 11.4's (the same integer formulas).
 *   C_CATCH                          pause_sbt(9) in 11.0 is never interruptible (no signal catching flag, kern_synch.c pause_sbt passes pri 0 to _sleep): 0 = a
 *                                    flag that selects nothing, so the callers' EINTR/ERESTART branches stay and simply never fire.
 *   thread.td_sa, fork_req.fr_flags2 11.0 structures do not have them. LKL_OFF(s, f) yields LKL_KABI_ABSENT for exactly these optional offsets; the loader
 *                                    advertises STACK_SYSCALL_ARGS, so the core fills the caller's stack-local syscall_args instead of dereferencing td_sa.
 *
 * The sys_* wrappers take the system-call argument structure of <sys/sysproto.h>; it is filled FIELD BY FIELD (padding is not assumed).  A host test
 * (tests/loader_compat110_host.py) compiles this very file against stand-in definitions.
 */
#ifndef LKL_COMPAT110_H
#define LKL_COMPAT110_H

#define LKL_STOCK_11_0 (__FreeBSD_version < 1101000)

/* ---- LKL_OFF: offsetof, or LKL_KABI_ABSENT for the fields stock 11.0 lacks (resolved by the preprocessor: the unselected branch is never compiled) ---- */
#define LKL_P3(a, b, ...) b
#define LKL_P2(...) LKL_P3(__VA_ARGS__)
#define LKL_IS_ABS(s, f) LKL_P2(LKL_ABS_##s##_##f##_ 1, 0, 0)       /* LKL_ABS_<s>_<f>_ defined as "," selects 1 */
#define LKL_SEL_1(a, b) a
#define LKL_SEL_0(a, b) b
#define LKL_SEL_(c, a, b) LKL_SEL_##c(a, b)
#define LKL_SEL(c, a, b) LKL_SEL_(c, a, b)
#define LKL_OFF(s, f) LKL_SEL(LKL_IS_ABS(s, f), LKL_KABI_ABSENT, (__offsetof(struct s, f)))

#if LKL_STOCK_11_0
#define LKL_ABS_thread_td_sa_ ,
#define LKL_ABS_fork_req_fr_flags2_ ,

#ifndef LKL_COMPAT110_NO_SYSPROTO
#include <sys/sysproto.h>
#endif

static __inline int
kern_fsync(struct thread *td, int fd, _Bool fullsync)
{
	struct fsync_args uap;

	(void)fullsync;
	bzero(&uap, sizeof(uap));
	uap.fd = fd;
	return (sys_fsync(td, &uap));
}

static __inline int
kern_socket(struct thread *td, int domain, int type, int protocol)
{
	struct socket_args uap;

	bzero(&uap, sizeof(uap));
	uap.domain = domain;
	uap.type = type;
	uap.protocol = protocol;
	return (sys_socket(td, &uap));
}

static __inline int
kern_listen(struct thread *td, int s, int backlog)
{
	struct listen_args uap;

	bzero(&uap, sizeof(uap));
	uap.s = s;
	uap.backlog = backlog;
	return (sys_listen(td, &uap));
}

static __inline int
kern_shutdown(struct thread *td, int s, int how)
{
	struct shutdown_args uap;

	bzero(&uap, sizeof(uap));
	uap.s = s;
	uap.how = how;
	return (sys_shutdown(td, &uap));
}

#ifndef nstosbt
static __inline sbintime_t
nstosbt(int64_t _ns)
{

	return ((_ns * (((uint64_t)1 << 63) / 500000000)) >> 32);
}
#define nstosbt nstosbt
#endif

#ifndef sbttons
static __inline int64_t
sbttons(sbintime_t _sbt)
{

	return ((1000000000 * _sbt) >> 32);
}
#define sbttons sbttons
#endif

#ifndef C_CATCH
#define C_CATCH 0
#endif
#endif /* LKL_STOCK_11_0 */

#endif /* LKL_COMPAT110_H */
