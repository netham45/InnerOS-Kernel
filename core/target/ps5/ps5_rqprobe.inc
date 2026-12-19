/*
 * ps5_rqprobe.inc - the scheduler introspection of the stranded-endpoint watch, included by ps5_pri.c inside its LKL_SMP block (it needs sched_admit_fn, runq_base and the CPU-mode helpers of
 * ps5_cpu.inc).  Installed as lkl_host_td_sched_read / lkl_host_rq_cpu_read (core/host/lkl_host.h) by ps5_pri_bind next to the cheap unlend, whose recipe facts it shares.
 *
 * Sony's scheduler (docs/PS5_SCHEDULER_RE.md): ONE shared queue of 1024 priority lists; every CPU has an eligibility index (a summary word and 16 words of one bit per priority: "a thread queued
 * at this priority may run here"); the chooser (0x6d2110) takes the first list entry that is pinned to the CPU (td_pinned != 0 and td+0x602 == cpu) or has the CPU in its cpuset, AND that the admission
 * predicate 0x712ee0(td, cpu, td+0x602, &flag) accepts.  A thread that stays on that queue for hours while CPUs idle was therefore taken by no chooser: this reads exactly the words the chooser reads
 * (and the ones that make a CPU take / not take a thread), and writes nothing.  The admission predicate is the only code called: it is lock-free and has no side effects (docs/PS5_UNLEND_CHEAP.md).
 *
 * Memory safety: the stranded thread is pinned by the caller (the native process lock, lkl_proc_stall_sample / lkl_proc_cpu_census), so its words are plain loads; the per-CPU `cur` /
 * `outstanding` are only returned as pointer VALUES (struct thread slabs can be returned to the VM, docs/PS5_FW_DISCOVERY_SPEC.md; the caller only compares them with its own pinned tds).
 */
static int
rq_td_probe(void *td, struct lkl_host_td_sched *o)
{
    const volatile unsigned char *t = (const volatile unsigned char *)td;
    const unsigned long long all = ps5_fw(PS5_FW_PS5_CONST_ALL_CPUS);
    const short *ovr = (const short *)(const void *)(t + PS5_TD_CPUMODE_OVR0);
    unsigned cpu;

    if (td == NULL || sched_admit_fn == NULL)
        return -1;
    o->pri = *(const volatile unsigned short *)(t + PS5_TD_PRIORITY);
    o->base = *(const volatile unsigned short *)(t + PS5_TD_BASE_PRI);
    o->user = *(const volatile unsigned short *)(t + PS5_TD_USER_PRI);
    o->cls = *(const volatile unsigned short *)(t + PS5_TD_PRI_CLASS);
    o->qpri = *(const volatile unsigned short *)(t + ps5_fw(PS5_FW_PS5_OFF_TD_QUEUED_PRI));
    o->runq_cpu = t[ps5_fw(PS5_FW_PS5_OFF_TD_RUNQ_CPU)];
    o->pin = *(const volatile unsigned *)(t + ps5_fw(PS5_FW_PS5_OFF_TD_PIN_COUNT));
    o->slice = *(const volatile unsigned *)(t + ps5_fw(PS5_FW_PS5_OFF_TD_SLICE));
    o->sched_bits = t[ps5_fw(PS5_FW_PS5_OFF_TD_SCHED_BITS)];
    o->nr_byte = t[ps5_fw(PS5_FW_PS5_OFF_TD_NR_BYTE)];
    o->cm_class = *(const volatile unsigned *)(t + PS5_TD_CPUMODE_CLASS);
    o->cm_flags = t[PS5_TD_CPUMODE_FLAGS];
    o->cm_ovr = (int)ovr[0] + (int)ovr[1] + (int)ovr[2];
    o->cpuset = cpu_td_mask(td);
    o->gate = cpu_gate_eligible(td);
    o->admit = 0;
    for (cpu = 0; cpu < LKL_HOST_RQ_CPUS; cpu++) {
        int flag = 0;

        if (((all >> cpu) & 1ull) != 0 && sched_admit_fn(td, (int)cpu, o->runq_cpu, &flag) != 0)
            o->admit |= 1ull << cpu;
    }
    return 0;
}

static int
rq_cpu_read(unsigned cpu, unsigned pri, struct lkl_host_rq_cpu *o)
{
    const volatile unsigned char *b = runq_base;
    const unsigned long long all = ps5_fw(PS5_FW_PS5_CONST_ALL_CPUS);
    const unsigned long cstride = ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CACHED_STRIDE);
    const volatile unsigned char *blk;
    const unsigned long wsz = sizeof(unsigned long long);
    const unsigned nwords = (unsigned)((ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE) - ps5_fw(PS5_FW_PS5_OFF_RUNQ_BITS)) / wsz);       /* the words after the summary fill the CPU's block */
    unsigned group = pri >> ps5_fw(PS5_FW_PS5_CONST_RUNQ_BITS_SHIFT);

    if (b == NULL || cpu >= LKL_HOST_RQ_CPUS || ((all >> cpu) & 1ull) == 0)
        return -1;
    blk = b + (unsigned long)cpu * ps5_fw(PS5_FW_PS5_SIZE_RUNQ_CPU_STRIDE);
    o->summary = *(const volatile unsigned long long *)blk;
    o->bits = group < nwords ? *(const volatile unsigned long long *)(blk + ps5_fw(PS5_FW_PS5_OFF_RUNQ_BITS) + wsz * group) : 0;
    o->cur = *(const volatile unsigned long long *)(b + ps5_fw(PS5_FW_PS5_OFF_RUNQ_CUR) + (unsigned long)cpu * cstride);
    o->cur_pri = *(const volatile unsigned short *)(b + ps5_fw(PS5_FW_PS5_OFF_RUNQ_CACHED_PRIO) + (unsigned long)cpu * cstride);
    o->outstanding = *(const volatile unsigned long long *)(b + ps5_fw(PS5_FW_PS5_OFF_RUNQ_OUTSTANDING) + wsz * cpu);
    o->pending = b[ps5_fw(PS5_FW_PS5_OFF_RUNQ_PENDING) + cpu];
    return 0;
}
