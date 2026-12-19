/* ps5_hostview.h - the user's view of the file tree for the host file backend (ps5_hostfs.c): a call runs with the bound controller's (the compositor's) root and
 * jail directory vnodes and credentials.  See ps5_hostview.c. */
#ifndef PS5_HOSTVIEW_H
#define PS5_HOSTVIEW_H

#include "ps5_abi.h"

/* Kernel services and layouts the view needs; ps5_hostbe.c fills them from Sony's entries (firmware IDs) and the host test from a mock kernel. */
struct ps5_hv_env {
    int (*list_lock)(void);                          /* Sony's allproc lock, shared and TRY-only: 1 = held, 0 = busy */
    void (*list_unlock)(void);
    int (*on_list)(void *proc);                      /* under list_lock: is @proc on allproc */
    void *(*controller)(void);                       /* the compositor's struct proc, NULL = none */
    void (*vref)(void *vp);                          /* Sony's vref / vrele: the reference a filedesc root holds */
    void (*vrele)(void *vp);
    void *(*crhold)(void *cred);
    void (*crfree)(void *cred);
    ps5_u32 off_td_proc, off_td_ucred;               /* struct thread */
    ps5_u32 off_p_fd, off_p_ucred;                   /* struct proc */
    ps5_u32 off_fd_rdir, off_fd_jdir;                /* struct filedesc */
};

struct ps5_hv_token {
    void *cred;                                      /* the borrowed credentials this thread carries (one reference), NULL = not borrowed */
    void *saved_cred;                                /* the thread's own */
    void *fdp;                                       /* the filedesc whose roots were put in place */
};

void ps5_hostview_set_env(const struct ps5_hv_env *env);       /* NULL = no view: calls keep the caller's own */

/* Put the compositor's view under the calling thread @td (returns 0 or a FreeBSD errno; EAGAIN when Sony's list lock was busy) and take it away again.  No Sony lock is held
 * between the two; the list lock is only try-locked and dropped before anything else is called. */
int ps5_hostview_enter(void *td, struct ps5_hv_token *t);
void ps5_hostview_leave(void *td, struct ps5_hv_token *t);

#endif
