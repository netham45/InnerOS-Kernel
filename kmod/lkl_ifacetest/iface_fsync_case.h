#ifndef LKL_IFACETEST_FSYNC_CASE_H
#define LKL_IFACETEST_FSYNC_CASE_H

struct iface_context;

/*
 * Real positive/negative native kern_fsync case for the two inventory IDs
 *
 *   kimports.kern_fsync
 *   loader.kern_fsync
 *
 * Both execute the production lkl_tables.c entry (BIND(kern_fsync, ...)), i.e.
 * the native kern_fsync(td, fd, fullsync) -> VOP_FSYNC(MNT_WAIT), on a
 * dedicated disposable regular-file fixture; any other ID returns ENOENT with
 * no side effect.  The case always executes and never reports NOT_IMPLEMENTED.
 * Every API error is a failed check.
 *
 * Calling contract (parent dispatch): sleepable context, ctx->td == curthread,
 * no locks, ctx->control owned by the submitting ioctl, isolation and control
 * initialised.  The case runs through iface_isolation_run_retired: the
 * VOP_FSYNC (disk I/O on the guest filesystem) has no deadline and is not
 * interruptible, so it executes in an owned native child whose resources and
 * module lease persist until the supervisor has really reaped it.  The
 * submitter's wait stays interruptible and bounded.  SIGKILL/deadline of the
 * CLI cancels the control record; the child honours that at its checkpoints
 * and a VOP_FSYNC already executing is NOT unwound: it completes, the child
 * then closes the descriptor and exits, and only then is the job retired.
 *
 * Gates published by the child AFTER the real acquisition (run_retired
 * publishes none of its own):
 *   SETUP    before any file exists;
 *   FIXTURE  fixture created, bytes written and read back, descriptor open;
 *   RUNNING  immediately before the kern_fsync under test;
 *   FINISH   after the descriptor is closed and the name is verified absent.
 * The generic pre-dispatch SETUP/RUNNING checkpoints in iface_main.c fire
 * earlier (no resource held); to exercise the RUNNING gate with the fixture
 * held the parent must not stop at that earlier RUNNING for this ID.
 *
 * Fixture ownership (all inside the child, reverse order of acquisition):
 *   1. exclusive creation of an unguessable name in /var/tmp
 *      (O_CREAT|O_EXCL|O_NOFOLLOW, mode 0600);
 *   2. unlink of that name right away: the file is anonymous and cannot be
 *      touched by any foreign process, nothing is left on the rootfs even if
 *      the CLI parent dies or the child is killed after this point;
 *   3. the open descriptor, closed before the child exits (process exit
 *      would also close it);
 *   4. the supervisor-side retire callback re-unlinks the name if the child
 *      never confirmed step 2, then proves the name is absent.
 * A single module-static record names the pending path for the retire step;
 * it is zero again after retirement.  No global state, mount or VM reset.
 *
 * Parent requirements: /var/tmp exists and is writable on the guest root
 * filesystem (default FreeBSD 11.4/14.4 images); lkl_ifacetest links the
 * kernel's kern_unlinkat (11) / kern_funlinkat (14) symbols directly.
 */
int iface_fsync_case_run(const char *id, struct iface_context *ctx);

#endif
