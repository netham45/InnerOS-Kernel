#ifndef LKL_LOADER_TEST_H
#define LKL_LOADER_TEST_H

/*
 * Test-only accessor of the production native loader (lkl_loader.ko).
 *
 * Compiled into lkl_loader.ko ONLY with -DLKL_LOADER_TEST_ACCESS=1 (default 0:
 * the production module contains no part of this interface and its behaviour
 * is unchanged).  The accessor adds no blob export and no syscall; it only lets
 * the interface-test module drive the loader's own, already-loaded image
 * through the loader's own blob_ctl pointer with kernel pointers, under the
 * loader's own loader_lock, without ATTACH and therefore without touching any
 * process's user vector.
 *
 * Reference mechanism.  lkl_ifacetest.ko has NO static dependency on
 * lkl_loader.ko (unrelated interface cases must run with no blob present).
 * A blob case instead takes a linker-file reference on the already loaded
 * module (linker_reference_module), resolves LKL_LOADER_TEST_SYMBOL from that
 * linker file and only then acquires the lease below.  While the linker
 * reference is held the kernel linker will not run MOD_UNLOAD (a concurrent
 * kldunload only drops the user reference; the actual unload happens when the
 * reference is released).  The lease is a second, loader-side guard: MOD_UNLOAD
 * also returns EBUSY while a lease is live.
 *
 * The lease is exclusive (one fixture at a time; a second acquire is EBUSY).
 * Every ctl/invoke call runs under loader_lock, so it can never overlap
 * MOD_UNLOAD, the bootstrap syscall or another call.  Calls are never
 * interruptible by a signal: a native BOOT/HALT in flight cannot be cancelled
 * (SIGKILL does not interrupt its uninterruptible waits).  The lease and the
 * caller's linker reference stay held until the call returns and the owner
 * releases them, so the exact owned state stays visible and unload stays
 * refused until real retirement.
 */

#include <sys/types.h>
#include "lkl_core_abi.h"

#define LKL_LOADER_TEST_MODULE	"lkl_loader"
#define LKL_LOADER_TEST_SYMBOL	"lkl_loader_test_api"
#define LKL_LOADER_TEST_VERSION	1U

struct thread;
struct lkl_loader_test_lease;

/* The real lkl_blob_ctl entry (header.kctl_entry_off in the loaded image). */
typedef int (*lkl_loader_test_ctl_fn)(void *td, unsigned int op, void *arg,
    unsigned int callflags);

struct lkl_loader_test_image {
	void	*base;		/* 16 KiB aligned; struct lkl_blob_header at offset 0 */
	size_t	total_size;	/* header.total_size: bytes allocated for the image */
};

struct lkl_loader_test_api {
	unsigned int version;	/* LKL_LOADER_TEST_VERSION */
	unsigned int size;	/* sizeof(struct lkl_loader_test_api) */
	/* EBUSY: a lease is live or the loader is unloading; ENXIO: not loaded. */
	int  (*acquire)(struct lkl_loader_test_lease **lease);
	void (*release)(struct lkl_loader_test_lease *lease);
	int  (*image)(struct lkl_loader_test_lease *lease,
	    struct lkl_loader_test_image *out);
	/* The loader's own INIT arguments (its own imports/kabi tables). */
	int  (*init_args)(struct lkl_loader_test_lease *lease,
	    struct lkl_ctl_init_args *out);
	/*
	 * blob_ctl(td, op, arg, LKL_CALL_KERNEL) under loader_lock; td must be
	 * curthread.  Allowed ops: INIT, BOOT, HALT, STATE, LOG_READ, a query-only
	 * LIFECYCLE (flags == 0) and LKL_CTL_TEST_FAULT.  ATTACH, SEAL/UNSEAL,
	 * RESET and every other op are EPERM: this accessor never mutates a
	 * process vector, never seals the image and never resets the core.
	 */
	int  (*ctl)(struct lkl_loader_test_lease *lease, struct thread *td,
	    unsigned int op, void *arg);
	/*
	 * Runs fn(blob_ctl, cookie) under loader_lock.  fn may call the entry
	 * exactly with kernel pointers and callflags LKL_CALL_KERNEL (used to
	 * observe the entry's register/stack contract); the entry pointer must
	 * not be retained.  Returns fn's result, or EINVAL/EBUSY for a bad lease.
	 */
	int  (*invoke)(struct lkl_loader_test_lease *lease,
	    int (*fn)(lkl_loader_test_ctl_fn entry, void *cookie), void *cookie);
};

/* Defined by lkl_loader.ko only when built with LKL_LOADER_TEST_ACCESS=1. */
extern const struct lkl_loader_test_api lkl_loader_test_api;

#endif
