/*
 * ps5_hostview.c - the user's view of the file tree for ps5_hostfs.c.  Position independent, no libc.
 *
 * Why: the host file calls ran with the credentials, root and current directory of the thread that makes them, the "lkl" kproc / endpoint of the SYSTEM area.  A kernel process
 * resolves paths in the kernel's own root with the kernel's credentials, and the console builds the user-facing tree per process (a process's root directory is the vnode
 * its filedesc holds, and its jail and credentials decide what the mounts under it show), so /user, the sandbox and the like came out empty.  A real user process (the shell, our
 * compositor, which is the process the core is bound to) resolves everything through ITS root (filedesc.fd_rdir), jail root (fd_jdir) and credentials (td_ucred <- p_ucred); a call
 * made with those sees what the user sees.
 *
 * How: the call's thread carries the controller's credentials (td_ucred, per thread, so no other thread sees it) and the filedesc of the thread's own process gets the controller's
 * root and jail root vnodes (namei starts an absolute path at fd_rdir, bounds ".." and symlinks by fd_jdir; the current directory is not used, every path is absolute).  The
 * filedesc's own descriptors are untouched, so the call's descriptors (kern_openat's install, kern_close) are still those of the thread's process and nothing is allocated in the
 * compositor's table.  The roots are swapped by the FIRST call in a filedesc and put back by the LAST one (a small table counts the calls in flight per filedesc), so concurrent
 * calls neither lose the original roots nor restore them while another still runs.
 *
 * Locking, the rule of ps5_gpuhang.c / ps5_hostbe.c: the controller's data (its filedesc, the two vnodes, its credentials) are read under Sony's allproc lock, TRY-locked (never
 * slept on), and the references (Sony's vref on each vnode, crhold) are taken inside it; the lock is dropped before anything else is called.  The references keep the vnodes and the
 * credentials alive for the call, so the process may exit or change them meanwhile.  The only lock held across a Sony call is none; the table's spin flag covers a few stores.
 *
 * Without a controller, or when the controller is this very process or shares its filedesc, nothing is borrowed and the call keeps its own view.  A busy list lock or a full table is
 * EAGAIN (the guest retries), never a silent fall back to the kernel's view.
 */
#include <stddef.h>
#include "ps5_hostview.h"

#define HV_EAGAIN 35
#define HV_TABLE  16

static struct ps5_hv_env env;
static int have_env;

static struct hv_entry {
    void *fdp;                                       /* NULL = free */
    void *orig_rdir, *orig_jdir;                     /* the filedesc's own roots, put back by the last call */
    void *rdir, *jdir;                               /* the borrowed ones, each with the reference this entry owns */
    unsigned count;
} tab[HV_TABLE];
static unsigned tab_lock;

static void tlock(void) { while (__atomic_exchange_n(&tab_lock, 1, __ATOMIC_ACQUIRE)) ; }
static void tunlock(void) { __atomic_store_n(&tab_lock, 0, __ATOMIC_RELEASE); }

static void *ld(const void *base, ps5_u32 off) { return *(void *const volatile *)((const char *)base + off); }
static void st(void *base, ps5_u32 off, void *v) { *(void *volatile *)((char *)base + off) = v; }

void ps5_hostview_set_env(const struct ps5_hv_env *e)
{
    if (e == NULL) {
        have_env = 0;
        return;
    }
    env = *e;
    have_env = 1;
}

int ps5_hostview_enter(void *td, struct ps5_hv_token *t)
{
    void *self, *ctl, *cfd, *myfd, *rdir, *jdir, *cred;
    struct hv_entry *e = NULL, *free_e = NULL;
    unsigned i;

    t->cred = t->saved_cred = t->fdp = NULL;
    if (!have_env || td == NULL)
        return 0;
    ctl = env.controller();
    self = ld(td, env.off_td_proc);
    if (ctl == NULL || ctl == self)
        return 0;
    if (!env.list_lock())
        return HV_EAGAIN;
    if (!env.on_list(ctl)) {                         /* the controller is gone: its view is too */
        env.list_unlock();
        return 0;
    }
    cfd = ld(ctl, env.off_p_fd);
    rdir = jdir = cred = NULL;
    if (cfd != NULL) {
        rdir = ld(cfd, env.off_fd_rdir);
        jdir = ld(cfd, env.off_fd_jdir);
    }
    cred = ld(ctl, env.off_p_ucred);
    myfd = self != NULL ? ld(self, env.off_p_fd) : NULL;
    if (cfd == NULL || myfd == NULL || cfd == myfd || rdir == NULL || jdir == NULL || cred == NULL) {
        env.list_unlock();
        return 0;
    }
    env.vref(rdir);
    env.vref(jdir);
    (void)env.crhold(cred);
    env.list_unlock();

    tlock();
    for (i = 0; i < HV_TABLE; i++) {
        if (tab[i].fdp == myfd)
            e = &tab[i];
        else if (tab[i].fdp == NULL && free_e == NULL)
            free_e = &tab[i];
    }
    if (e != NULL) {                 /* another call of this process is in flight: its swap stands, ours is not needed */
        e->count++;
        tunlock();
        env.vrele(jdir);
        env.vrele(rdir);
    } else if (free_e != NULL) {
        free_e->fdp = myfd;
        free_e->orig_rdir = ld(myfd, env.off_fd_rdir);
        free_e->orig_jdir = ld(myfd, env.off_fd_jdir);
        free_e->rdir = rdir;
        free_e->jdir = jdir;
        free_e->count = 1;
        st(myfd, env.off_fd_rdir, rdir);
        st(myfd, env.off_fd_jdir, jdir);
        tunlock();
    } else {
        tunlock();
        env.vrele(jdir);
        env.vrele(rdir);
        env.crfree(cred);
        return HV_EAGAIN;
    }
    t->saved_cred = ld(td, env.off_td_ucred);
    t->cred = cred;
    t->fdp = myfd;
    st(td, env.off_td_ucred, cred);
    return 0;
}

void ps5_hostview_leave(void *td, struct ps5_hv_token *t)
{
    struct hv_entry *e = NULL;
    void *rdir = NULL, *jdir = NULL;
    unsigned i;

    if (t->cred == NULL)
        return;
    st(td, env.off_td_ucred, t->saved_cred);
    env.crfree(t->cred);
    tlock();
    for (i = 0; i < HV_TABLE; i++)
        if (tab[i].fdp == t->fdp)
            e = &tab[i];
    if (e != NULL && --e->count == 0) {
        st(t->fdp, env.off_fd_rdir, e->orig_rdir);
        st(t->fdp, env.off_fd_jdir, e->orig_jdir);
        rdir = e->rdir;
        jdir = e->jdir;
        e->fdp = NULL;
    }
    tunlock();
    if (rdir != NULL) {
        env.vrele(jdir);
        env.vrele(rdir);
    }
    t->cred = t->saved_cred = t->fdp = NULL;
}
