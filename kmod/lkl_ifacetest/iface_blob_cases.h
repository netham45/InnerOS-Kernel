#ifndef LKL_IFACETEST_BLOB_CASES_H
#define LKL_IFACETEST_BLOB_CASES_H

struct iface_context;
struct thread;

/* Snapshot the real module-loading user ABI before kproc/proc0 isolation. */
void iface_blob_native_context_init(struct thread *);

/*
 * Real-blob cases of the three inventory interfaces that need the sealed test
 * blob to execute:
 *
 *   inline.core.entry.entry.S
 *   inline.core.entry.fault.c.assembly.cff9572afccb
 *   inline.core.entry.test_k1.c.assembly.5bc7efcc5760
 *
 * Any other ID returns ENOENT with no side effect.  Every API error is a failed
 * check; a case that cannot execute is a failure, never a passing status.  The cases are self-contained: each one
 * runs through iface_isolation_run_owned, kldloads its own fresh loader, drains
 * the core, and kldunloads the loader before the job retires (see
 * iface_blob_cases.c).  Preconditions the parent must provide on the VM:
 *
 *   - /boot/modules/lkl_loader.ko built with LKL_LOADER_TEST_ACCESS=1;
 *   - the sealed test blob (LKL_BLOB_F_CORE_TEST) as /boot/modules/lkl-core.bin;
 *   - NO lkl_loader loaded by anybody else (a foreign loader is a failed
 *     precondition and is never touched);
 *   - securelevel <= 0 (kldload/kldunload), root.
 */
int iface_run_blob(const char *id, struct iface_context *ctx);

#endif
