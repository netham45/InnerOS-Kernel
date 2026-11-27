#ifndef LKL_IFACETEST_ISOLATION_H
#define LKL_IFACETEST_ISOLATION_H

#include <sys/types.h>

struct iface_context;
struct sysentvec;
struct thread;

/* Lifecycle calls are serialized by the module owner, outside all locks.
 * Stop new ioctls before fini. EBUSY means KEEP THE MODULE LOADED and retry;
 * a timeout is never permission to free callback text or dependent imports.
 * Init creates an idle native supervisor; fini waits for its init-reap
 * process_dtor observation, verifies PID absence and drains both events.
 * This proves module-safe retirement, not completion of the native UMA tail.
 */
int iface_isolation_init(void);
int iface_isolation_fini(void);
unsigned int iface_isolation_active_count(void);

typedef int (*iface_isolation_child_fn)(struct iface_context *);
/* Sleeping context, curthread == ctx->td, no locks held. One job at a time.
 * Copies ctx and *result, not their imports/kabi pointees: the module owner
 * MUST retain those bindings until fini succeeds. No caller stack pointers,
 * user pointers, or other caller-owned resources may be used by callbacks.
 * The callback runs in an empty native fork child, ctx->td == curthread.
 * It may return or call native exit1. It must release its own resources and
 * leave no descendants. Result is copied back only after actual child reap.
 * The absolute ctx deadline bounds the caller's interruptible sleep, not an
 * uninterruptible native KPI. Timeout sends SIGKILL and retains owned storage
 * and the module lease until the callback exits and the supervisor reaps it.
 */
int iface_isolation_run_child(struct iface_context *, iface_isolation_child_fn);
/* Optional preparation runs in the supervisor, ctx->td is the RFSTOPPED
 * child (NOT curthread); no locks are held. Do not schedule/exit/free that
 * child or retain ctx. Preparation may copy CPU context: isolation ALWAYS
 * reinstalls its kernel trampoline afterward, including on preparation error.
 * Isolation exclusively owns scheduling and reaping.
 */
int iface_isolation_run_stopped(struct iface_context *,
    iface_isolation_child_fn prepare, iface_isolation_child_fn child);

/* Execute on the persistent supervisor with ctx->td == curthread. The
 * operation must retain every native resource until real retirement, even
 * after caller timeout/cancellation. No implicit child is created. A blocked
 * native WAITOK operation keeps its job/control/module ownership visible.
 */
int iface_isolation_run_owned(struct iface_context *, iface_isolation_child_fn);
/* No native locks held. Includes submitter interruption and the job deadline,
 * in addition to the control-plane cancellation flag.
 */
bool iface_isolation_cancelled(struct iface_context *);
/* Child owns heap-native resources until return. retire runs on the
 * supervisor ONLY AFTER actual kern_wait reap, including signalled exits.
 * The child/retire pair owns its acquisition-stage checkpoints; isolation
 * does not publish an early FIXTURE/RUNNING gate for this form.
 */
int iface_isolation_run_retired(struct iface_context *,
    iface_isolation_child_fn child, iface_isolation_child_fn retire);

typedef int (*iface_isolation_vector_fn)(struct sysentvec *,
    const struct sysentvec *, void *);
/* Called by a dedicated native CLI child itself, td == curthread, no locks.
 * Attach requires exactly one thread and no previous lease for this process.
 * Configure runs synchronously without locks on a private native vector and
 * private syscall table. It may replace callback fields/table entries, but
 * not table ownership, size, or ABI data, and must retain no arg pointer.
 * Nonstatic native syscalls are unavailable in the clone (no unpinned module
 * function pointers). Fork/exec are rejected to prevent vector inheritance.
 * Hook-private storage must remain alive until this process exits, including
 * after detach. Callbacks must not cache the vector in another process.
 * Threads created after attachment must be joined before normal detach.
 * A five-second watchdog kills an abandoned child; process_exit restores its
 * vector after native sibling-thread drain and frees the owned clone.
 */
int iface_isolation_attach_vector(struct thread *, iface_isolation_vector_fn,
    void *, void (*release_cookie)(void *));
/* Borrowed only during a current-process callback; never retain after return. */
void *iface_isolation_vector_cookie(struct thread *);
/* Restore current process only, requiring one thread. The clone/module lease
 * intentionally remains until process_exit: syscallenter retains the current
 * sysent pointer across the detach ioctl. Exit and reap the CLI child before
 * unload. Detach does not release caller-owned hook-private state.
 */
int iface_isolation_detach_vector(struct thread *);

#endif
