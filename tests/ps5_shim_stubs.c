/* ps5_shim_stubs.c - stubs for the core code the PS5 staged bring-up must never reach (tests/ps5_shim_host.c).
 * Deliberately declared without the core headers: every stub counts its call, the harness asserts the count stayed zero.
 * lkl_core_boot / lkl_core_halt / lkl_core_halt_boot / lkl_core_teardown / lkl_host_leavers_gone are scripted fakes in tests/ps5_shim_host.c (stage 3 and FINI). */
int ps5_stub_called;
#define STUB(name) int name(void) { ps5_stub_called++; return 0; }
STUB(lkl_core_bridge) STUB(lkl_core_console) STUB(lkl_core_frame_read)
STUB(lkl_core_log_read) STUB(lkl_core_reset_image) STUB(lkl_core_snapshot) STUB(lkl_core_spawn)
STUB(lkl_core_wait) STUB(lkl_dispatch) STUB(lkl_fetch_syscall_args) STUB(lkl_fetch_syscall_args_stack)
STUB(lkl_set_syscall_retval) STUB(lkl_sv_sendsig) STUB(lkl_sv_thread_detach) STUB(lkl_sv_trap)
/* Ps5Mem's projector test (ps5_mm_projtest, stage flag MEMPROJ) links against the booted core's projector and RAM frame table; the staged harness never runs it. */
STUB(lkl_mm_vmproj_create) STUB(lkl_mm_vmproj_destroy) STUB(lkl_mm_vmproj_resident)
/* G0's booted-core window path is outside staged bring-up; fail the harness if it is reached.
 * The real projector/window implementation is exercised by core_window_host.py. */
STUB(lkl_win_init) STUB(lkl_win_obj_create) STUB(lkl_win_obj_resize)
STUB(lkl_win_obj_map) STUB(lkl_win_pa) STUB(lkl_win_release) STUB(lkl_win_obj_release)
char lkl_mm_ops[1024];
void *lkl_ram_frame;
unsigned long lkl_ram_nframes;
unsigned long long lkl_ram_linear_pa;

/* Link fixes for the staged harness (the pieces of the core the staged flows reference but never run): the policy module (ps5_pri.c is tested by tests/ps5_pri_*_host.py), the in-place export probe the
 * tables install, the window pool probe of ctl.c and the target memory primitives host_str.c forwards to.  None bumps ps5_stub_called: the staged code legitimately references them. */
int (*lkl_host_ram_exports_live)(void);
unsigned lkl_win_pool_busy(unsigned long long pool, unsigned long long off, unsigned long long len) { (void)pool; (void)off; (void)len; return 0; }
void *lkl_target_mem_cpy(void *d, const void *s, unsigned long n) { unsigned char *dd = d; const unsigned char *ss = s; while (n--) *dd++ = *ss++; return d; }
void *lkl_target_mem_move(void *d, const void *s, unsigned long n) { unsigned char *dd = d; const unsigned char *ss = s; if (dd < ss) while (n--) *dd++ = *ss++; else { dd += n; ss += n; while (n--) *--dd = *--ss; } return d; }
void *lkl_target_mem_set(void *d, int c, unsigned long n) { unsigned char *dd = d; while (n--) *dd++ = (unsigned char)c; return d; }
void ps5_pri_bind(unsigned long long text_base, const void *imp) { (void)text_base; (void)imp; }
int ps5_pri_exit_dump_calls;
extern int lkl_printf(const char *fmt, ...);
void ps5_pri_exit_dump(void) { ps5_pri_exit_dump_calls++; lkl_printf("ps5: pri exit stub\n"); }
/* The AMPR wait-lock diagnostic (ps5_ampr_diag.c, tests/ps5_ampr_diag_host.c) is bound by every stage and ticked by every successful ctl op; the staged harness runs neither. */
void ps5_ampr_diag_bind(const void *bases) { (void)bases; }
void ps5_ampr_diag_tick(void *td, int boot) { (void)td; (void)boot; }
int ps5_ampr_diag_hb(char *buf, unsigned long len, unsigned long long sampler_td) { (void)buf; (void)len; (void)sampler_td; return 0; }
/* The opt-in hardware decompression experiment (ps5_hwdecomp.c, tests/ps5_hwdecomp_host.py) is bound by every stage and started by a successful BOOT; the staged harness runs neither. */
void ps5_hwdecomp_bind(const void *bases) { (void)bases; }
void ps5_hwdecomp_boot(void) { }
/* The DualShock 4 class change (ps5_ds4.c, tests/ps5_ds4_host.py): bound by every stage, one pass at the end of stage INIT. */
void ps5_ds4_bind(const void *bases) { (void)bases; }
/* The dropped-controller poller (ps5_bthid.c, tests/ps5_bthid_host.py): bound by every stage, polled by the lease sampler of a booted core. */
void ps5_bthid_bind(const void *bases) { (void)bases; }
int ps5_ds4_pass(void) { return 0; }
/* The stats line of ps5_ptpool.c reads the host's lazy-unmap counters (host_mem.c, struct lkl_host_kmap_stats: seven u64); the staged harness has no host layer, so all of them read zero. */
void lkl_host_kmap_stats(void *out) { unsigned long long *p = out; for (int i = 0; i < 7; i++) p[i] = 0; }
/* The disk gate (core/dev) around ps5_hostfs.c's host transfers (its own test: tests/ps5_hostfs_host.py). */
void lkl_blk_gate_io_begin(void *io, unsigned long long off, unsigned long len, int write) { (void)io; (void)off; (void)len; (void)write; }
void lkl_blk_gate_io_end(void *io) { (void)io; }
/* STATE's guest clock and CPUSET's worker (kernel time.c, ps5_cpu.inc: tests/lkl_host_clock_host.py, tests/ps5_cpu_host.py). */
unsigned long long lkl_guest_monotonic_ns(void) { return 0; }
int lkl_target_ps5_cpu_set_self(void *td, int set, unsigned long long want, unsigned long long *after, unsigned long long *allowed, unsigned *kerrno)
{
    (void)td; (void)set; (void)want; *after = *allowed = 0; *kerrno = 0;
    ps5_stub_called++;
    return 0;
}
