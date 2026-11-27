/*
 * ps5wl_boot_bare.c - the smallest in-app BOOT: a bare guest (no root disk, no devices, no sockets), for the first console proof that BOOT works when issued by the foreground app
 * on a core the plain payload INIT'd and PREPAREd (`core:2:prepare`), then HALT and DETACH.  Same contract as ps5wl_boot_core.c (ps5wl_core_ctl(op, args): 0 or -errno through
 * syscall 210); nothing here creates a process or a thread.  RAM comes from the page allocator's NORMAL class (domain 0), like stage 3: 64 MiB by default, 32 MiB minimum.
 *
 *   ps5wl_probe_boot_bare(mib)  LKL_CTL_BOOT (ram_bytes = mib MiB, everything else zero), then STATE: expects RUNNING (2).  0 or -errno (-EIO when the state is not RUNNING).
 *   ps5wl_probe_halt()          LKL_CTL_HALT (BOUND_BODY, 3000 ms), then STATE: expects HALTED (4).  0 or -errno.
 */
#include <errno.h>
#include <string.h>

#include "lkl_core_abi.h"

extern int ps5wl_core_ctl(unsigned op, void *args);

static struct lkl_ctl_boot_args bare_args;

static int state_is(unsigned want)
{
    struct lkl_ctl_state_args st;
    int e;

    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    e = ps5wl_core_ctl(LKL_CTL_STATE, &st);
    if (e != 0)
        return e;
    return st.state == want ? 0 : -EIO;
}

int ps5wl_probe_boot_bare(unsigned ram_mib)
{
    int e;

    if (ram_mib == 0)
        ram_mib = 64;
    if (ram_mib < 32)
        ram_mib = 32;
    memset(&bare_args, 0, sizeof(bare_args));
    bare_args.size = sizeof(bare_args);
    bare_args.ram_bytes = (lkl_u64)ram_mib << 20;
    e = ps5wl_core_ctl(LKL_CTL_BOOT, &bare_args);
    if (e != 0)
        return e;
    return state_is(LKL_STATE_RUNNING);
}

int ps5wl_probe_halt(void)
{
    struct lkl_ctl_halt_args ha;
    int e;

    memset(&ha, 0, sizeof(ha));
    ha.size = sizeof(ha);
    ha.flags = LKL_HALT_F_BOUND_BODY;
    ha.timeout_ms = 3000;
    e = ps5wl_core_ctl(LKL_CTL_HALT, &ha);
    if (e != 0)
        return e;
    return state_is(LKL_STATE_HALTED);
}
