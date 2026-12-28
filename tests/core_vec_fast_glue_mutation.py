#!/usr/bin/env python3
"""Mutation check of core/vec/vec_fast.c: every gate, ordering step and result write is removed or weakened in turn; each mutant must
be killed by tests/core_vec_fast_glue_host.c.  Exit 0 only if all die.  Writes build/core-vec-fast-glue-host/mutation.json."""
import concurrent.futures, json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "core-vec-fast-glue-host")
SRC = os.path.join(ROOT, "core", "vec", "vec_fast.c")
sys.path.insert(0, os.path.join(ROOT, "tests"))
from core_vec_fast_glue_host import cc_cmd  # noqa: E402

MUTANT_TIMEOUT = 20      # a normal run of the host test takes ~5 ms; the "inflight leak" mutants die by hanging (quiesce waits for ever), so every second here is paid by each of them

M = [
    ("quiesce does not wait", "while (!lkl_vec_fast_drained())", "while (0)"),
    ("DEAD not checked", "return !lkl_host_is_dead() &&\n           !__atomic_load_n(&kt->killed", "return !__atomic_load_n(&kt->killed"),
    ("killed not checked", "!__atomic_load_n(&kt->killed, __ATOMIC_SEQ_CST) &&\n", ""),
    ("kick_pending not checked", "!__atomic_load_n(&kt->kick_pending, __ATOMIC_SEQ_CST) &&\n", ""),
    ("in_entry not checked", "!__atomic_load_n(&kt->in_entry, __ATOMIC_SEQ_CST) &&\n", ""),
    ("dying not checked", "!vec_dying(td) && !vec_single_exit(td) && !vec_other_pending(td);", "!vec_single_exit(td) && !vec_other_pending(td);"),
    ("single-exit not checked", "!vec_dying(td) && !vec_single_exit(td) && !vec_other_pending(td);", "!vec_dying(td) && !vec_other_pending(td);"),
    ("other signal not checked", "!vec_dying(td) && !vec_single_exit(td) && !vec_other_pending(td);", "!vec_dying(td) && !vec_single_exit(td);"),
    ("post-compute quiet recheck dropped", "    if (!fast_quiet(td, kt)) {                  /* a kick", "    if (0) {                  /* a kick"),
    ("bind refusal ignored", "    if (lkl_external_task_fast_bind(c->task, &b) != 0)\n        return;", "    (void)lkl_external_task_fast_bind(c->task, &b);"),
    ("recheck refusal ignored", "    if (lkl_external_task_fast_recheck(c->task) != 0)\n        return;\n    c->why = WHY_OK;", "    (void)lkl_external_task_fast_recheck(c->task);\n    c->why = WHY_OK;"),
    ("recheck skipped", "    c->why = WHY_POLICY;\n    if (lkl_external_task_fast_recheck(c->task) != 0)\n        return;\n    c->why = WHY_OK;", "    c->why = WHY_OK;"),
    ("compute refusal served", "        if (fast_clock_gettime(b.vd, b.real, (lkl_s32)c->a0, &ts) != 0)\n            return;", "        (void)fast_clock_gettime(b.vd, b.real, (lkl_s32)c->a0, &ts);"),
    ("getres refusal served", "        if (fast_clock_getres(b.vd, b.real, b.low_res_nsec, (lkl_s32)c->a0, &res) != 0)\n            return;", "        (void)fast_clock_getres(b.vd, b.real, b.low_res_nsec, (lkl_s32)c->a0, &res);"),
    ("gettimeofday refusal served", "        if (fast_gettimeofday(b.vd, b.real, c->a0 != 0, c->a1 != 0, &sec, &usec, &minw, &dst) != 0)\n            return;", "        (void)fast_gettimeofday(b.vd, b.real, c->a0 != 0, c->a1 != 0, &sec, &usec, &minw, &dst);"),
    ("NULL timespec served", "        if (c->a1 == 0) { c->why = WHY_ARGS; return; }\n", ""),
    ("copyout fault ignored", "VI->copyout(c.out[i].buf, (void *)(unsigned long)c.out[i].uptr, c.out[i].len) != 0)", "VI->copyout(c.out[i].buf, (void *)(unsigned long)c.out[i].uptr, c.out[i].len) < 0)"),
    ("copyout fault not counted", "            FST(refused_fault);\n", ""),
    ("rax not set", "    regs->rax = (u64)c.ret;\n", ""),
    ("user time not noted", "    vec_note_user_time(td, kt);\n", ""),
    ("hits not counted", "    FST(hits);\n", ""),
    ("DEAD mapped to normal", "return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "return VF_NORMAL;"),
    ("EXIT mapped to DEAD", "return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "return VF_DEAD;"),
    ("time: 64-bit number accepted", "    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME))\n        return VF_NORMAL;\n    if (!ia32 && regs->orig_rax >> 32)\n        return VF_NORMAL;\n", "    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME))\n        return VF_NORMAL;\n"),
    ("no ktask/handle check", "    if (kt == NULL || kt->handle == NULL)\n        return VF_NORMAL;\n", ""),
    ("inflight leak on refusal", "        fast_leave(inflight);\n        FST(refused);\n        return VF_NORMAL;", "        FST(refused);\n        return VF_NORMAL;"),
    ("inflight held past the frame", "    fast_leave(inflight);    /* the kernel structures are not touched again */\n", ""),
    ("getres NULL result pointer written", "if (c->a1 != 0) {\n            c->out[0].uptr = c->a1; c->out[0].len = c->ia32 && !c->time64 ? 8 : 16;", "{\n            c->out[0].uptr = c->a1; c->out[0].len = c->ia32 && !c->time64 ? 8 : 16;"),
    ("time ret not the seconds", "        c->ret = fast_time(b.vd, b.real);", "        c->ret = 0;"),
    # ---- the identity table ----
    ("ident: native gates dropped", "FA_IDENT) || !fast_quiet(td, kt)) {  /* Dekker with quiesce, as above */", "FA_IDENT)) {  /* Dekker with quiesce, as above */"),
    ("ident: due user-time tick ignored", "    if (vec_user_time_due(td, kt)) {", "    if (0) {"),
    ("ident: post-attempt quiet recheck dropped", "    if (!fast_quiet(td, kt)) {                  /* a kick / signal / kill arrived during the attempt", "    if (0) {                  /* a kick / signal / kill arrived during the attempt"),
    ("ident: kernel refusal ignored", "    if (c.rc != FI_OK) {", "    if (0) {"),
    ("ident: rax not set", "    regs->rax = c.ret;\n    FST(ident_per_call[ii]", "    FST(ident_per_call[ii]"),
    ("ident: hits not counted", "    FST(ident_per_call[ii]);\n", ""),
    ("ident: wrong per-call slot", "    FST(ident_per_call[ii]);", "    FST(ident_per_call[0]);"),
    ("ident: DEAD mapped to normal", "        FST(ident_refused);\n        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "        FST(ident_refused);\n        return VF_NORMAL;"),
    ("ident: EXIT mapped to DEAD", "        FST(ident_refused);\n        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "        FST(ident_refused);\n        return VF_DEAD;"),
    ("ident: 64-bit number accepted", "    if (!ia32 && regs->orig_rax >> 32)\n        return VF_NORMAL;\n    if (kt == NULL || kt->handle == NULL)\n        return VF_NORMAL;\n    inflight = fast_enter(td);\n    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT)", "    if (kt == NULL || kt->handle == NULL)\n        return VF_NORMAL;\n    inflight = fast_enter(td);\n    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT)"),
    ("ident: no ktask/handle check", "    if (kt == NULL || kt->handle == NULL)\n        return VF_NORMAL;\n    inflight = fast_enter(td);\n    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT)", "    inflight = fast_enter(td);\n    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT)"),
    ("ident: inflight leak on a due tick", "    if (vec_user_time_due(td, kt)) {\n        fast_leave(inflight);\n", "    if (vec_user_time_due(td, kt)) {\n"),
    ("ident: inflight leak on native refusal", "        fast_leave(inflight);\n        FST(ident_refused);\n        return VF_NORMAL;\n    }\n    if (vec_user_time_due", "        FST(ident_refused);\n        return VF_NORMAL;\n    }\n    if (vec_user_time_due"),
    ("ident: inflight held past the frame", "    fast_leave(inflight);    /* the kernel structures are not touched again */\n    if (r != LKL_HOST_ENTRY_NORMAL) {\n        FST(ident_refused);", "    if (r != LKL_HOST_ENTRY_NORMAL) {\n        FST(ident_refused);"),
    ("ident: quiesce leaves the Linux knob on", "    lkl_external_ident_enable(0);", "    (void)0;"),
    ("ident: Linux knob not switched on", "    lkl_external_ident_enable(1);               /* the Linux side starts", "    (void)0;               /* the Linux side starts"),
    ("ident: knob switched on after the table is admitted", "    lkl_external_ident_enable(1);               /* the Linux side starts opening gate intervals and publishing before any attempt is admitted */\n    __atomic_or_fetch(&fast_alive, FA_IDENT, __ATOMIC_SEQ_CST);", "    __atomic_or_fetch(&fast_alive, FA_IDENT, __ATOMIC_SEQ_CST);\n    lkl_external_ident_enable(1);"),
    ("ident: fastident_enable also enables the time table", "    __atomic_or_fetch(&fast_alive, FA_IDENT, __ATOMIC_SEQ_CST);", "    __atomic_or_fetch(&fast_alive, FA_IDENT | FA_TIME, __ATOMIC_SEQ_CST);"),
    ("ident: fast_enable also enables the identity table", "    __atomic_or_fetch(&fast_alive, FA_TIME, __ATOMIC_SEQ_CST);", "    __atomic_or_fetch(&fast_alive, FA_TIME | FA_IDENT, __ATOMIC_SEQ_CST);"),
    ("ident: fast_enabled reports the identity bit", "    return (__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME) != 0;", "    return (__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & (FA_TIME | FA_IDENT)) != 0;"),
    ("ident: busy class not counted", "        case FI_BUSY: FST(ident_busy); break;\n", ""),
    ("ident: stale class not counted", "        case FI_STALE: FST(ident_stale); break;\n", ""),
    ("ident: acct class not counted", "        case FI_ACCT: FST(ident_acct); break;\n", ""),
    ("ident: unknown class not a policy refusal", "        default: FST(ident_policy); break;", "        default: break;"),
    ("ident: refusal not counted", "    if (c.rc != FI_OK) {\n        FST(ident_refused);", "    if (c.rc != FI_OK) {"),
    ("ident: geteuid answered as getgid slot", "    case LKL_NR_GETEUID: return 4;", "    case LKL_NR_GETEUID: return 5;"),
    ("ident: getppid not served", "    case LKL_NR_GETPPID: return 2;\n", ""),
    ("ident: a number outside the table served", "    case LKL_NR_GETEGID: return 6;\n", "    case LKL_NR_GETEGID: return 6;\n    case 121: return 0;\n"),
    ("ident: frame result not checked for NORMAL (EXIT served)", "    if (r != LKL_HOST_ENTRY_NORMAL) {\n        FST(ident_refused);", "    if (r == LKL_HOST_ENTRY_DEAD) {\n        FST(ident_refused);"),
    ("ident: kernel asked with the wrong number", "    c.nr = nr;\n    c.rc = FI_POLICY;", "    c.nr = LKL_NR_GETPID;\n    c.rc = FI_POLICY;"),
    # ---- the private futex-wake table ----
    ("futex: native gates dropped", "FA_FUTEX) || !fast_quiet(td, kt)) {     /* Dekker with quiesce, as above */", "FA_FUTEX)) {     /* Dekker with quiesce, as above */"),
    ("futex: due user-time tick ignored", "    if (vec_user_time_due(td, kt)) {\n        fast_leave(inflight);\n        FFXS(refused);", "    if (0) {\n        fast_leave(inflight);\n        FFXS(refused);"),
    ("futex: post-attempt quiet recheck dropped", "    if (!fast_quiet(td, kt)) {                  /* a kick / signal / kill arrived during the attempt: the ordinary entry sees it first */\n        FFXS(refused);", "    if (0) {\n        FFXS(refused);"),
    ("futex: post-attempt user-time tick ignored", "    if (vec_user_time_due(td, kt)) {\n        FFXS(refused);", "    if (0) {\n        FFXS(refused);"),
    ("futex: kernel refusal ignored", "    if (c.rc != FFX_OK) {\n        FFXS(refused);", "    if (0) {\n        FFXS(refused);"),
    ("futex: rax not set", "    regs->rax = c.ret;\n    FFXS(hits);", "    FFXS(hits);"),
    ("futex: hits not counted", "    FFXS(hits);\n    if (op == 0x8a)", "    if (op == 0x8a)"),
    ("futex: bitset zero served", "(op == 0x8a && bitset != 0)", "(op == 0x8a)"),
    ("futex: every op served", "    if (!(op == 0x81 || (op == 0x8a && bitset != 0)))\n        return VF_NORMAL;\n", ""),
    ("futex: shared wake served", "if (!(op == 0x81 ||", "if (!(op == 1 || op == 0x81 ||"),
    ("futex: i386 process served via syscall", "regs->orig_rax >> 32 || kt->ia32_process", "regs->orig_rax >> 32"),
    ("futex: 64-bit number accepted", "regs->orig_rax >> 32 || kt->ia32_process", "kt->ia32_process"),
    ("futex: quiesce leaves the Linux knob on", "    lkl_external_futex_fast_enable(0);", "    (void)0;"),
    ("futex: Linux knob not switched on", "    lkl_external_futex_fast_enable(1);\n    __atomic_or_fetch(&fast_alive, FA_FUTEX", "    __atomic_or_fetch(&fast_alive, FA_FUTEX"),
    ("futex: wrong address passed", "    c.uaddr = ia32 ? (unsigned long)(u32)regs->rbx : (unsigned long)regs->rdi;", "    c.uaddr = (unsigned long)regs->rsi;"),
    ("futex: nonempty class not counted", "        case FFX_NONEMPTY: FFXS(nonempty); break;\n", ""),
    ("futex: acct class not counted", "        case FFX_ACCT: FFXS(acct); break;\n", ""),
    ("futex: args class not counted", "        case FFX_ARGS: FFXS(args); break;\n", ""),
    ("futex: unknown class not a policy refusal", "        default: FFXS(policy); break;", "        default: break;"),
    ("futex: inflight leak on a due tick", "    if (vec_user_time_due(td, kt)) {\n        fast_leave(inflight);\n        FFXS(refused);", "    if (vec_user_time_due(td, kt)) {\n        FFXS(refused);"),
    ("futex: inflight held past the frame", "    r = lkl_host_entry_run(&e, futex_frame, &c);\n    fast_leave(inflight);", "    r = lkl_host_entry_run(&e, futex_frame, &c);"),
    ("futex: DEAD mapped to normal", "        PF_FAST_FUTEX(6);\n        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "        PF_FAST_FUTEX(6);\n        return VF_NORMAL;"),
    ("futex: EXIT mapped to DEAD", "        PF_FAST_FUTEX(6);\n        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "        PF_FAST_FUTEX(6);\n        return VF_DEAD;"),
    ("futex: fastfutex_enable also enables the identity table", "    __atomic_or_fetch(&fast_alive, FA_FUTEX, __ATOMIC_SEQ_CST);", "    __atomic_or_fetch(&fast_alive, FA_FUTEX | FA_IDENT, __ATOMIC_SEQ_CST);"),
    ("futex: attempts not counted", "    FFXS(attempts);\n", ""),
    # ---- the lease-free -EAGAIN of a private futex wait ----
    ("futex wait: answered although the word is equal", "    if (word == expect && (brief ||", "    if (0 && (brief ||"),
    ("futex wait: timeout not checked", "(timeout != 0 && !futex_timeout_ok(timeout, ia32, relative, &brief))", "(timeout != 0 && !futex_timeout_ok(timeout, ia32, relative, &brief) && 0)"),
    ("futex wait: negative seconds accepted", "return ts[0] >= 0 && (u64)ts[1]", "return (u64)ts[1]"),
    ("futex wait: nanoseconds not checked", "(u64)ts[1] < 1000000000ull", "1"),
    ("futex wait: i386 timeout read as 64 bit", "    if (ia32) {\n        if (VI->copyin((const void *)uptr, ts32", "    if (0) {\n        if (VI->copyin((const void *)uptr, ts32"),
    ("futex wait: bitset zero served", "((op & ~0x80ull) == 9 && bitset != 0)", "((op & ~0x80ull) == 9)"),
    ("futex wait: post-read quiet / time recheck dropped", "    if (!fast_quiet(td, kt) || vec_user_time_due(td, kt)) {      /* a kick", "    if (0) {      /* a kick"),
    ("futex wait: unreadable word ignored", "VI->copyin((const void *)c.uaddr, &word, sizeof(word)) != 0) {", "VI->copyin((const void *)c.uaddr, &word, sizeof(word)) < 0) {"),
    ("futex wait: result not -EAGAIN", "    regs->rax = ia32 ? (u64)(u32)-11 : (u64)(long long)-11;     /* -EAGAIN */", "    regs->rax = 0;"),
    ("futex wait: i386 result sign-extended", "(u64)(u32)-11 : (u64)(long long)-11;", "(u64)(long long)-11 : (u64)(long long)-11;"),
    ("futex wait: hits not counted", "    FFXS(wait_hits);\n    return VF_DONE;", "    return VF_DONE;"),
    ("futex wait: kernel refusal ignored", "    if (c.rc != FFX_OK) {\n        FFXS(wait_refused);", "    if (0) {\n        FFXS(wait_refused);"),
    ("futex wait: native gates dropped", "    FFXS(wait_attempts);\n    inflight = fast_enter(td);\n    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX) || !fast_quiet(td, kt)) {",
     "    FFXS(wait_attempts);\n    inflight = fast_enter(td);\n    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX)) {"),
    ("futex wait: inflight held past the frame", "    c.wait = 1;\n    c.ret = 0;\n    r = lkl_host_entry_run(&e, futex_frame, &c);\n    fast_leave(inflight);", "    c.wait = 1;\n    c.ret = 0;\n    r = lkl_host_entry_run(&e, futex_frame, &c);"),
    ("futex wait: due user-time tick ignored before the gate", "    if (vec_user_time_due(td, kt)) {\n        fast_leave(inflight);\n        FFXS(wait_refused);", "    if (0) {\n        fast_leave(inflight);\n        FFXS(wait_refused);"),
    ("futex wait: wrong address passed", "    c.uaddr = ia32 ? (unsigned long)(u32)regs->rbx : (unsigned long)regs->rdi;\n    c.rc = FFX_POLICY;\n    c.wait = 1;", "    c.uaddr = (unsigned long)regs->rsi;\n    c.rc = FFX_POLICY;\n    c.wait = 1;"),
    ("futex wait: the wake gate is used", "    if (c->wait)\n        c->rc = lkl_external_task_fast_futex_wait(c->task, c->uaddr);\n    else", "    if (0)\n        c->rc = lkl_external_task_fast_futex_wait(c->task, c->uaddr);\n    else"),
    ("futex wait: expected value is 64 bit", "    const u32 expect = (u32)regs->rdx;", "    const u64 expect = regs->rdx;"),
    ("futex wait: DEAD mapped to normal", "        FFXS(wait_refused);\n        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "        FFXS(wait_refused);\n        return VF_NORMAL;"),
    ("futex wait: attempts not counted", "    FFXS(wait_attempts);\n", ""),
    ("futex wait: equal not counted", "        FFXS(wait_equal);\n", ""),
    ("futex wait: fault not counted", "        FFXS(wait_fault);\n", ""),
    ("futex wait: realtime wait served", "((op & ~0x80ull) == 9 && bitset != 0)", "((op & ~0x180ull) == 9 && bitset != 0)"),
    # ---- the bounded spin before a sleep on a lock ----
    ("spin: none", "(brief || !fast_futex_spin(td, kt, c.uaddr, expect, 0))", "1"),
    ("spin: no end", "        if (lkl_core_host_ops.time() - start >= SPIN_NS)\n            break;\n", ""),
    ("spin: a holder off its CPU is waited for", "        if (running == 0)\n            return 0;\n", ""),
    ("spin: threads in line for the CPU ignored", "&& lkl_host_pri_hook(td, LKL_PRI_ROLE_QUEUED))", "&& lkl_host_pri_hook(td, LKL_PRI_ROLE_QUEUED) && 0)"),
    ("spin: threads in line end every spin anew", "lkl_host_pri_hook(td, LKL_PRI_ROLE_QUEUED))\n            break;", "lkl_host_pri_hook(td, LKL_PRI_ROLE_QUEUED))\n            return 0;"),
    ("spin: a running holder is not enough", "        if (running > 0)\n            unknown = 0;\n        else if", "        if"),
    ("spin: one look without an owner ends it", "#define SPIN_UNKNOWN 4u", "#define SPIN_UNKNOWN 1u"),
    ("spin: long waits spin every time", "    __atomic_store_n(skip, (u8)((1u << n) - 1u), __ATOMIC_RELAXED);\n", ""),
    ("spin: long waits are never tried again", "__atomic_store_n(skip, (u8)(n - 1u), __ATOMIC_RELAXED);", "(void)0;"),
    ("spin: a success is forgotten", "                __atomic_store_n(misses, 0, __ATOMIC_RELAXED);", "                (void)0;"),
    ("spin: a kick is not seen", "sizeof(m.word);\n", "sizeof(m.word);\n#define fast_quiet(a, b) 1\n"),
    ("spin: reads beyond the page", "!pi && (uaddr & 4095u) <= 4096u - sizeof(m) ?", "!pi ?"),
    ("spin: brief timeouts spin", "*brief = relative &&", "*brief = 0 &&"),
    ("spin: an absolute time taken for a brief one", "*brief = relative &&", "*brief ="),
    ("spin: PI lock with sleepers", "            if (m.word & FUTEX_WAITERS_BIT)", "            if (0)"),
    ("spin: PI lock not tried", "            (void)fast_futex_spin(td, kt, ia32", "            if (0) (void)fast_futex_spin(td, kt, ia32"),
    ("spin: PI entry not quiet", "        if (fast_quiet(td, kt))\n            (void)fast_futex_spin", "        (void)fast_futex_spin"),
    # ---- the lease-free sched_yield ----
    ("yield: futex table state not checked", "    struct yield_ctx c;\n    u32 *inflight;\n    int r;\n\n    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX))\n        return VF_NORMAL;\n", "    struct yield_ctx c;\n    u32 *inflight;\n    int r;\n\n"),
    ("yield: no ktask/handle check", "    if (kt == NULL || kt->handle == NULL || (!ia32 && (regs->orig_rax >> 32 || kt->ia32_process)))\n        return VF_NORMAL;\n    FFXS(yield_attempts);", "    if (kt == NULL || (!ia32 && (regs->orig_rax >> 32 || kt->ia32_process)))\n        return VF_NORMAL;\n    FFXS(yield_attempts);"),
    ("yield: 64-bit number accepted", "(!ia32 && (regs->orig_rax >> 32 || kt->ia32_process)))\n        return VF_NORMAL;\n    FFXS(yield_attempts);", "(!ia32 && kt->ia32_process))\n        return VF_NORMAL;\n    FFXS(yield_attempts);"),
    ("yield: 32-bit process accepted on the 64-bit entry", "(!ia32 && (regs->orig_rax >> 32 || kt->ia32_process)))\n        return VF_NORMAL;\n    FFXS(yield_attempts);", "(!ia32 && regs->orig_rax >> 32))\n        return VF_NORMAL;\n    FFXS(yield_attempts);"),
    ("yield: native gates dropped", "FA_FUTEX) || !fast_quiet(td, kt)) {     /* Dekker with quiesce, as above */\n        fast_leave(inflight);\n        FFXS(yield_refused);", "FA_FUTEX)) {     /* Dekker with quiesce, as above */\n        fast_leave(inflight);\n        FFXS(yield_refused);"),
    ("yield: inflight leak on native refusal", "FA_FUTEX) || !fast_quiet(td, kt)) {     /* Dekker with quiesce, as above */\n        fast_leave(inflight);\n        FFXS(yield_refused);", "FA_FUTEX) || !fast_quiet(td, kt)) {     /* Dekker with quiesce, as above */\n        FFXS(yield_refused);"),
    ("yield: due user-time tick ignored before the gate", "    if (vec_user_time_due(td, kt)) {\n        fast_leave(inflight);\n        FFXS(yield_refused);", "    if (0) {\n        fast_leave(inflight);\n        FFXS(yield_refused);"),
    ("yield: inflight leak on a due tick", "    if (vec_user_time_due(td, kt)) {\n        fast_leave(inflight);\n        FFXS(yield_refused);", "    if (vec_user_time_due(td, kt)) {\n        FFXS(yield_refused);"),
    ("yield: inflight held past the frame", "    r = lkl_host_entry_run(&e, yield_frame, &c);\n    fast_leave(inflight);", "    r = lkl_host_entry_run(&e, yield_frame, &c);"),
    ("yield: kernel gate not asked", "    c->rc = lkl_external_task_fast_yield(c->task);", "    c->rc = FFX_OK;"),
    ("yield: kernel verdict ignored", "    if (c.rc != FFX_OK) {\n        if (c.rc == FFX_BUSY)", "    if (0) {\n        if (c.rc == FFX_BUSY)"),
    ("yield: busy not counted apart", "        if (c.rc == FFX_BUSY)\n            FFXS(yield_busy);", "        if (0)\n            FFXS(yield_busy);"),
    ("yield: post-gate quiet / time recheck dropped", "    if (!fast_quiet(td, kt) || vec_user_time_due(td, kt)) {      /* a kick / signal / kill arrived, or native time is due: the ordinary entry sees it first */\n        FFXS(yield_refused);", "    if (0) {      /* a kick / signal / kill arrived, or native time is due: the ordinary entry sees it first */\n        FFXS(yield_refused);"),
    ("yield: result not 0", "    regs->rax = 0;\n    FFXS(yield_hits);", "    FFXS(yield_hits);"),
    ("yield: hits not counted", "    FFXS(yield_hits);\n", ""),
    ("yield: attempts not counted", "    FFXS(yield_attempts);\n", ""),
    ("yield: DEAD mapped to normal", "        FFXS(yield_refused);\n        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "        FFXS(yield_refused);\n        return VF_NORMAL;"),
    ("yield: EXIT mapped to DEAD", "        FFXS(yield_refused);\n        return r == LKL_HOST_ENTRY_DEAD ? VF_DEAD : VF_NORMAL;", "        FFXS(yield_refused);\n        return VF_DEAD;"),
    ("yield: i386 number not mapped", "    case LKL_IA32_NR_SCHED_YIELD: nr = LKL_NR_SCHED_YIELD; break;\n", ""),
    ("yield: not dispatched", "        if (nr == LKL_NR_SCHED_YIELD)\n            return fast_yield(td, kt, regs, ia32);\n", ""),
]


def main():
    base = open(SRC).read()
    both = base.replace("    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME))\n        return VF_NORMAL;\n", "", 1).replace("if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_TIME) || !fast_quiet(td, kt)) {", "if (!fast_quiet(td, kt)) {", 1)
    both_ident = base.replace("    if (ii < 0 || !(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT))\n        return VF_NORMAL;", "    if (ii < 0)\n        return VF_NORMAL;", 1).replace("if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_IDENT) || !fast_quiet(td, kt)) {", "if (!fast_quiet(td, kt)) {", 1)
    both_futex = base.replace("    if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX))\n        return VF_NORMAL;\n", "", 1).replace("if (!(__atomic_load_n(&fast_alive, __ATOMIC_SEQ_CST) & FA_FUTEX) || !fast_quiet(td, kt)) {", "if (!fast_quiet(td, kt)) {", 1)
    assert all(s != base for s in (both, both_ident, both_futex))
    close_admission = "__atomic_store_n(&fast_alive, 0, __ATOMIC_SEQ_CST);"
    assert base.count(close_admission) == 2
    keep_alive = base.replace(close_admission, "(void)0;")

    # Every mutant is an independent compile + run in its own temp dir: they run on a thread pool (the serial sum, 85+ compiles plus a 60 s timeout for each mutant that
    # hangs instead of failing, overran the suite's 360 s per-task cap once the futex mutants were added).  Results keep the table order.
    def build_run(src_text):
        with tempfile.TemporaryDirectory() as d:
            vec = os.path.join(d, "vec")
            os.makedirs(vec)
            for f in os.listdir(os.path.join(ROOT, "core", "vec")):
                p = os.path.join(ROOT, "core", "vec", f)
                if os.path.isfile(p):
                    shutil.copy(p, vec)
            open(os.path.join(vec, "vec_fast.c"), "w").write(src_text)
            exe = os.path.join(d, "t")
            b = subprocess.run(cc_cmd(src_dir_override=vec, extra=["-w"]) + ["-o", exe], capture_output=True, text=True)
            if b.returncode != 0:
                return "BUILD_FAILED", b.stderr[-300:]
            try:
                r = subprocess.run([exe], capture_output=True, text=True, timeout=MUTANT_TIMEOUT)
                return ("killed" if r.returncode != 0 else "SURVIVED"), ""
            except subprocess.TimeoutExpired:
                return "killed", ""

    def one(item):
        name, old, new = item
        if base.count(old) < 1:
            return {"mutant": name, "status": "PATTERN_NOT_FOUND"}
        st, err = build_run(base.replace(old, new, 1))
        r = {"mutant": name, "status": st}
        if st == "BUILD_FAILED":
            r["stderr"] = err
        return r

    # the two alive-gate checks of each table back each other up (the second is the Dekker re-read): only removing both must be caught
    items = list(M) + [
        ("time table: both alive checks removed", None, both),
        ("identity table: both alive checks removed", None, both_ident),
        ("futex table: both alive checks removed", None, both_futex),
        ("quiesce leaves admission open", None, keep_alive),
    ]

    def run_item(item):
        if item[1] is None:
            st, _ = build_run(item[2])
            return {"mutant": item[0], "status": "killed" if st == "killed" else "SURVIVED"}
        return one(item)

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(os.cpu_count() or 4, 8)) as ex:
        res = list(ex.map(run_item, items))
    surv = sum(1 for r in res if r["status"] != "killed")
    json.dump({"mutants": res, "survivors": surv}, open(os.path.join(OUT, "mutation.json"), "w"), indent=1)
    for r in res:
        print(r["status"], "-", r["mutant"])
    print("survivors:", surv)
    return 1 if surv else 0


if __name__ == "__main__":
    os.makedirs(OUT, exist_ok=True)
    sys.exit(main())
