/*
 * lkl_host_backend.h - the HOST BACKEND interface: how the guest sees the machine it runs on (docs/HOST_VIEW.md).
 *
 * Every LKL_CTL_HOST_* control op and the guest's `host_ctl` host op go through one `struct lkl_host_backend`.  A platform supplies its own:
 *   - the PS5:     core/target/ps5/ps5_hostbe.c (lkl_ps5_host_backend), compiled into the blob;
 *   - native FreeBSD: kmod/lkl_loader/lkl_hostbe.c, a native-kernel file (it needs the real <sys/proc.h>, <vm/vm_map.h>), handed to the core as the
 *     optional import `kimports->host_backend`.
 * A NULL member is ENOSYS to the guest (a backend may omit switching the active app, physical memory, running programs).  Members return 0 or a positive
 * LKL_E* errno (the values are FreeBSD's, so the native backend returns its errno unchanged).
 *
 * Locking contract (every backend): a member never blocks while holding a lock of the host it reads (it snapshots under the lock, releases, then formats /
 * copies); it fills only the kernel buffers it is given.  The core copies to the caller after the member returned.  Members are called from sleepable
 * context without the guest's CPU lease being a concern of the backend.
 *
 * The HostFs backend members (host file tree, running host programs; ops 0x180-0x1ff) extend this struct; `version` is bumped when they land.
 */
#ifndef LKL_HOST_BACKEND_H
#define LKL_HOST_BACKEND_H

#include "lkl_core_abi.h"

#define LKL_HOST_BACKEND_VERSION 3u

struct lkl_host_fs_ops;             /* lkl_host_fs.h */
struct lkl_host_exec_ops;           /* lkl_host_exec.h */

struct lkl_host_backend {
    lkl_u32 size;                   /* sizeof(struct lkl_host_backend) as the provider compiled it */
    lkl_u32 version;                /* LKL_HOST_BACKEND_VERSION */
    const char *name;               /* "ps5", "freebsd", "mock" */

    /* Memory counters of the host and its platform pools.  NULL = ENOSYS. */
    int (*mem_info)(struct lkl_host_mem_info *out);

    /* The host's pids: skip `skip` of them, store up to `max` in pids[], *total = the number of processes it saw.  The list is a fresh snapshot each call. */
    int (*proc_list)(lkl_u32 skip, lkl_u32 *pids, lkl_u32 max, lkl_u32 *total);
    /* One process; ESRCH when it is gone. */
    int (*proc_info)(lkl_u32 pid, struct lkl_host_proc_info *out);
    /* The address space of `pid`: skip `skip` entries, store up to `max` in ents[], *total = entries the map has, *gen = the map's change stamp.  The backend walks
     * the map once under that process's map lock into the buffer (a snapshot), then returns; ESRCH when the process is gone. */
    int (*proc_maps)(lkl_u32 pid, lkl_u32 skip, struct lkl_host_map_entry *ents, lkl_u32 max, lkl_u32 *n, lkl_u32 *total, lkl_u64 *gen);

    /* The foreground process.  active_set is optional (NULL = ENOSYS). */
    int (*active_get)(lkl_u32 *pid, char name[LKL_HOST_NAME_MAX]);
    int (*active_set)(lkl_u32 pid);

    /* Raw physical memory through the host kernel's direct map.  `buf` is a kernel buffer, len <= LKL_HOST_PHYS_CHUNK.  A backend MUST return LKL_EFAULT for a range the direct map
     * does not cover (reading an unmapped direct-map address is a host kernel fault); there is no other range check.  phys_info reports the
     * geometry; both NULL = no physical view (ENOSYS).  phys_write NULL = read-only backend. */
    int (*phys_info)(lkl_u64 *phys_max, lkl_u64 *dmap_base);
    int (*phys_read)(lkl_u64 pa, void *buf, lkl_u32 len);
    int (*phys_write)(lkl_u64 pa, const void *buf, lkl_u32 len);
    /* Optional: 0 when the 4 KiB aligned physical page `pa` has a live host page descriptor the projection may enter (pmap_enter) for a /proc/host/phys mmap; ENXIO when it has none (ROM, device
     * memory, a hole: on amd64 FreeBSD PHYS_TO_VM_PAGE answers a zeroed, never initialised descriptor for such a page, and entering it crashes the pmap).  NULL = mmap of the view is refused (ENOSYS);
     * reads and writes never need it. */
    int (*phys_page_ok)(lkl_u64 pa);

    /* The host's file tree (innerhostfs, ops 0x180-0x1bf; lkl_host_fs.h) and running host programs (binfmt_host, ops 0x1c0-0x1ff; lkl_host_exec.h).  NULL = ENOSYS. */
    const struct lkl_host_fs_ops *fs;
    const struct lkl_host_exec_ops *exec;

    void *reserved[5];              /* later growth; NULL */
};

/* The backend of this build/boot (NULL = the platform has none: every host view op is ENOSYS). */
const struct lkl_host_backend *lkl_host_backend(void);

/* host_ctl.c: the one entry for the host view ops.  `copy_in(dst, src, n)` / `copy_out(dst, src, n)` move bytes between the CALLER's memory and the core (0 or errno);
 * cf = LKL_CALL_USER / LKL_CALL_KERNEL says what the pointers inside the args are (kernel pointers are used directly, no bounce). */
typedef int (*lkl_host_copy_fn)(void *dst, const void *src, unsigned long n);
int lkl_host_ctl(unsigned op, void *arg, unsigned cf, lkl_host_copy_fn copy_in, lkl_host_copy_fn copy_out);
/* Installs the guest-facing `host_ctl` host op and the physical alias hook of the projection (called once by BOOT before the guest starts). */
void lkl_host_view_install(void);

/* window.c: Linux-visible address `addr` -> host physical address, for the projection of a /proc/host/phys mapping; 0 = it is in the alias and *pa is set. */
extern int (*lkl_win_phys_hook)(lkl_u64 addr, lkl_u32 prot, lkl_u64 *pa);
int lkl_win_is_phys(lkl_u64 addr);

#if LKL_CORE_TEST
/* Test blobs and host tests: install a backend in place of the platform's (NULL = back to the platform's). */
void lkl_host_backend_test_set(const struct lkl_host_backend *be);
#endif

#endif /* LKL_HOST_BACKEND_H */
