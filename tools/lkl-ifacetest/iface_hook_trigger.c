#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "iface_hook_trigger.h"
#include "../../kmod/lkl_ifacetest/iface_hook_protocol.h"

static volatile sig_atomic_t hook_signals;
static sigjmp_buf hook_fault_return;

static void
hook_signal(int signo)
{
    hook_signals++;
    if (signo == SIGSEGV)
        siglongjmp(hook_fault_return, 1);
}

static void
hook_fault(void *page)
{
    if (sigsetjmp(hook_fault_return, 1) == 0)
        (void)*(volatile unsigned char *)page;
}

struct hook_worker {
    struct iface_hook_request request;
    int fd;
};

static void *
hook_worker_park(void *arg)
{
    struct hook_worker *worker = arg;

    /* No cancellation wrapper, libthr locks, or voluntary pthread_exit. On
     * success the native syscall's userret forces this sibling to retire,
     * invoking sv_thread_detach before a single instruction returns to user.
     * A timeout/error that really returns is a failed fixture, never a pass.
     */
    (void)syscall(SYS_ioctl, worker->fd, IFACE_IOCTL_HOOK_PARK,
        &worker->request);
    _exit(2);
    return (NULL);
}

static bool
hook_is_vector(const char *id)
{
    return (strcmp(id, "hook.sysent.sy_call") == 0 ||
        strcmp(id, "hook.sysentvec.sv_fetch_syscall_args") == 0 ||
        strcmp(id, "hook.sysentvec.sv_set_syscall_retval") == 0 ||
        strcmp(id, "hook.sysentvec.sv_sendsig") == 0 ||
        strcmp(id, "hook.sysentvec.sv_trap") == 0 ||
        strcmp(id, "hook.sysentvec.sv_thread_detach") == 0);
}

int
iface_cli_hook_run(int fd, struct iface_result *result)
{
    struct iface_hook_input input;
    static struct hook_worker worker;
    struct sigaction action, previous;
    pthread_t sibling;
    void *fault_page = MAP_FAILED;
    long value;
    int error, signo = 0, saved;
    bool signal_installed = false;
    bool detach;

    /* Callback hooks must not receive ARM/COLLECT: their native runners own
     * actual timer/socket/stopped-child/kproc fixtures and final drains. */
    if (!hook_is_vector(result->id))
        return (ioctl(fd, IFACE_IOCTL_RUN, result));
    detach = strcmp(result->id, "hook.sysentvec.sv_thread_detach") == 0;
    memset(&input, 0, sizeof(input));
    memset(&action, 0, sizeof(action));
    action.sa_handler = hook_signal;
    sigemptyset(&action.sa_mask);
    hook_signals = 0;
    if (strcmp(result->id, "hook.sysentvec.sv_sendsig") == 0)
        signo = SIGUSR1;
    else if (strcmp(result->id, "hook.sysentvec.sv_trap") == 0)
        signo = SIGSEGV;
    if (signo != 0) {
        if (sigaction(signo, &action, &previous) != 0)
            return (-1);
        signal_installed = true;
    }
    if (signo == SIGSEGV) {
        fault_page = mmap(NULL, (size_t)getpagesize(), PROT_NONE,
            MAP_ANON | MAP_PRIVATE, -1, 0);
        if (fault_page == MAP_FAILED) {
            saved = errno;
            (void)sigaction(signo, &previous, NULL);
            errno = saved;
            return (-1);
        }
        input.fault_address = (uintptr_t)fault_page;
    }
    result->user_pointer = (uintptr_t)&input;
    result->user_length = sizeof(input);
    result->phase = IFACE_PHASE_ARM;
    error = ioctl(fd, IFACE_IOCTL_RUN, result);
    if (error == 0 && result->status == IFACE_PASS) {
        if (detach) {
            memset(&worker, 0, sizeof(worker));
            worker.fd = fd;
            worker.request.version = IFACE_HOOK_VERSION;
            worker.request.token = result->token;
            error = pthread_create(&sibling, NULL, hook_worker_park, &worker);
            if (error != 0) {
                errno = error;
                error = -1;
            } else {
                /* The kernel waits interruptibly for PARK admission before
                 * SINGLE_EXIT. Native counts, not a user success flag, are
                 * collected below. Never pthread_join a forcibly retired LWP.
                 */
                error = ioctl(fd, IFACE_IOCTL_HOOK_RETIRE, &worker.request);
            }
        } else if (signo == SIGUSR1) {
            error = kill(getpid(), SIGUSR1);
        } else if (signo == SIGSEGV) {
            hook_fault(fault_page);
        } else {
            errno = 0;
            input.syscall_return = syscall(SYS_getpid,
                0x11, 0x22, 0x33, 0x44, 0x55, 0x66);
            value = syscall(SYS_getppid);
            input.syscall_errno = value == -1 ? errno : 0;
        }
        if (error == 0) {
            input.signal_count = (uint32_t)hook_signals;
            result->phase = IFACE_PHASE_COLLECT;
            result->user_pointer = (uintptr_t)&input;
            result->user_length = sizeof(input);
            error = ioctl(fd, IFACE_IOCTL_RUN, result);
        }
    }
    /* Failure with a live sibling deliberately retains the vector/cookie.
     * The enclosing case child reports failure and immediately _exits; native
     * process_exit drains siblings, restores the vector and releases ownership.
     */
    saved = errno;
    if (fault_page != MAP_FAILED)
        (void)munmap(fault_page, (size_t)getpagesize());
    if (signal_installed)
        (void)sigaction(signo, &previous, NULL);
    errno = saved;
    return (error);
}
