/* hostshm_policy_host.c - host test of kernel/arch/lkl/kernel/hostshm_policy.h: which mappings of a hostshm file may be executable.
 * Run: python3 tests/hostshm_policy_host.py */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>

#define VM_READ     0x1ul
#define VM_WRITE    0x2ul
#define VM_EXEC     0x4ul
#define VM_SHARED   0x8ul
#define VM_MAYREAD  0x10ul
#define VM_MAYWRITE 0x20ul
#define VM_MAYEXEC  0x40ul
#include "../kernel/arch/lkl/kernel/hostshm_policy.h"

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* A private mapping the way mmap(MAP_PRIVATE, prot) builds it: the MAY flags of an O_RDWR file are all set. */
static unsigned long priv(unsigned long prot) { return prot | VM_MAYREAD | VM_MAYWRITE | VM_MAYEXEC; }
static unsigned long shared(unsigned long prot) { return priv(prot) | VM_SHARED; }

static bool anon(unsigned long f, bool memfd, bool untouched) { return hostshm_private_anon(f, memfd, untouched); }

int main(void)
{
	/* Qt 5 QML JIT: memfd_create + mmap(MAP_PRIVATE, RW) / mmap(PROT_NONE) of a never-touched memfd, later mprotect(+X): the mapping is anonymous and keeps VM_MAYEXEC (nothing clears it any more) */
	CHECK(anon(priv(VM_READ | VM_WRITE), true, true));
	CHECK(anon(priv(0), true, true));                                               /* the PROT_NONE reservation */
	CHECK(anon(priv(VM_WRITE), true, true));
	CHECK(anon(priv(VM_READ | VM_WRITE | VM_EXEC), true, true));                    /* RWX at mmap time (some JITs) */
	CHECK(anon(priv(VM_EXEC), true, true));                                         /* X only */
	CHECK(hostshm_exec_check(priv(VM_READ | VM_WRITE | VM_EXEC), true) == 0);
	CHECK(hostshm_exec_check(priv(VM_EXEC), true) == 0);
	CHECK(hostshm_exec_check(priv(VM_READ | VM_WRITE), true) == 0);
	/* everything that is a mapping of the FreeBSD object stays non-executable at mmap time */
	CHECK(!anon(shared(VM_READ | VM_WRITE), true, true));                           /* shared: the object itself */
	CHECK(hostshm_exec_check(shared(VM_READ | VM_EXEC), false) == -EPERM);
	CHECK(hostshm_exec_check(shared(VM_READ | VM_WRITE | VM_EXEC), false) == -EPERM);
	CHECK(!anon(priv(VM_READ | VM_WRITE), false, true));                            /* a window import (not a memfd) */
	CHECK(hostshm_exec_check(priv(VM_READ | VM_EXEC), anon(priv(VM_READ | VM_EXEC), false, true)) == -EPERM);
	CHECK(!anon(priv(VM_READ | VM_WRITE), true, false));                            /* a range with content: not anonymous */
	CHECK(hostshm_exec_check(priv(VM_READ | VM_WRITE | VM_EXEC), anon(priv(VM_READ | VM_WRITE | VM_EXEC), true, false)) == -EPERM);
	CHECK(!anon(priv(VM_READ), true, true));                                        /* the read-only private view keeps its live content */
	CHECK(hostshm_exec_check(priv(VM_READ | VM_EXEC), anon(priv(VM_READ | VM_EXEC), true, true)) == -EPERM);
	CHECK(!anon(priv(VM_READ) & ~VM_MAYWRITE, true, true));                         /* a file that cannot become writable (sealed): never anonymous */
	CHECK(!anon(priv(VM_READ | VM_WRITE) & ~VM_MAYWRITE, true, true));
	/* no exec request: nothing to refuse */
	CHECK(hostshm_exec_check(priv(VM_READ), false) == 0);
	CHECK(hostshm_exec_check(shared(VM_READ | VM_WRITE), false) == 0);
	printf("{\"test\":\"hostshm_policy_host\",\"checks\":%d,\"failures\":%d}\n", checks, failures);
	return failures != 0;
}
