/* Host test of ps5/app/ps5wl_boot_bare.c (capture of the ctl calls). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int ops[8], nops, state_val, boot_rc, halt_rc;
static struct lkl_ctl_boot_args boot_seen;
static struct lkl_ctl_halt_args halt_seen;

#include "../ps5/app/ps5wl_boot_bare.c"

int ps5wl_core_ctl(unsigned op, void *args)
{
    ops[nops++] = (int)op;
    if (op == LKL_CTL_BOOT) {
        boot_seen = *(struct lkl_ctl_boot_args *)args;
        if (boot_rc == 0)
            state_val = LKL_STATE_RUNNING;
        return boot_rc;
    }
    if (op == LKL_CTL_HALT) {
        halt_seen = *(struct lkl_ctl_halt_args *)args;
        if (halt_rc == 0)
            state_val = LKL_STATE_HALTED;
        return halt_rc;
    }
    assert(op == LKL_CTL_STATE);
    assert(((struct lkl_ctl_state_args *)args)->size == sizeof(struct lkl_ctl_state_args));
    ((struct lkl_ctl_state_args *)args)->state = (lkl_u32)state_val;
    return 0;
}

int main(void)
{
    assert(ps5wl_probe_boot_bare(0) == 0);
    assert(boot_seen.size == sizeof(boot_seen) && boot_seen.ram_bytes == (64ull << 20) && boot_seen.flags == 0 && boot_seen.ndisks == 0 && boot_seen.netdev == 0 && boot_seen.init_path == NULL);
    assert(boot_seen.gpu_name[0] == 0 && boot_seen.snd_name[0] == 0 && boot_seen.nmounts == 0 && boot_seen.nxmounts == 0);
    assert(ops[0] == LKL_CTL_BOOT && ops[1] == LKL_CTL_STATE);
    assert(ps5wl_probe_boot_bare(8) == 0 && boot_seen.ram_bytes == (32ull << 20));          /* minimum 32 MiB */
    assert(ps5wl_probe_halt() == 0 && halt_seen.flags == LKL_HALT_F_BOUND_BODY && halt_seen.timeout_ms == 3000 && state_val == LKL_STATE_HALTED);
    boot_rc = -6;
    assert(ps5wl_probe_boot_bare(64) == -6);
    boot_rc = 0;
    state_val = LKL_STATE_DEAD;                               /* HALT answered 0 but the core is not HALTED: -EIO */
    halt_rc = 0;
    assert(ps5wl_probe_halt() == 0);
    state_val = LKL_STATE_RUNNING;
    {   /* a HALT that leaves the core RUNNING is reported */
        int saved = halt_rc;
        halt_rc = 16;
        assert(ps5wl_probe_halt() == 16);
        halt_rc = saved;
    }
    puts("ps5_boot_bare_host: ok");
    return 0;
}
