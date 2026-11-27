# M:N build configuration: the single flag set for ps5/build-mn.sh.
#
# Plain NAME=value lines, readable by both bash (`source`) and make
# (`include`).  Every M:N fix is unconditional code; these are the only
# compile-time knobs.  Default-off captures are enabled per candidate by
# setting them to 1 here.
PS5_PERF_LEAN=1
PS5_R57N_FATAL_CONTEXT_CAPTURE=0
PS5_R57Q_FIBER_FIRST_ERROR_CAPTURE=1
LKL_PERF_LEAN=1
# Supervisor threads run at SCHED_FIFO 720 (Sony scale, smaller is better; 767 was the historical lowest realtime level, nothing
# better than 700 is allowed). FIFO 672 ran 1490 s with no console impact (README PRIO2) and cut involuntary preemption loss from
# 13.9 s to 0.08 s; 720 is the modest step.
PS5_SUPERVISOR_PRIO=699
# Kernel accounting: lkl_acct_ph stages of one owner-inline submit (slots 104..110; PS5 anatomy run, 1 = on).
LKL_INLINE_ANATOMY=1
# Runner lifecycle trace (host/freebsd/lifecycle_trace.h): a before/after line, sent synchronously, for every step of a runner birth
# and of exit/reap/teardown, so the last line before a console death names the step in flight.  Default off; ON for the PS5 runs.
LKL_LIFECYCLE_TRACE=1
# Shared kernel (docs/SHARED_KERNEL.md): 1 links the LKL kernel text/data into the runner-retained groups so runners can carry
# their own eligible syscalls (default-off at run time too: LKL_SHARED_KERNEL=1 and LKL_DIRECT=1 in the supervisor config).
PS5_SHARED_KERNEL=0
# In-process application dumps only (no kernel logs on native disk).
LKL_CRASH_DUMP=0
