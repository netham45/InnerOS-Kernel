#!/usr/bin/env python3
"""Rank where a whole PS5/LKL boot spends its time from `lkl_acct` records.

The supervisor (src/lkl/acct.c, contract in include/lkl_acct.h) prints cheap
cumulative TSC counters as one `lkl_acct` JSON line every 30 s and at
runtime_stop, plus an `lkl_acct_sys` line with the top syscalls.  Values are
cycles/u (u = 1024 by default) and cumulative since boot.  This tool

  1. partitions guest-thread time into categories (4 event kinds x 6 phases,
     guest native execution, runner-local translation) and ranks them,
  2. summarises the LKL CPU lease (held time per holder kind, contention,
     waiter histogram),
  3. summarises lifecycle intervals (spawn/fork/exec/exit/reap, kernel side),
  4. ranks the top syscalls and, separately, ranks them with the in-LKL time
     of syscalls that normally BLOCK removed (a thread asleep in futex or
     epoll_wait is not slowness),
  5. with --series, shows per-interval deltas between periodic records,
  6. ends with a verdict: top categories of non-blocking guest-thread time.

Lines may be prefixed (`[123 ms] lklfb-ubuntu-init: RUNTIME {json}`); records
split over several parts are joined by (seq, point); unparsable or truncated
lkl_acct lines are skipped and counted.  The LAST runtime_stop record is the
whole-boot total (falling back to the last periodic record, with a warning).
`wall_ms` of the record is taken as milliseconds since runtime start; if it
is absent the `[N ms]` log prefix delta from the first record is used.
Missing fields count as 0 and print as n/a.  Python 3 standard library only.

usage: analyze-boot-budget.py LOG [LOG ...] [--series] [--json]
                              [--no-adjust] [--top N] [--tsc-hz HZ]
                              [--wall-ms MS]
"""
import argparse
import json
import re
import sys

KINDS = (("sys", "syscall"), ("flt", "fault"), ("ftc", "fetch"), ("oth", "other"))
PHASES = (
    ("tp", "trap->publish"),
    ("pc", "publish->claim"),
    ("cl", "claim->lease"),
    ("lk", "in-LKL"),
    ("lr", "LKL->reply"),
    ("rr", "reply->resume"),
)
RUN_MEMO = (
    ("cp", "copy-in/out servicing"),
    ("pr", "projection ops"),
    ("mm", "other memory ops"),
)
LEASE_KINDS = ("syscall", "fault", "ext_other", "irq", "kthread", "idle")
# Sub-steps of a syscall lease hold (kernel patch 0304), in hold order.
STEP_NAMES = (
    ("bind", "lease acquired -> task bound/switched to"),
    ("import", "-> xstate + register image imported"),
    ("enter", "-> syscall body entered (seccomp/audit/hooks)"),
    ("body", "syscall body"),
    ("export", "body returned -> signals/xstate exported, uaccess reset"),
    ("release", "-> unbind etc., just before lease release"),
)
SWITCH_PATHS = (("same", "task already current: no switch"),
                ("jump", "schedule() on the calling thread (setjmp'd frame)"),
                ("fiber", "current is a fiber (idle): fiber switch"))
STEP_CLASSES = (("s", "short body (<65536 cyc)"), ("l", "long body"))
WAIT_BUCKETS = ("0", "1", "2", "3-4", "5-8", "9-16", "17-32", "33+")
LIFE = (
    ("spawn", "spawn (runner birth)"),
    ("fork", "fork (supervisor)"),
    ("exec", "exec (supervisor)"),
    ("exit", "exit (supervisor)"),
    ("reap", "reap (supervisor)"),
    ("kexec", "kernel exec-replace"),
    ("kimg", "kernel exec-image-load"),
    ("kexit", "kernel do_exit"),
    ("kmm", "kernel exit_mmap"),
)
DEFAULT_U = 1024
SYS_PHASE_LK = "syscall.lk"

HINTS = {
    "tp": "runner transport: state save / publish cost in the runner trampoline",
    "pc": "supervisor wake latency: publish->claim queueing, owner/worker wake",
    "cl": "lease contention / driver handoff: claim->lease wait, task bind",
    "lk": "kernel work inside LKL for this event kind (see top syscalls)",
    "lr": "post-LKL work: unbind, projection flush, xstate/cpu publish",
    "rr": "runner transport: reply->resume wake latency of the runner",
    "guest": "guest native execution: translator code quality (or real compute)",
    "xl": "runner-local translation: resolve/translate cost",
}

# x86-64 syscall names.
_SYS = (
    "read write open close stat fstat lstat poll lseek mmap mprotect munmap brk "
    "rt_sigaction rt_sigprocmask rt_sigreturn ioctl pread64 pwrite64 readv writev "
    "access pipe select sched_yield mremap msync mincore madvise shmget shmat "
    "shmctl dup dup2 pause nanosleep getitimer alarm setitimer getpid sendfile "
    "socket connect accept sendto recvfrom sendmsg recvmsg shutdown bind listen "
    "getsockname getpeername socketpair setsockopt getsockopt clone fork vfork "
    "execve exit wait4 kill uname semget semop semctl shmdt msgget msgsnd msgrcv "
    "msgctl fcntl flock fsync fdatasync truncate ftruncate getdents getcwd chdir "
    "fchdir rename mkdir rmdir creat link unlink symlink readlink chmod fchmod "
    "chown fchown lchown umask gettimeofday getrlimit getrusage sysinfo times "
    "ptrace getuid syslog getgid setuid setgid geteuid getegid setpgid getppid "
    "getpgrp setsid setreuid setregid getgroups setgroups setresuid getresuid "
    "setresgid getresgid getpgid setfsuid setfsgid getsid capget capset "
    "rt_sigpending rt_sigtimedwait rt_sigqueueinfo rt_sigsuspend sigaltstack "
    "utime mknod uselib personality ustat statfs fstatfs sysfs getpriority "
    "setpriority sched_setparam sched_getparam sched_setscheduler "
    "sched_getscheduler sched_get_priority_max sched_get_priority_min "
    "sched_rr_get_interval mlock munlock mlockall munlockall vhangup modify_ldt "
    "pivot_root _sysctl prctl arch_prctl adjtimex setrlimit chroot sync acct "
    "settimeofday mount umount2 swapon swapoff reboot sethostname setdomainname "
    "iopl ioperm create_module init_module delete_module get_kernel_syms "
    "query_module quotactl nfsservctl getpmsg putpmsg afs_syscall tuxcall "
    "security gettid readahead setxattr lsetxattr fsetxattr getxattr lgetxattr "
    "fgetxattr listxattr llistxattr flistxattr removexattr lremovexattr "
    "fremovexattr tkill time futex sched_setaffinity sched_getaffinity "
    "set_thread_area io_setup io_destroy io_getevents io_submit io_cancel "
    "get_thread_area lookup_dcookie epoll_create epoll_ctl_old epoll_wait_old "
    "remap_file_pages getdents64 set_tid_address restart_syscall semtimedop "
    "fadvise64 timer_create timer_settime timer_gettime timer_getoverrun "
    "timer_delete clock_settime clock_gettime clock_getres clock_nanosleep "
    "exit_group epoll_wait epoll_ctl tgkill utimes vserver mbind set_mempolicy "
    "get_mempolicy mq_open mq_unlink mq_timedsend mq_timedreceive mq_notify "
    "mq_getsetattr kexec_load waitid add_key request_key keyctl ioprio_set "
    "ioprio_get inotify_init inotify_add_watch inotify_rm_watch migrate_pages "
    "openat mkdirat mknodat fchownat futimesat newfstatat unlinkat renameat "
    "linkat symlinkat readlinkat fchmodat faccessat pselect6 ppoll unshare "
    "set_robust_list get_robust_list splice tee sync_file_range vmsplice "
    "move_pages utimensat epoll_pwait signalfd timerfd_create eventfd fallocate "
    "timerfd_settime timerfd_gettime accept4 signalfd4 eventfd2 epoll_create1 "
    "dup3 pipe2 inotify_init1 preadv pwritev rt_tgsigqueueinfo perf_event_open "
    "recvmmsg fanotify_init fanotify_mark prlimit64 name_to_handle_at "
    "open_by_handle_at clock_adjtime syncfs sendmmsg setns getcpu "
    "process_vm_readv process_vm_writev kcmp finit_module sched_setattr "
    "sched_getattr renameat2 seccomp getrandom memfd_create kexec_file_load bpf "
    "execveat userfaultfd membarrier mlock2 copy_file_range preadv2 pwritev2 "
    "pkey_mprotect pkey_alloc pkey_free statx io_pgetevents rseq"
).split()
SYSCALL_NAMES = {number: name for number, name in enumerate(_SYS)}
SYSCALL_NAMES.update({
    424: "pidfd_send_signal", 425: "io_uring_setup", 426: "io_uring_enter",
    427: "io_uring_register", 428: "open_tree", 429: "move_mount", 430: "fsopen",
    431: "fsconfig", 432: "fsmount", 433: "fspick", 434: "pidfd_open",
    435: "clone3", 436: "close_range", 437: "openat2", 438: "pidfd_getfd",
    439: "faccessat2", 440: "process_madvise", 441: "epoll_pwait2",
    442: "mount_setattr", 443: "quotactl_fd", 444: "landlock_create_ruleset",
    445: "landlock_add_rule", 446: "landlock_restrict_self", 447: "memfd_secret",
    448: "process_mrelease", 449: "futex_waitv",
    450: "set_mempolicy_home_node", 451: "cachestat", 452: "fchmodat2",
})
# Syscalls that normally sleep inside the kernel: their in-LKL time is guest
# sleep, not slowness.  read/recv are deliberately absent (idle fds cannot be
# told apart from busy ones).
BLOCKING = {
    7: "poll", 23: "select", 34: "pause", 35: "nanosleep", 61: "wait4",
    65: "semop", 70: "msgrcv", 128: "rt_sigtimedwait", 130: "rt_sigsuspend",
    202: "futex", 208: "io_getevents", 220: "semtimedop", 230: "clock_nanosleep",
    232: "epoll_wait", 247: "waitid", 270: "pselect6", 271: "ppoll",
    281: "epoll_pwait", 441: "epoll_pwait2", 449: "futex_waitv",
}
BLOCK_NOTE = "(blocking: time is mostly guest sleep)"

JSON_START = re.compile(r'\{\s*"event"\s*:\s*"(lkl_acct(?:_sys)?)"')
MS_PREFIX = re.compile(r"^\s*\[\s*(\d+)\s*ms\]")


def syscall_name(nr):
    return SYSCALL_NAMES.get(nr, "sys_%d" % nr)


def num(value):
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return value


# ----------------------------------------------------------------- parsing --
def parse_text(text, source="<text>"):
    """Return (records, stats).  A record is one assembled lkl_acct dump."""
    decoder = json.JSONDecoder()
    stats = {"source": source, "lines": 0, "acct_lines": 0, "garbage": 0}
    groups = []          # in order of first appearance
    open_groups = {}     # (seq, point) -> group
    first_ms = None
    for lineno, line in enumerate(text.splitlines(), 1):
        stats["lines"] += 1
        match = JSON_START.search(line)
        if not match:
            if '"lkl_acct' in line:
                stats["garbage"] += 1   # mangled/split before the event key
            continue
        stats["acct_lines"] += 1
        try:
            obj, _ = decoder.raw_decode(line, match.start())
        except ValueError:
            stats["garbage"] += 1
            continue
        if not isinstance(obj, dict):
            stats["garbage"] += 1
            continue
        ms_match = MS_PREFIX.match(line)
        ms = int(ms_match.group(1)) if ms_match else None
        if ms is not None and first_ms is None:
            first_ms = ms
        key = (obj.get("seq"), obj.get("point"))
        is_sys = obj["event"] == "lkl_acct_sys"
        part = num(obj.get("part"))
        part = int(part) if part is not None else 1
        group = open_groups.get(key)
        if group is not None and ((is_sys and group["sys"] is not None)
                                  or (not is_sys and part in group["parts"])):
            group = None        # same seq again: a new boot or a duplicate
        if group is None:
            group = {"seq": key[0], "point": key[1], "parts": {}, "sys": None,
                     "expected": 1, "line": lineno, "ms": ms}
            open_groups[key] = group
            groups.append(group)
        if is_sys:
            group["sys"] = obj
        else:
            group["parts"][part] = obj
            parts = num(obj.get("parts"))
            if parts is not None:
                group["expected"] = max(group["expected"], int(parts))
        if ms is not None:
            group["ms"] = ms
    records = [assemble(group, first_ms) for group in groups]
    return records, stats


def assemble(group, first_ms):
    merged = {}
    for part in sorted(group["parts"]):
        for key, value in group["parts"][part].items():
            if key in ("event", "part", "parts"):
                continue
            merged.setdefault(key, value)
    return {
        "seq": group["seq"],
        "point": group["point"],
        "merged": merged,
        "sys": group["sys"],
        "parts_seen": len(group["parts"]),
        "parts_expected": group["expected"],
        "incomplete": len(group["parts"]) < group["expected"],
        "has_main": bool(group["parts"]),
        "line": group["line"],
        "log_ms": (group["ms"] - first_ms
                   if group["ms"] is not None and first_ms is not None else None),
    }


# --------------------------------------------------------------- analysis ---
def record_u(record):
    u = num(record["merged"].get("u"))
    return u if u else DEFAULT_U


def collect_categories(record):
    """Return (categories, memo).  cycles are real TSC cycles; missing fields
    become 0 with missing=True."""
    merged = record["merged"]
    u = record_u(record)
    ev = merged.get("ev") if isinstance(merged.get("ev"), dict) else {}
    run = merged.get("run") if isinstance(merged.get("run"), dict) else {}
    cats = []
    for key, kind in KINDS:
        arr = ev.get(key) if isinstance(ev.get(key), list) else None
        count = num(arr[0]) if arr and len(arr) > 0 else None
        for index, (pkey, plabel) in enumerate(PHASES, 1):
            value = num(arr[index]) if arr and len(arr) > index else None
            cats.append({
                "id": "%s.%s" % (kind, pkey), "kind": kind, "phase": pkey,
                "label": "%s %s" % (kind, plabel),
                "cycles": (value or 0) * u,
                "count": count or 0,
                "count_known": count is not None,
                "missing": value is None,
            })
    guest = num(run.get("guest"))
    cats.append({"id": "guest", "kind": "run", "phase": "guest",
                 "label": "guest native execution", "cycles": (guest or 0) * u,
                 "count": 0, "count_known": False, "missing": guest is None})
    xl = run.get("xl") if isinstance(run.get("xl"), list) else None
    xl_count = num(xl[0]) if xl and len(xl) > 0 else None
    xl_value = num(xl[1]) if xl and len(xl) > 1 else None
    cats.append({"id": "xl", "kind": "run", "phase": "xl",
                 "label": "runner-local translation",
                 "cycles": (xl_value or 0) * u, "count": xl_count or 0,
                 "count_known": xl_count is not None,
                 "missing": xl_value is None})
    memo = []
    for key, label in RUN_MEMO:
        arr = run.get(key) if isinstance(run.get(key), list) else None
        count = num(arr[0]) if arr and len(arr) > 0 else None
        value = num(arr[1]) if arr and len(arr) > 1 else None
        memo.append({"id": "memo." + key, "label": label,
                     "cycles": (value or 0) * u, "count": count or 0,
                     "count_known": count is not None, "missing": value is None})
    return cats, memo


def syscall_rows(sys_record, fallback_u):
    """Rows from an lkl_acct_sys record: cycles are real cycles."""
    if not sys_record:
        return []
    u = num(sys_record.get("u")) or fallback_u
    rows = []
    top = sys_record.get("top")
    for entry in top if isinstance(top, list) else []:
        if not isinstance(entry, list) or len(entry) < 5:
            continue
        values = [num(v) for v in entry[:5]]
        if any(v is None for v in values):
            continue
        nr, count, cl, lk, lr = values
        rows.append({"nr": int(nr), "name": syscall_name(int(nr)),
                     "count": count, "cl": cl * u, "lk": lk * u, "lr": lr * u,
                     "total": (cl + lk + lr) * u,
                     "blocking": int(nr) in BLOCKING})
    return rows


def blocking_lk(rows):
    return sum(r["lk"] for r in rows if r["blocking"])


def apply_adjustment(cats, rows, adjust=True):
    """Set cat['adj'] (cycles after removing blocking in-LKL time)."""
    removed = blocking_lk(rows) if adjust else 0
    for cat in cats:
        cat["adj"] = cat["cycles"]
    target = next(c for c in cats if c["id"] == SYS_PHASE_LK)
    removed = min(removed, target["cycles"])
    target["adj"] = target["cycles"] - removed
    return removed


def per(value, denom):
    return value / denom if denom else None


def build_report(record, wall_s, hz, adjust=True, top=12, source=""):
    merged = record["merged"]
    u = record_u(record)
    cats, memo = collect_categories(record)
    rows = syscall_rows(record["sys"], u)
    removed = apply_adjustment(cats, rows, adjust)
    total = sum(c["cycles"] for c in cats)
    adj_total = sum(c["adj"] for c in cats)
    capacity = wall_s * hz if wall_s and hz else None

    def seconds(c):
        return c / hz if hz else None

    def enrich(c, base):
        c["seconds"] = seconds(c["cycles"])
        c["pct"] = per(c["cycles"] * 100.0, base)
        c["thr_eq"] = per(c["seconds"], wall_s) if c["seconds"] is not None else None
        c["pct_wall"] = per(c["cycles"] * 100.0, capacity)
        c["mean_cycles"] = per(c["cycles"], c["count"])
        c["mean_us"] = (per(c["mean_cycles"] * 1e6, hz)
                        if c["mean_cycles"] is not None and hz else None)
        c["adj_pct"] = per(c.get("adj", 0) * 100.0, adj_total)
        return c

    for cat in cats:
        enrich(cat, total)
    for cat in memo:
        enrich(cat, total)
    ranked = sorted(cats, key=lambda c: (-c["cycles"], c["id"]))

    lease_src = merged.get("lease") if isinstance(merged.get("lease"), dict) else {}
    lease = lease_report(lease_src, u, wall_s, hz)
    steps = steps_report(merged.get("st") if isinstance(merged.get("st"), dict)
                         else {}, u, hz)
    switch = switch_report(merged.get("sw") if isinstance(merged.get("sw"), dict)
                           else {}, u, hz)
    jsplit = (merged.get("sw") or {}).get("j") if isinstance(merged.get("sw"), dict) else None
    jsplit = jsplit if isinstance(jsplit, list) and len(jsplit) >= 4 else []
    clock = merged.get("ck") if isinstance(merged.get("ck"), list) else []
    life = life_report(merged.get("life") if isinstance(merged.get("life"), dict)
                       else {}, u, wall_s, hz)

    sys_total = sum(c["cycles"] for c in cats if c["kind"] == "syscall"
                    and c["phase"] in ("cl", "lk", "lr"))
    sys_rows = []
    for row in rows:
        entry = dict(row)
        entry["seconds"] = seconds(row["total"])
        entry["mean_us"] = (per(row["total"] * 1e6 / hz, row["count"])
                            if hz and row["count"] else None)
        entry["pct"] = per(row["total"] * 100.0, total)
        entry["pct_of_syscall_supervisor"] = per(row["total"] * 100.0, sys_total)
        adj = row["total"] - (row["lk"] if row["blocking"] else 0)
        entry["adj_total"] = adj
        entry["adj_pct"] = per(adj * 100.0, adj_total)
        entry["adj_mean_us"] = (per(adj * 1e6 / hz, row["count"])
                                if hz and row["count"] else None)
        sys_rows.append(entry)
    by_total = sorted(sys_rows, key=lambda r: (-r["total"], r["nr"]))[:top]
    by_adj = sorted(sys_rows, key=lambda r: (-r["adj_total"], r["nr"]))[:top]

    verdict = []
    for cat in sorted(cats, key=lambda c: (-c["adj"], c["id"]))[:5]:
        phase = cat["phase"]
        verdict.append({
            "id": cat["id"], "label": cat["label"], "adj_pct": cat["adj_pct"],
            "cycles": cat["adj"], "hint": HINTS.get(phase, ""),
        })
    return {
        "source": source,
        "record": {"point": record["point"], "seq": record["seq"],
                   "wall_ms": num(merged.get("wall_ms")),
                   "wall_s": wall_s, "tsc_hz": hz or None, "u": u,
                   "parts_seen": record["parts_seen"],
                   "parts_expected": record["parts_expected"],
                   "incomplete": record["incomplete"],
                   "thr": merged.get("thr") if isinstance(merged.get("thr"), dict)
                   else None},
        "total_cycles": total, "total_seconds": seconds(total),
        "thread_equivalents": per(seconds(total), wall_s) if hz else None,
        "adjusted": {"enabled": bool(adjust), "removed_cycles": removed,
                     "total_cycles": adj_total,
                     "blocking_nrs_seen": sorted(r["nr"] for r in rows
                                                 if r["blocking"]),
                     "syscalls_listed": len(rows)},
        "categories": ranked, "memo": memo,
        "xs": xs_report(record, hz),
        "lease": lease, "steps": steps, "switch": switch, "jump_split": [num(x) for x in jsplit],
        "clock": clock, "life": life,
        "syscalls": by_total, "syscalls_adjusted": by_adj,
        "verdict": verdict,
    }


def xs_report(record, hz):
    """Translator sub-accounting (run.xs): per-block cycle breakdown.  The
    resolve total comes from run.xl; install/other is what is left of it after
    decode, source and publication.  (Direct-stub patches were removed after
    F175; old logs still carry pat/pb/pn, which are ignored.)"""
    merged = record["merged"]
    u = record_u(record)
    run = merged.get("run") if isinstance(merged.get("run"), dict) else {}
    xs = run.get("xs") if isinstance(run.get("xs"), dict) else None
    if xs is None:
        return None
    xl = run.get("xl") if isinstance(run.get("xl"), list) else [0, 0]
    events = num(xl[0]) or 0
    xl_cycles = (num(xl[1]) or 0) * u
    blocks = num(xs.get("blk")) or 0
    out = {"events": events, "blocks": blocks,
           "spec_blocks": num(xs.get("spec")) or 0,
           "alias_ops": num(xs.get("am")) or 0,
           "xl_cycles": xl_cycles}
    for key in ("dec", "src", "pub"):
        out[key + "_cycles"] = (num(xs.get(key)) or 0) * u
    for key in ("ins", "wrk", "als", "stp", "wrp", "prp", "rsm", "tgt",
                "mcr", "mrx", "mvl", "mrw", "mrg", "ipr", "imt", "imp", "iln",
                "icd"):
        out[key + "_cycles"] = (num(xs.get(key)) or 0) * u
    out["trampoline_cycles"] = max(0, xl_cycles - out["stp_cycles"]
                                   - out["wrp_cycles"])
    out["wrapper_cycles"] = max(0, out["wrp_cycles"] - out["wrk_cycles"])
    out["map_calls"] = num(xs.get("mc")) or 0
    ru = run.get("ru") if isinstance(run.get("ru"), dict) else {}
    out["ru"] = ({"n": num(ru.get("n")) or 0, "wall": num(ru.get("wall")) or 0,
                  "cpu": num(ru.get("cpu")) or 0, "nv": num(ru.get("nv")) or 0,
                  "niv": num(ru.get("niv")) or 0,
                  "cpus": [num(v) or 0 for v in ru.get("cpus", [])]}
                 if ru else None)
    img = run.get("img") if isinstance(run.get("img"), dict) else {}
    out["images"] = [[num(v) or 0 for v in row] for row in img.get("b", [])
                     if isinstance(row, list) and len(row) == 3]
    for row in out["images"]:
        row[2] *= u
    oimg = run.get("oimg") if isinstance(run.get("oimg"), dict) else {}
    out["oimg"] = {}
    for key in ("f", "x"):
        rows = [[num(v) or 0 for v in row] for row in oimg.get(key, [])
                if isinstance(row, list) and len(row) == 3]
        for row in rows:
            row[2] *= u
        out["oimg"][key] = rows
    out["install_tail_cycles"] = max(
        0, out["ins_cycles"] - out["ipr_cycles"] - out["imt_cycles"]
        - out["imp_cycles"] - out["iln_cycles"] - out["icd_cycles"])
    out["resume_overhead_cycles"] = max(0, out["rsm_cycles"]
                                        - out["wrk_cycles"])
    out["wrapper_rest_cycles"] = max(0, out["wrapper_cycles"]
                                     - out["prp_cycles"]
                                     - out["resume_overhead_cycles"]
                                     - out["tgt_cycles"])
    out["worker_other_cycles"] = max(
        0, out["wrk_cycles"] - out["dec_cycles"] - out["src_cycles"]
        - out["ins_cycles"] - out["pub_cycles"])
    out["hz"] = hz
    return out


def lease_report(src, u, wall_s, hz):
    capacity = wall_s * hz if wall_s and hz else None
    held = src.get("h") if isinstance(src.get("h"), list) else []
    cycles = src.get("t") if isinstance(src.get("t"), list) else []
    rows = []
    for index, kind in enumerate(LEASE_KINDS):
        holds = num(held[index]) if index < len(held) else None
        value = num(cycles[index]) if index < len(cycles) else None
        c = (value or 0) * u
        rows.append({
            "kind": kind, "holds": holds or 0, "cycles": c,
            "missing": holds is None or value is None,
            "seconds": c / hz if hz else None,
            "pct_wall": per(c * 100.0, capacity),
            "mean_us": per(c * 1e6 / hz, holds) if hz and holds else None,
        })
    gets = num(src.get("gets"))
    waits = num(src.get("waits"))
    wait = num(src.get("wait"))
    maxw = num(src.get("maxw"))
    wait_c = (wait or 0) * u
    hist_src = src.get("wh") if isinstance(src.get("wh"), list) else []
    hist = [num(hist_src[i]) if i < len(hist_src) else None
            for i in range(len(WAIT_BUCKETS))]
    hist_total = sum(h or 0 for h in hist)
    return {
        "kinds": rows,
        "held_total_cycles": sum(r["cycles"] for r in rows),
        "held_total_pct_wall": per(sum(r["cycles"] for r in rows) * 100.0, capacity),
        "gets": gets or 0, "gets_known": gets is not None,
        "waits": waits or 0, "waits_known": waits is not None,
        "wait_cycles": wait_c,
        "wait_seconds": wait_c / hz if hz else None,
        "mean_wait_us": per(wait_c * 1e6 / hz, waits) if hz and waits else None,
        "pct_gets_waited": per((waits or 0) * 100.0, gets),
        "max_waiters": maxw or 0, "maxw_known": maxw is not None,
        "wait_pct_wall": per(wait_c * 100.0, capacity),
        "hist": [{"bucket": WAIT_BUCKETS[i], "count": hist[i] or 0,
                  "known": hist[i] is not None,
                  "pct": per((hist[i] or 0) * 100.0, hist_total)}
                 for i in range(len(WAIT_BUCKETS))],
        "hist_total": hist_total,
    }


def steps_report(src, u, hz):
    """Per-step cycles of the syscall lease hold, split by body class."""
    counts = src.get("n") if isinstance(src.get("n"), list) else []
    classes = []
    for ci, (key, label) in enumerate(STEP_CLASSES):
        count = num(counts[ci]) if ci < len(counts) else None
        arr = src.get(key) if isinstance(src.get(key), list) else []
        cycles = [(num(arr[i]) or 0) * u if i < len(arr) else None
                  for i in range(len(STEP_NAMES))]
        known = [c for c in cycles if c is not None]
        total = sum(known)
        rows = []
        for i, (name, desc) in enumerate(STEP_NAMES):
            c = cycles[i]
            rows.append({
                "step": name, "desc": desc, "cycles": c,
                "seconds": c / hz if c is not None and hz else None,
                "mean_us": (per(c * 1e6 / hz, count)
                            if c is not None and hz and count else None),
                "pct": per(c * 100.0, total) if c is not None else None,
            })
        classes.append({
            "id": key, "label": label, "count": count or 0,
            "known": count is not None and bool(arr),
            "total_cycles": total,
            "total_seconds": total / hz if hz else None,
            "mean_hold_us": (per(total * 1e6 / hz, count)
                             if hz and count else None),
            "steps": rows,
        })
    return classes


def switch_report(src, u, hz):
    """How binds reach their task (switch_to_host_task), per path."""
    rows = []
    for index, (name, desc) in enumerate(SWITCH_PATHS):
        def at(key):
            arr = src.get(key) if isinstance(src.get(key), list) else []
            return num(arr[index]) if index < len(arr) else None
        count = at("n")
        parts = [at("w"), at("s"), at("t")]
        cyc = [(p or 0) * u for p in parts]
        total = sum(cyc)
        rows.append({
            "path": name, "desc": desc, "count": count or 0,
            "known": count is not None,
            "mean_us": [per(c * 1e6 / hz, count) if hz and count else None
                        for c in cyc],
            "mean_total_us": per(total * 1e6 / hz, count) if hz and count else None,
            "seconds": total / hz if hz else None,
        })
    return rows


def life_report(src, u, wall_s, hz):
    rows = []
    for key, label in LIFE:
        arr = src.get(key) if isinstance(src.get(key), list) else None
        count = num(arr[0]) if arr and len(arr) > 0 else None
        value = num(arr[1]) if arr and len(arr) > 1 else None
        c = (value or 0) * u
        rows.append({
            "id": key, "label": label, "count": count or 0, "cycles": c,
            "missing": count is None or value is None,
            "seconds": c / hz if hz else None,
            "mean_ms": per(c * 1e3 / hz, count) if hz and count else None,
            "pct_wall": (per(c * 100.0, wall_s * hz) if wall_s and hz else None),
        })
    return rows


HOLD_EVENTS = re.compile(r'\{\s*"event"\s*:\s*"(lkl_acct_(?:ph|fe|xp|hold_max|run|hold_hist|ext_run|idle|longholds|longhold|longagg|irqs|preempt|preempt_ops|slice|slice_hist|stuck|lease))"')
PHASE_NAMES = ("exit_pre", "exit_mm", "exit_files", "exit_notify",
               "mm_notifier_release", "mm_unmap", "mm_pgtables", "mm_vmas",
               "madv_total", "madv_prep", "madv_zap", "madv_proj",
               "op_project(host)", "op_inval_end(host)", "op_release(host)",
               "op_overlap(host)", "op_attach(host)", "pf_total", "pf_mmfault",
               "pf_populate", "pf_rehome", "pf_lookup", "pf_around", "pf_flush",
               "pf_project(host)", "prefetch_exec", "clone_total", "clone_dupmm",
               "clone_copypte", "clone_anonfork", "filemap_fault", "filemap_ra",
               "clone_notif_start", "clone_notif_end", "clone_hostop",
               "alloc_slow", "alloc_compact", "alloc_reclaim",
               "TRIP block_free refcount 0", "TRIP pte on refcount-0 page",
               "kthread_courtesy (slept for lease waiters)",
               "clone_qalloc (fork quartet alloc)",
               "munmap_total (incl lock; aux=host project calls)",
               "munmap_lock (mmap_write_lock wait)",
               "munmap_gather (prepare_unmap host call, split)",
               "munmap_zap (unmap_vmas + notifier START; aux=pages)",
               "munmap_pgtables (free_pgtables)",
               "munmap_tlbfinish (notifier END, flush, reconcile)",
               "munmap_remove (remove_vma; aux=vmas)",
               "munmap_hostops (host project ops inside one munmap)",
               "reclaim by syscall (aux=syscall nr)",
               "reclaim in fault path",
               "reclaim by kthread",
               "reclaim by other",
               "timer set_next_event (host timer_set_oneshot; aux=delta ns>>10)",
               "timer shutdown (timer_free)",
               "bind from idle fiber: fiber run",
               "bind from idle fiber: handle result (change_owner)",
               "anon fault: vmf_anon_prepare",
               "anon fault: fault_block + rebuild_anon_group (aux=handled)",
               "anon quartet alloc, all callers (aux=zeroed: fault/rebuild)",
               "anon quartet memcg charge x4 + swaprate",
               "anon fault: pte lock .. rmap/lru/set_ptes",
               "anon fault TOTAL (managed mm)",
               # 64..89: fork/exec/exit route (patch 0334)
               "rt_lease_wait (route syscall lease wait; aux=nr)",
               "clone_pre (copy_process start -> copy_mm)",
               "clone_copymm (copy_mm)",
               "clone_mminit (dup_mm: mm_init + ext mm_init)",
               "clone_mmlock (dup_mmap: mmap_write_lock(oldmm))",
               "clone_batchend (dup_mmap: fork_batch_end: reconcile + host flush)",
               "clone_copythread (copy_thread)",
               "clone_ktail (kernel_clone after copy_process)",
               "clone_adopt (post_syscall adopt_task)",
               "child_bind (first bind of TASK_NEW child: wake_up_new_task)",
               "exec_bprm (alloc_bprm: open + bprm_mm_init)",
               "exec_mminit (bprm_mm_init)",
               "exec_strings (count + copy argv/envp)",
               "exec_binprm (bprm_execve: handler search + ELF load)",
               "exec_elfhdr (load_elf_binary entry -> begin_new_exec)",
               "exec_dethread (de_thread)",
               "exec_mmap (exec_mmap incl. old mm mmput)",
               "exec_argpages (setup_new_exec + setup_arg_pages)",
               "exec_elfload (ELF segment mapping loop)",
               "exec_interp (load_elf_interp + set_binfmt + vdso)",
               "exec_tables (create_elf_tables)",
               "exec_finish (finalize_exec + START_THREAD)",
               "exit_tail (do_exit after exit_notify -> dead)",
               "exit_reacq (exiting task: lease re-acquire wait)",
               "exit_post (lkl_ext_user_post_exit)",
               "reap_release (wait_task_zombie: release_task)",
               "att_begin (attach_vmspace: lease acquire wait)",
               "att_notifier (mmu_notifier_get: mm_take_all_locks)",
               "att_stack (prepare_initial_stack)",
               "fault_block: anon_prepare + pte_alloc",
               "fault_block: block_prepare (aux=rehome/stale path ran)",
               "fault_block: folio/pte lock + clear_user_highpage",
               "fault_block: memcg charge",
               "fault_block: pte lock .. block_commit/rmap/lru/set_ptes .. unlock")
# Host fork/exec route steps, enum lkl_acct_fe order (include/lkl_acct.h).
FE_NAMES = (
    "fk_take_lc", "fk_post_lease", "fk_alloc", "fk_prep_parent",
    "fk_thread_create", "fk_pool_claim", "fk_bind_child", "fk_identity",
    "fk_attach", "fk_unbind_child", "fk_start_driver", "fk_ack",
    "fk_parent_resume", "fk_child_resume", "fk_child_kick",
    "fk_child_first_event",
    "sp_prep", "sp_zygote", "sp_exitwatch", "sp_birth_report", "sp_ctlbind",
    "sp_initial_event", "sp_translation", "sp_proj_service",
    "zy_lock", "zy_cmd_reply", "zy_sigbase", "zy_start", "zy_ack",
    "ex_take_lc", "ex_post_lease", "ex_reimage", "ex_release_pin",
    "ex_pool_claim", "ex_bind", "ex_attach", "ex_unbind", "ex_retire",
    "ex_ack", "ex_vfork_rel", "ex_resume", "ex_first_event",
    "pu_reimage_rt", "pu_unmap_queue", "pu_flush", "pu_private",
    "xt_take_lc", "xt_post_lease", "xt_retire", "xt_ack", "xt_vfork_rel",
    "rt_queue_wait", "rt_retire", "rt_kill", "rt_wait_exit", "rt_zygote_reap",
    "rt_finish", "rt_put_pin",
    "rc_destroy", "rc_join",
    "fk_bi_attach_vm", "bi_ranges", "fk_bi_reserve", "fk_bi_stackwin",
    "fk_bi_xstate", "fk_bi_prep", "ex_bi_attach_vm", "ex_bi_reserve",
    "ex_bi_stackwin", "ex_bi_xstate", "ex_bi_prep", "ps_fetch",
    "rt_death_pre", "rt_death_kernel")
# Kernel phase slots used by the route table (short name -> PHASE_NAMES index).
ROUTE_KPH = {
    "exit_pre": 0, "exit_mm": 1, "exit_files": 2, "exit_notify": 3,
    "mm_notifier_release": 4, "mm_unmap": 5, "mm_pgtables": 6, "mm_vmas": 7,
    "op_project": 12, "op_release": 14, "op_attach": 16,
    "prefetch_exec": 25, "clone_total": 26, "clone_dupmm": 27,
    "clone_copypte": 28, "clone_anonfork": 29, "clone_notif_start": 32,
    "clone_notif_end": 33, "clone_hostop": 34, "clone_qalloc": 41,
    "munmap_total": 42,
    "rt_lease_wait": 64, "clone_pre": 65, "clone_copymm": 66,
    "clone_mminit": 67, "clone_mmlock": 68, "clone_batchend": 69,
    "clone_copythread": 70, "clone_ktail": 71, "clone_adopt": 72,
    "child_bind": 73, "exec_bprm": 74, "exec_mminit": 75,
    "exec_strings": 76, "exec_binprm": 77, "exec_elfhdr": 78,
    "exec_dethread": 79, "exec_mmap": 80, "exec_argpages": 81,
    "exec_elfload": 82, "exec_interp": 83, "exec_tables": 84,
    "exec_finish": 85, "exit_tail": 86, "exit_reacq": 87, "exit_post": 88,
    "reap_release": 89, "att_begin": 90, "att_notifier": 91, "att_stack": 92}
# Route rows: ("H", title) group header; ("S", depth, step, source) measured
# step, source "k:<kernel phase>", "h:<host step>" or "l:<lifecycle id>";
# ("D", depth, step, total, [parts]) derived residual = total - sum(parts).
# Step names are the ones used in local://fork-exec-route.md.
ROUTE_SPEC = (
    ("H", "FORK / CLONE (parent clone event)"),
    ("S", 0, "rt_lease_wait", "k:rt_lease_wait"),
    ("S", 0, "clone_total", "k:clone_total"),
    ("S", 1, "clone_pre", "k:clone_pre"),
    ("S", 1, "clone_copymm", "k:clone_copymm"),
    ("S", 2, "clone_mminit", "k:clone_mminit"),
    ("S", 2, "clone_dupmm", "k:clone_dupmm"),
    ("S", 3, "clone_mmlock", "k:clone_mmlock"),
    ("S", 3, "clone_copypte", "k:clone_copypte"),
    ("S", 3, "clone_anonfork", "k:clone_anonfork"),
    ("S", 3, "clone_notif_start", "k:clone_notif_start"),
    ("S", 3, "clone_notif_end", "k:clone_notif_end"),
    ("S", 3, "clone_batchend", "k:clone_batchend"),
    ("S", 4, "clone_hostop (host project ops)", "k:clone_hostop"),
    ("D", 3, "dupmm: vma loop / other",
     "clone_dupmm", ["clone_mmlock", "clone_copypte", "clone_anonfork",
                     "clone_notif_start", "clone_notif_end",
                     "clone_batchend"]),
    ("D", 2, "copymm: other (allocate_mm, memcpy)", "clone_copymm",
     ["clone_mminit", "clone_dupmm"]),
    ("S", 1, "clone_copythread", "k:clone_copythread"),
    ("D", 1, "copy_process: other (task, creds, files, pid...)",
     "clone_total", ["clone_pre", "clone_copymm", "clone_copythread"]),
    ("S", 0, "clone_ktail", "k:clone_ktail"),
    ("S", 0, "clone_adopt", "k:clone_adopt"),
    ("S", 0, "fk_take_lc (lease round trip)", "h:fk_take_lc"),
    ("S", 0, "fk_post_lease (release -> finish start)", "h:fk_post_lease"),
    ("S", 0, "fork (supervisor) [life]", "l:fork"),
    ("S", 1, "fk_alloc", "h:fk_alloc"),
    ("S", 1, "fk_prep_parent", "h:fk_prep_parent"),
    ("S", 1, "fk_thread_create (CLONE_VM)", "h:fk_thread_create"),
    ("S", 1, "fk_pool_claim", "h:fk_pool_claim"),
    ("S", 1, "fk_bind_child", "h:fk_bind_child"),
    ("S", 2, "child_bind (kernel wake_up_new_task..)", "k:child_bind"),
    ("S", 1, "fk_identity", "h:fk_identity"),
    ("S", 1, "fk_attach", "h:fk_attach"),
    ("S", 2, "fk_bi_attach_vm (attach_vmspace)", "h:fk_bi_attach_vm"),
    ("S", 3, "att_begin (lease wait; fork+exec)", "k:att_begin"),
    ("S", 3, "att_notifier (mmu_notifier_get; fork+exec)", "k:att_notifier"),
    ("S", 3, "att_stack (prepare_initial_stack; fork+exec)", "k:att_stack"),
    ("S", 3, "op_attach (host)", "k:op_attach"),
    ("S", 3, "prefetch_exec (host project ops)", "k:prefetch_exec"),
    ("S", 2, "fk_bi_reserve (reserve_native per range)", "h:fk_bi_reserve"),
    ("S", 3, "bi_ranges (guest_worker_native_ranges; fork+exec)",
     "h:bi_ranges"),
    ("S", 2, "fk_bi_stackwin", "h:fk_bi_stackwin"),
    ("S", 2, "fk_bi_xstate", "h:fk_bi_xstate"),
    ("S", 2, "fk_bi_prep (prepare_stopped_state child)", "h:fk_bi_prep"),
    ("S", 3, "ps_fetch (RIP fetch; fork parent+child+exec)", "h:ps_fetch"),
    ("S", 1, "fk_unbind_child", "h:fk_unbind_child"),
    ("S", 1, "fk_start_driver", "h:fk_start_driver"),
    ("S", 1, "fk_ack", "h:fk_ack"),
    ("S", 1, "fk_parent_resume", "h:fk_parent_resume"),
    ("S", 1, "fk_child_resume", "h:fk_child_resume"),
    ("S", 1, "fk_child_kick", "h:fk_child_kick"),
    ("D", 1, "fork: unattributed", "fork",
     ["fk_alloc", "fk_prep_parent", "fk_thread_create", "fk_pool_claim",
      "fk_bind_child", "fk_identity", "fk_attach", "fk_unbind_child",
      "fk_start_driver", "fk_ack", "fk_parent_resume", "fk_child_resume",
      "fk_child_kick"]),
    ("S", 0, "fk_child_first_event (resume -> first trap)",
     "h:fk_child_first_event"),
    ("H", "RUNNER BIRTH (pool refill / spawn)"),
    ("S", 0, "spawn (runner birth) [life]", "l:spawn"),
    ("S", 1, "sp_prep", "h:sp_prep"),
    ("S", 1, "sp_zygote", "h:sp_zygote"),
    ("S", 2, "zy_lock", "h:zy_lock"),
    ("S", 2, "zy_cmd_reply (zygote fork)", "h:zy_cmd_reply"),
    ("S", 2, "zy_sigbase", "h:zy_sigbase"),
    ("S", 2, "zy_start", "h:zy_start"),
    ("S", 2, "zy_ack", "h:zy_ack"),
    ("S", 1, "sp_exitwatch", "h:sp_exitwatch"),
    ("S", 1, "sp_birth_report (runner birth stages)", "h:sp_birth_report"),
    ("S", 1, "sp_ctlbind", "h:sp_ctlbind"),
    ("S", 1, "sp_initial_event", "h:sp_initial_event"),
    ("S", 1, "sp_translation", "h:sp_translation"),
    ("S", 1, "sp_proj_service", "h:sp_proj_service"),
    ("H", "EXEC (execve event)"),
    ("S", 0, "rt_lease_wait (shared with fork/exit)", "k:rt_lease_wait"),
    ("S", 0, "exec kernel image load [kimg]", "l:kimg"),
    ("S", 1, "exec_bprm", "k:exec_bprm"),
    ("S", 2, "exec_mminit", "k:exec_mminit"),
    ("S", 1, "exec_strings", "k:exec_strings"),
    ("S", 1, "exec_binprm", "k:exec_binprm"),
    ("S", 2, "exec_elfhdr", "k:exec_elfhdr"),
    ("S", 2, "kernel exec-replace [kexec]", "l:kexec"),
    ("S", 3, "exec_dethread", "k:exec_dethread"),
    ("S", 3, "exec_mmap", "k:exec_mmap"),
    ("S", 4, "old mm teardown [kmm: exit_mmap, all mms]", "l:kmm"),
    ("S", 2, "exec_argpages", "k:exec_argpages"),
    ("S", 2, "exec_elfload", "k:exec_elfload"),
    ("S", 2, "exec_interp", "k:exec_interp"),
    ("S", 2, "exec_tables", "k:exec_tables"),
    ("S", 2, "exec_finish", "k:exec_finish"),
    ("S", 0, "ex_take_lc (lease round trip)", "h:ex_take_lc"),
    ("S", 0, "ex_post_lease (release -> finish start)", "h:ex_post_lease"),
    ("S", 0, "exec (supervisor) [life]", "l:exec"),
    ("S", 1, "ex_reimage", "h:ex_reimage"),
    ("S", 2, "pu_reimage_rt (runner REIMAGE round trip)", "h:pu_reimage_rt"),
    ("S", 2, "pu_unmap_queue", "h:pu_unmap_queue"),
    ("S", 2, "pu_flush", "h:pu_flush"),
    ("S", 2, "pu_private", "h:pu_private"),
    ("S", 1, "ex_release_pin", "h:ex_release_pin"),
    ("S", 1, "ex_pool_claim (fresh-runner fallback)", "h:ex_pool_claim"),
    ("S", 1, "ex_bind", "h:ex_bind"),
    ("S", 1, "ex_attach", "h:ex_attach"),
    ("S", 2, "ex_bi_attach_vm", "h:ex_bi_attach_vm"),
    ("S", 2, "ex_bi_reserve", "h:ex_bi_reserve"),
    ("S", 2, "ex_bi_stackwin", "h:ex_bi_stackwin"),
    ("S", 2, "ex_bi_xstate", "h:ex_bi_xstate"),
    ("S", 2, "ex_bi_prep", "h:ex_bi_prep"),
    ("S", 1, "ex_unbind", "h:ex_unbind"),
    ("S", 1, "ex_retire (old runner)", "h:ex_retire"),
    ("S", 1, "ex_ack", "h:ex_ack"),
    ("S", 1, "ex_vfork_rel", "h:ex_vfork_rel"),
    ("S", 1, "ex_resume", "h:ex_resume"),
    ("D", 1, "exec: unattributed", "exec",
     ["ex_reimage", "ex_release_pin", "ex_pool_claim", "ex_bind",
      "ex_attach", "ex_unbind", "ex_retire", "ex_ack", "ex_vfork_rel",
      "ex_resume"]),
    ("S", 0, "ex_first_event (resume -> first trap of new image)",
     "h:ex_first_event"),
    ("H", "EXIT / REAP"),
    ("S", 0, "kernel do_exit [kexit]", "l:kexit"),
    ("S", 1, "exit_mm", "k:exit_mm"),
    ("S", 2, "mm_notifier_release", "k:mm_notifier_release"),
    ("S", 2, "mm_unmap", "k:mm_unmap"),
    ("S", 2, "mm_pgtables", "k:mm_pgtables"),
    ("S", 2, "mm_vmas", "k:mm_vmas"),
    ("S", 1, "exit_files", "k:exit_files"),
    ("S", 1, "exit_notify", "k:exit_notify"),
    ("S", 0, "exit_tail (after exit_notify)", "k:exit_tail"),
    ("S", 0, "exit_reacq (lease re-acquire)", "k:exit_reacq"),
    ("S", 0, "exit_post", "k:exit_post"),
    ("S", 0, "xt_take_lc (lease round trip)", "h:xt_take_lc"),
    ("S", 0, "xt_post_lease (release -> owner finish)", "h:xt_post_lease"),
    ("S", 0, "exit (supervisor) [life]", "l:exit"),
    ("S", 1, "xt_retire (enqueue; sync = full retire)", "h:xt_retire"),
    ("S", 1, "xt_ack", "h:xt_ack"),
    ("S", 1, "xt_vfork_rel", "h:xt_vfork_rel"),
    ("S", 0, "reap (supervisor) [life]", "l:reap"),
    ("S", 0, "reap_release (parent wait4: release_task)", "k:reap_release"),
    ("S", 0, "rt_queue_wait (retire queue -> reaper)", "h:rt_queue_wait"),
    ("S", 0, "rt_retire (reaper: native kill + wait + zygote reap)",
     "h:rt_retire"),
    ("S", 1, "rt_kill (EXIT request round trip)", "h:rt_kill"),
    ("S", 1, "rt_wait_exit (runner death, NOTE_EXIT)", "h:rt_wait_exit"),
    ("S", 2, "rt_death_pre (kill -> runner's last stamp)", "h:rt_death_pre"),
    ("S", 2, "rt_death_kernel (runner SYS_exit -> NOTE_EXIT)",
     "h:rt_death_kernel"),
    ("S", 1, "rt_zygote_reap", "h:rt_zygote_reap"),
    ("S", 0, "rt_finish", "h:rt_finish"),
    ("S", 0, "rt_put_pin (lease round trip)", "h:rt_put_pin"),
    ("S", 0, "rc_destroy (owner: destroy_worker)", "h:rc_destroy"),
    ("S", 0, "rc_join (owner: pthread_join driver)", "h:rc_join"),
)


def route_values(hp, life, hz):
    """{source: (count, seconds)} for every measured route step."""
    u = hp["u"]
    val = {}
    for row in hp.get("ph", []):
        ph, count, wall_u = row[0], row[1], row[2]
        for name, idx in ROUTE_KPH.items():
            if idx == ph:
                val["k:" + name] = (count, wall_u * u / hz)
    for row in hp.get("fe", []):
        fid, count, cyc_u = row[:3]
        if fid < len(FE_NAMES):
            val["h:" + FE_NAMES[fid]] = (count, cyc_u * u / hz)
    for item in life or []:
        if not item["missing"]:
            val["l:" + item["id"]] = (item["count"], item["seconds"] or 0.0)
    return val


COLD_BASE = len(FE_NAMES)          # first PS5_COLD_PROFILE id (lkl_acct.h)
COLD_KINDS = ("syscall", "fault", "fetch", "other")


def render_cold_profile(hp, hz, images=None):
    """(7d) per-image events by kind and age since the image's resume, for
    fork-child images and exec images separately (+ images by origin)."""
    rows = {int(r[0]): (r[1], r[2] * hp["u"]) for r in hp.get("fe", [])
            if r[0] >= COLD_BASE}
    if not rows or not hz:
        return []
    edges = ["<%.2f" % (2 ** 20 / hz * 1e3)] + [
        "%.1f-%.1f" % (2 ** (19 + b) / hz * 1e3, 2 ** (20 + b) / hz * 1e3)
        for b in range(1, 7)] + [">=%.0f" % (2 ** 26 / hz * 1e3)]
    out = []
    for name, base in (("FORK-CHILD images", COLD_BASE),
                       ("EXEC images", COLD_BASE + 48)):
        out.append("(7d) cold-start event profile, %s (PS5_COLD_PROFILE): "
                   "events by age since the image's resume [ms]; count, mean "
                   "event us (trap -> reply)" % name)
        head = ["age ms"]
        for kind in COLD_KINDS:
            head += [kind + " n", kind + " us"]
        head += ["fetch !present n", "us", "fetch prot n", "us"]
        table = []
        for b in range(8):
            row = [edges[b]]
            for k in range(4):
                n, cyc = rows.get(base + k * 8 + b, (0, 0))
                row += [f_num(n, ".0f"),
                        f_num(cyc / n / hz * 1e6, ".0f") if n else "-"]
            for sub in (base + 32, base + 40):
                n, cyc = rows.get(sub + b, (0, 0))
                row += [f_num(n, ".0f"),
                        f_num(cyc / n / hz * 1e6, ".0f") if n else "-"]
            table.append(row)
        out.extend(render_table(head, table, left=(0,)))
        tot = {k: sum(rows.get(base + k * 8 + b, (0, 0))[1]
                      for b in range(8)) / hz for k in range(4)}
        out.append("total event time per kind (s): " + "  ".join(
            "%s=%.2f" % (COLD_KINDS[k], tot[k]) for k in range(4)))
        out.append("")
    if images:
        labels = ["<256", "<1k", "<2k", "<4k", "<8k", "<16k", "<32k", ">=32k"]
        for key, name in (("f", "fork-child"), ("x", "exec")):
            data = images.get(key) or []
            trows, tc = [], sum(r[2] for r in data) or 1
            for label, row in zip(labels, data):
                if len(row) == 3 and row[0]:
                    n, blocks, cyc = row
                    trows.append([label, f_num(n, ".0f"),
                                  f_num(blocks / n, ".0f"),
                                  f_num(cyc / n / hz * 1e3, ".1f"),
                                  f_num(cyc / hz, ".2f"),
                                  f_num(100.0 * cyc / tc, ".1f")])
            if trows:
                out.append("per-image translation, %s images (stop+wrapper):"
                           % name)
                out.extend(render_table(
                    ["blocks/image", "images", "mean blocks", "mean ms",
                     "total s", "% of origin"], trows, left=(0,)))
                out.append("")
    return out


def render_fork_exec_route(hp, life, hz):
    """'fork/exec route' section: per-step count, total and mean for every
    stamped step of the fork, spawn, exec and exit/reap routes."""
    out = []
    if not hp or not hz or not (hp.get("fe") or hp.get("ph")):
        return out
    val = route_values(hp, life, hz)
    out.append("(7c) fork/exec route (point=%s): per-step count, total, mean "
               "[k = kernel phase under the lease (patches 0314/0318/0334), "
               "h = supervisor/host step, l = lifecycle interval]; nested "
               "rows are inside their parent row; step names match "
               "local://fork-exec-route.md" % hp["point"])
    headers = ["step", "src", "count", "total s", "mean ms"]
    rows = []
    seen = False
    for item in ROUTE_SPEC:
        if item[0] == "H":
            if rows and rows[-1][0] != "":
                rows.append(["", "", "", "", ""])
            rows.append([item[1].upper(), "", "", "", ""])
            continue
        pad = "  " * item[1]
        if item[0] == "S":
            src = item[3]
            if src not in val:
                rows.append([pad + item[2], src[0], "-", "-", "-"])
                continue
            count, secs = val[src]
            seen = True
            rows.append([pad + item[2], src[0], str(int(count)),
                         f_num(secs, ".3f"),
                         f_num(secs * 1e3 / count if count else None, ".3f")])
        else:
            def lookup(name):
                for key in ("k:", "h:", "l:"):
                    if key + name in val:
                        return val[key + name]
                return None
            total = lookup(item[3])
            if total is None:
                rows.append([pad + item[2], "d", "-", "-", "-"])
                continue
            rest = total[1] - sum((lookup(p) or (0, 0.0))[1] for p in item[4])
            rows.append([pad + item[2], "d", str(int(total[0])),
                         f_num(rest, ".3f"),
                         f_num(rest * 1e3 / total[0] if total[0] else None,
                               ".3f")])
    out.extend(render_table(headers, rows, left=(0, 1)))
    if not seen:
        out.append("(no route steps recorded)")
    out.append("")
    return out
SIRQ_NAMES = ("HI", "TIMER", "NET_TX", "NET_RX", "BLOCK", "IRQ_POLL", "TASKLET",
              "SCHED", "HRTIMER", "RCU")
KEY_NAMES = {512: "FAULT/resume entries", 513: "generic ext entries (see sites)",
             514: "kthreads", 515: "idle task",
             516: "syscall/fault entry: BIND", 517: "syscall entry: IMPORT",
             518: "syscall entry: EXPORT (flush etc.)",
             519: "syscall entry: UNBIND/release"}


def parse_hold_profile(text):
    """Kernel lease-hold profile lines (patch 0308) of the last point that has
    them (prefer runtime_stop): phases, hold max, per-key run, hold histogram."""
    decoder = json.JSONDecoder()
    by_point = {}
    for line in text.splitlines():
        match = HOLD_EVENTS.search(line)
        if not match:
            continue
        try:
            obj, _ = decoder.raw_decode(line, match.start())
        except ValueError:
            continue
        if not isinstance(obj, dict):
            continue
        key = (obj.get("point"), obj.get("seq"))
        entry = by_point.setdefault(key, {"ph": [], "fe": [], "run": [],
                                          "hist": {},
                                          "ext_run": [], "base": None,
                                          "max": None, "hz": obj.get("tsc_hz"),
                                          "u": obj.get("u") or DEFAULT_U})
        if obj["event"] == "lkl_acct_ph":
            entry["ph"].extend(obj.get("rows", []))
        elif obj["event"] == "lkl_acct_fe":
            entry["fe"].extend(obj.get("rows", []))
        elif obj["event"] == "lkl_acct_xp":
            entry.setdefault("xp", []).extend(obj.get("rows", []))
        elif obj["event"] == "lkl_acct_preempt_ops":
            entry["preempt_ops"] = obj.get("rows", [])
        elif obj["event"] == "lkl_acct_lease":
            entry["lease_peek"] = obj
        elif obj["event"] == "lkl_acct_stuck":
            entry["stuck"] = obj.get("rows", [])
            entry["stuck_hdr"] = obj
        elif obj["event"] == "lkl_acct_slice":
            entry.setdefault("slice", []).extend(obj.get("rows", []))
        elif obj["event"] == "lkl_acct_slice_hist":
            entry["slice_hist"] = obj
        elif obj["event"] == "lkl_acct_preempt":
            entry["preempt"] = obj
        elif obj["event"] == "lkl_acct_irqs":
            entry["irqs"] = obj
        elif obj["event"] == "lkl_acct_longholds":
            entry["lh_total"] = obj
        elif obj["event"] == "lkl_acct_longhold":
            entry.setdefault("lh", []).append(obj)
        elif obj["event"] == "lkl_acct_longagg":
            entry.setdefault("lh_agg", []).extend(obj.get("rows", []))
        elif obj["event"] == "lkl_acct_idle":
            entry["idle"] = obj
        elif obj["event"] == "lkl_acct_ext_run":
            entry["ext_run"].extend(obj.get("rows", []))
            entry["base"] = obj.get("base")
        elif obj["event"] == "lkl_acct_run":
            entry["run"].extend(obj.get("rows", []))
        elif obj["event"] == "lkl_acct_hold_hist":
            entry["hist"].setdefault(obj.get("kind"), []).extend(obj.get("rows", []))
        else:
            entry["max"] = obj
    if not by_point:
        return None
    stops = [k for k in by_point if k[0] == "runtime_stop"]
    pick = stops[-1] if stops else list(by_point)[-1]
    result = by_point[pick]
    result["point"] = pick[0]
    return result


def choose_record(records):
    """Last runtime_stop (with data) else last periodic; returns (rec, warn)."""
    usable = [r for r in records if r["has_main"]]
    stops = [r for r in usable if r["point"] == "runtime_stop"]
    if stops:
        return stops[-1], []
    periodic = [r for r in usable if r["point"] == "periodic"]
    if periodic:
        return periodic[-1], ["no runtime_stop record: using last periodic record "
                              "(seq %s); totals are partial" % periodic[-1]["seq"]]
    if usable:
        return usable[-1], ["no runtime_stop/periodic record: using last record "
                            "(point=%r)" % usable[-1]["point"]]
    return None, ["no lkl_acct records found"]


def record_wall_ms(record, override=None):
    if override:
        return override, "--wall-ms"
    wall = num(record["merged"].get("wall_ms"))
    if wall:
        return wall, "wall_ms"
    if record["log_ms"]:
        return record["log_ms"], "log prefix delta from first record"
    return None, "unknown"


def render_xlate_profile(hp, hz):
    """(7e) PS5_XLATE_PROFILE: block install / publication cost, warm vs
    first-touching a fresh 4 KiB page (lkl_acct_xp rows, layout in lkl_acct.h)."""
    rows = hp.get("xp") if hp else None
    if not rows or not hz:
        return []
    words = [0] * 48
    for word, value in rows:
        if 0 <= word < 48:
            words[word] += value
    u = hp.get("u") or DEFAULT_U
    names = ("install, warm", "install, fresh page", "publish, warm",
             "publish, fresh page")
    out = ["(7e) block install / publication cost, split by first-touch of a "
           "fresh 4 KiB page (PS5_XLATE_PROFILE); per BLOCK (publication per "
           "batch, divided by its blocks)"]
    table = []
    for cls in range(4):
        n = sum(words[cls * 10:cls * 10 + 10])
        cycles = words[40 + cls] * u
        table.append([names[cls], f_num(n, ".0f"),
                      f_num(cycles / n if n else None, ".0f"),
                      f_num(cycles / n / hz * 1e6 if n else None, ".2f"),
                      f_num(cycles / hz, ".2f")])
    out.extend(render_table(["class", "blocks", "mean cyc", "mean us",
                             "total s"], table, left=(0,)))
    edges = ["<%.2f" % (512 / hz * 1e6)] + [
        "%.2f-%.2f" % (2 ** (8 + b) / hz * 1e6, 2 ** (9 + b) / hz * 1e6)
        for b in range(1, 9)] + [">=%.0f" % (2 ** 17 / hz * 1e6)]
    htable = []
    for b in range(10):
        htable.append([edges[b]] + [f_num(words[c * 10 + b], ".0f")
                                    for c in range(4)])
    out.append("blocks by per-block cost [us]:")
    out.extend(render_table(["us", "install warm", "install fresh",
                             "publish warm", "publish fresh"], htable,
                            left=(0,)))
    fresh_blocks = sum(words[10:20])
    total_blocks = sum(words[0:20]) or 1
    out.append("fresh 4 KiB pages first-written: hot JIT code %d, cold "
               "suffix %d, metadata arena %d, block records %d  "
               "(install blocks that touched one: %.1f%%)"
               % (words[44], words[45], words[46], words[47],
                  100.0 * fresh_blocks / total_blocks))
    out.append("")
    return out


def analyze_log(text, source, args):
    records, stats = parse_text(text, source)
    record, warnings = choose_record(records)
    result = {"source": source, "parse": stats, "warnings": warnings,
              "records": len(records)}
    if record is None:
        result["report"] = None
        result["series"] = []
        return result
    if record["incomplete"]:
        warnings.append("record seq %s is missing parts (%d of %d)"
                        % (record["seq"], record["parts_seen"],
                           record["parts_expected"]))
    wall_ms, wall_src = record_wall_ms(record, args.wall_ms)
    hz = args.tsc_hz or num(record["merged"].get("tsc_hz")) or 0
    if not hz:
        warnings.append("tsc_hz missing: seconds/percent-of-wall are n/a")
    if wall_ms is None:
        warnings.append("wall time unknown: thread-equivalents and %wall are n/a")
    wall_s = wall_ms / 1000.0 if wall_ms else None
    report = build_report(record, wall_s, hz, args.adjust, args.top, source)
    report["record"]["wall_source"] = wall_src
    result["report"] = report
    result["series"] = build_series(records, hz, args.adjust)
    result["hold_profile"] = parse_hold_profile(text)
    return result


def flat_cycles(record):
    cats, _ = collect_categories(record)
    return {c["id"]: c for c in cats}


def build_series(records, fallback_hz, adjust=True):
    """Per-interval deltas between successive periodic records (and the final
    runtime_stop record, if any)."""
    points = [r for r in records if r["has_main"]
              and r["point"] in ("periodic", "runtime_stop")]
    series = []
    prev = None
    prev_ms = 0
    prev_blk = {}
    for record in points:
        merged = record["merged"]
        hz = num(merged.get("tsc_hz")) or fallback_hz
        u = record_u(record)
        cats = flat_cycles(record)
        wall_ms, _ = record_wall_ms(record)
        rows = syscall_rows(record["sys"], u)
        blk = {r["nr"]: r["lk"] for r in rows if r["blocking"]}
        delta = {}
        for cid, cat in cats.items():
            before = prev[cid]["cycles"] if prev else 0
            delta[cid] = max(cat["cycles"] - before, 0)
        if adjust:
            removed = 0
            for nr, value in blk.items():
                removed += max(value - prev_blk.get(nr, 0), 0)
            delta[SYS_PHASE_LK] = max(delta[SYS_PHASE_LK] - removed, 0)
        total = sum(delta.values())
        dt = ((wall_ms - prev_ms) / 1000.0
              if wall_ms is not None and wall_ms > prev_ms else None)
        top = sorted(delta, key=lambda cid: (-delta[cid], cid))[:3]
        series.append({
            "point": record["point"], "seq": record["seq"], "end_ms": wall_ms,
            "interval_s": dt, "total_cycles": total,
            "thread_equivalents": (total / hz / dt) if hz and dt else None,
            "top": [{"id": cid, "label": cats[cid]["label"],
                     "pct": per(delta[cid] * 100.0, total)}
                    for cid in top if delta[cid] > 0],
        })
        prev = cats
        prev_blk = blk
        if wall_ms is not None:
            prev_ms = wall_ms
    return series


# ------------------------------------------------------------- rendering ---
def f_num(value, spec, suffix=""):
    if value is None:
        return "n/a"
    return format(value, spec) + suffix


def render_table(headers, rows, left=(0,)):
    widths = [len(h) for h in headers]
    for row in rows:
        for i, cell in enumerate(row):
            widths[i] = max(widths[i], len(cell))
    lines = []

    def fmt(row):
        out = []
        for i, cell in enumerate(row):
            out.append(cell.ljust(widths[i]) if i in left else cell.rjust(widths[i]))
        return "  ".join(out).rstrip()

    lines.append(fmt(headers))
    lines.append("  ".join("-" * w for w in widths))
    for row in rows:
        lines.append(fmt(row))
    return lines


def render_hold_profile(hp, hz):
    out = []
    if not hp or not hz:
        return out
    u = hp["u"]

    def us(cyc_u, count=1):
        return cyc_u * u * 1e6 / hz / count if count else None

    out.append("(7) lease occupancy by running task (patch 0308, point=%s)"
               % hp["point"])
    if hp["run"]:
        rows = sorted(hp["run"], key=lambda r: -r[2])
        total = sum(r[2] for r in rows) or 1
        table = []
        for key, segs, run_u in rows[:20]:
            name = (KEY_NAMES.get(key) if key >= 512 else syscall_name(key))
            table.append([str(key), name, str(int(segs)),
                          f_num(run_u * u / hz, ".3f"),
                          f_num(run_u * 100.0 / total, ".1f", "%"),
                          f_num(us(run_u, segs), ".1f")])
        out.extend(render_table(["key", "task", "slices", "on-CPU s", "%lease",
                                 "mean slice us"], table, left=(1,)))
        out.append("(on-CPU = lease held while this task ran; sleeps excluded)")
    else:
        out.append("n/a")
    if hp.get("ext_run"):
        out.append("")
        out.append("generic ext entries (key 513) on-CPU by acquirer site; "
                   "addr = lkl_cpu_get%s + delta (resolve with addr2line):"
                   % ("" if hp.get("base") is None else " (0x%x)" % hp["base"]))
        table = []
        for pc, caller, slices, run_u in sorted(hp["ext_run"],
                                                key=lambda r: -r[3])[:12]:
            table.append(["%+d" % pc, "%+d" % caller, str(int(slices)),
                          f_num(run_u * u / hz, ".3f"), f_num(us(run_u, slices), ".1f")])
        out.extend(render_table(["acquirer", "its caller", "slices", "on-CPU s",
                                 "mean us"], table, left=(0, 1)))
    idle = hp.get("idle")
    if idle and idle.get("n"):
        n = idle["n"]
        iu = idle.get("idle_u") or [0] * len(n)
        labels = ("reserved sleeper", "other arrival", "spinner")
        out.append("")
        out.append("lease idle while waiters exist (release -> next acquire); "
                   "barges past an expired reservation: %s" % idle.get("barges"))
        for i, count in enumerate(n):
            out.append("  taken by %-16s %9d times, mean %7s us, total %s s"
                       % (labels[i], count, f_num(us(iu[i], count), ".1f"),
                          f_num(iu[i] * u / hz, ".3f")))
        sp = idle.get("spin")
        if sp and len(sp) >= 6:
            out.append("  spinning: %d spins, %d acquired (%s), %d timed out, "
                       "mean spin %s us; %d releases handed to a spinner, %d "
                       "forced sleeper wakes"
                       % (sp[0], sp[1], f_num(sp[1] * 100.0 / sp[0] if sp[0] else None, ".1f", "%"),
                          sp[2], f_num(us(sp[3], sp[0]), ".1f"), sp[4], sp[5]))
        for who, label in enumerate(labels[:len(n)]):
            rows = sorted([r for r in idle.get("rows", []) if r[0] == who],
                          key=lambda r: r[1])
            if rows:
                out.append("  %-9s " % label.split()[-1] + "  ".join(
                    "<%.0fus:%d" % ((2 ** b) * 1e6 / hz, c) for _, b, c in rows))
    lt = hp.get("lh_total")
    if lt and lt.get("long"):
        out.append("")
        out.append("(8) what ran inside LONG lease holds (>= %d cycles = %.2f ms): "
                   "%d long holds = %.1f s of %.1f s total hold time (%.0f%%)"
                   % (lt["threshold"], lt["threshold"] * 1e3 / hz, lt["long"],
                      lt["long_u"] * u / hz, lt["all_u"] * u / hz,
                      lt["long_u"] * 100.0 / lt["all_u"] if lt["all_u"] else 0))
        agg = sorted(hp.get("lh_agg") or [], key=lambda r: -r[3])
        if agg:
            out.append("on-CPU time inside long holds by (task key, comm):")
            table = []
            for key, comm, slices, run_u in agg[:20]:
                name = (KEY_NAMES.get(key) if key >= 512 else syscall_name(key))
                table.append([str(key), name, comm, str(int(slices)),
                              f_num(run_u * u / hz, ".3f"),
                              f_num(us(run_u, slices), ".0f")])
            out.extend(render_table(["key", "task", "comm", "slices", "on-CPU s",
                                     "mean slice us"], table, left=(1, 2)))
        kinds = ("syscall", "fault", "ext_other", "irq", "kthread", "idle")
        holds = sorted(hp.get("lh") or [], key=lambda o: -o["hold_u"])
        out.append("longest %d holds (breakdown = key:comm on-CPU ms x slices):"
                   % min(len(holds), 10))
        for o in holds[:10]:
            parts = []
            for key, slices, run_u, comm in o["ents"][:6]:
                name = ("key%d" % key if key == 0xffff else
                        (KEY_NAMES.get(key, "k%d" % key).split(" (")[0]
                         if key >= 512 else syscall_name(key)))
                parts.append("%s[%s]=%.1fms x%d" % (name, comm,
                             run_u * u * 1e3 / hz, slices))
            out.append("  %8.1f ms %-9s sw=%-4d %s"
                       % (o["hold_u"] * u * 1e3 / hz,
                          kinds[o["kind"]] if o["kind"] < 6 else o["kind"],
                          o["switches"], "; ".join(parts)))
    out.append("")
    out.append("lease hold duration (per kind; bucket = cycles with b bits):")
    names = ("syscall", "fault", "ext_other", "irq", "kthread", "idle")
    for kind, name in enumerate(names):
        rows = hp["hist"].get(kind) or []
        count = sum(r[1] for r in rows)
        if not count:
            continue
        total_u = sum(r[2] for r in rows)
        out.append("  %-9s %d holds, mean %.1f us, total %.3f s" %
                   (name, count, us(total_u, count), total_u * u / hz))
        # decade-like summary by duration: <10us <100us <1ms <10ms <100ms >=
        edges = (10, 100, 1000, 10000, 100000)
        sums = [[0, 0.0] for _ in range(len(edges) + 1)]
        for b, c, t_u in rows:
            upper_us = (2 ** b) * 1e6 / hz
            index = next((i for i, e in enumerate(edges) if upper_us <= e),
                         len(edges))
            sums[index][0] += c
            sums[index][1] += t_u * u / hz
        labels = ["<10us", "<100us", "<1ms", "<10ms", "<100ms", ">=100ms"]
        out.append("      " + "  ".join("%s: %d (%.3fs)" % (l, s[0], s[1])
                                         for l, s in zip(labels, sums) if s[0]))
    mx = hp.get("max")
    if mx and mx.get("max"):
        key = mx.get("key")
        out.append("longest hold: %.1f us kind=%s task=%s with %s task switches "
                   "inside; %s task switches inside all holds"
                   % (mx["max"] * 1e6 / hz, names[mx["kind"]] if isinstance(mx.get("kind"), int) and mx["kind"] < 6 else mx.get("kind"),
                      KEY_NAMES.get(key) if isinstance(key, int) and key >= 512 else syscall_name(key),
                      mx.get("switches"), mx.get("total_switches")))
    out.append("")
    out.append("(7b) long-holder sub-steps: wall = begin->end, off = switched "
               "out (sleep/lease wait); ran = wall - off")
    rows = []
    for row in hp["ph"]:
        ph, count, wall_u, off_u = row[:4]
        longest = (f_num(row[4] * u * 1e3 / hz, ".2f"), str(int(row[5]))) \
            if len(row) >= 6 else ("", "")
        auxmean = (f_num(row[6] / count, ".1f") if len(row) >= 7 and count
                   else "")
        name = PHASE_NAMES[ph] if ph < len(PHASE_NAMES) else "ph%d" % ph
        ran = max(wall_u - off_u, 0)
        rows.append([name, str(int(count)), f_num(wall_u * u / hz, ".3f"),
                     f_num(off_u * u / hz, ".3f"), f_num(ran * u / hz, ".3f"),
                     f_num(us(ran, count), ".1f"), longest[0], longest[1],
                     auxmean])
    if rows:
        out.extend(render_table(["phase", "count", "wall s", "off s", "ran s",
                                 "mean ran us", "longest ms", "its aux",
                                 "mean aux"], rows))
    pr = hp.get("preempt")
    if pr and pr.get("on"):
        lost = pr["long"][3]
        out.append("")
        out.append("host-thread preemption while holding the lease (thread CPU "
                   "time vs wall; holds that stayed on one host thread): %d "
                   "sampled (%d changed host thread, not measured); all sampled "
                   "holds: wall %.2f s, CPU %.2f s (%.1f%% of the time on a core)"
                   % (pr["sampled"], pr["multi"], pr["wall_ns"] / 1e9,
                      pr["cpu_ns"] / 1e9,
                      pr["cpu_ns"] * 100.0 / pr["wall_ns"] if pr["wall_ns"] else 0))
        out.append("  long holds: %d, wall %.2f s, CPU %.2f s, PREEMPTED/blocked "
                   "in the host %.2f s (%.1f%% of their wall)"
                   % (pr["long"][0], pr["long"][1] / 1e9, pr["long"][2] / 1e9,
                      lost / 1e9, lost * 100.0 / pr["long"][1] if pr["long"][1] else 0))
        h = pr.get("hist") or []
        out.append("  lost time per long hold: " + "  ".join(
            "<%dus:%d" % (2 ** b if b else 1, c) for b, c in enumerate(h) if c))
        kinds = ("syscall", "fault", "ext_other", "irq", "kthread", "idle")
        for wall, cpu, kind, key, sw in sorted(pr.get("worst") or [],
                                               key=lambda r: r[1] - r[0]):
            name = (KEY_NAMES.get(key) if key >= 512 else syscall_name(key))
            out.append("  worst: wall %.1f ms, CPU %.1f ms, lost %.1f ms, %s, %s, "
                       "%d switches" % (wall / 1e6, cpu / 1e6, (wall - cpu) / 1e6,
                                        kinds[kind] if kind < 6 else kind,
                                        name, sw))
    pops = hp.get("preempt_ops")
    if pops:
        out.append("  host calls made after the hold ran 2^23 cycles (~5 ms): "
                   "where the holder was off a core:")
        table = []
        for ph, calls, wall_ns, lost_ns, max_ns in sorted(pops,
                                                          key=lambda r: -r[3]):
            name = PHASE_NAMES[ph] if ph < len(PHASE_NAMES) else "ph%d" % ph
            table.append([name, str(int(calls)), "%.3f" % (wall_ns / 1e9),
                          "%.3f" % (lost_ns / 1e9),
                          "%.1f" % (lost_ns * 100.0 / wall_ns if wall_ns else 0),
                          "%.2f" % (max_ns / 1e6)])
        out.extend(render_table(["host call", "calls", "wall s", "off-core s",
                                 "off-core %", "longest gap ms"], table))
    lp = hp.get("lease_peek")
    if lp:
        out.append("")
        out.append("lease at the last dump (lock-free): owner tid %s, count %s, held %s ms, "
                   "sleepers %s handoffs %s, hold hint %s, switches %s, began at "
                   "pc %s caller %s (nm -n liblkl.a), current task pid %s state %#x key %s %s"
                   % (lp.get("owner"), lp.get("count"), lp.get("held_ms"), lp.get("sleepers"),
                      lp.get("handoffs"), lp.get("hint"),
                      lp.get("switches"), lp.get("pc"), lp.get("caller"),
                      lp["cur"][0], lp["cur"][1], lp["cur"][2], lp["cur"][3]))
        ho = lp.get("hostop")
        if ho and ho[0]:
            out.append("  HOLDER IN HOST CALL: op %s (phase name %s), call site %s (nm -n liblkl.a), "
                       "a=%s b=%s, in it for %s ms" % (
                           ho[0], PHASE_NAMES[ho[0]] if ho[0] < len(PHASE_NAMES) else
                           {101: "invalidate_end (quartet finish worker)",
                            102: "release (context destroy)",
                            103: "release (mmap revoke failed)"}.get(ho[0], "?"),
                           ho[1], ho[2], ho[3], ho[4]))
        elif ho:
            out.append("  holder is in NO host call (kernel code or a non-host wait)")
    stuck = hp.get("stuck")
    if stuck:
        hdr = hp.get("stuck_hdr") or {}
        out.append("")
        out.append("traced / stopped / signal-pending external tasks at the last dump "
                   "(%s tasks scanned%s; state = task __state: 2 D, 8 stopped, 0x100 traced; "
                   "flags: 1 ext_user_active, 2 notifier, 4 exec_detach, 8 wait_cancel, "
                   "16 syscall_active, 32 sigpending; kick = signal-wake notifier call to the "
                   "runner, acked = a runner entry followed the last kick):"
                   % (hdr.get("scanned"), ", LEASE BUSY: read without it" if hdr.get("lockfree") else ""))
        table = [[str(r[0]), r[17], str(r[2]), "%#x" % r[3], "%#x" % r[4], "%#x" % r[5],
                  str(r[8]), str(r[9]), str(r[10]), str(r[11]), str(r[12]), str(r[13]),
                  str(r[14]), str(r[15]), str(r[16])] for r in stuck]
        out.extend(render_table(["pid", "comm", "tracer", "state", "jobctl", "ptrace", "flags",
                                 "syscall", "off ms", "entry ago", "release ago", "kick ago",
                                 "kicks", "no-notifier", "acked"], table))
        if any(len(r) > 18 for r in stuck):
            out.append("  exit/signal/group state (task_flags: PF_EXITING 0x4; signal_flags: "
                       "GROUP_EXIT 0x8; exit_state: ZOMBIE 0x20 DEAD 0x10; sibling_of = pid of "
                       "the stuck task this thread belongs to; host tid = pthread id):")
            table = [[str(r[0]), r[17], ("sibling of %d" % r[24]) if r[24] else "STUCK",
                      "%#x" % r[18], "%#x" % r[19], "%#x" % r[20], "%d/%d" % (r[21], r[22]),
                      str(r[23]), "%#x" % r[25], "%#x" % r[26], "%#x" % r[27], "%#x" % r[28]]
                     for r in stuck if len(r) > 28]
            out.extend(render_table(["pid", "comm", "role", "task_flags", "sig_flags", "exit_state",
                                     "threads/live", "mm_users", "pending", "shared", "blocked",
                                     "host tid"], table))
            if any(len(r) > 32 for r in stuck):
                names = ("1 synchronize_group_exit", "2 io_uring_cancel/exit_signals",
                         "3 exit_itimers", "4 exit_mm", "5 acct_process", "6 exit_sem",
                         "7 exit_shm", "8 exit_files", "9 exit_fs", "10 disassociate_ctty",
                         "11 exit_task_namespaces", "12 exit_task_work", "13 exit_thread",
                         "14 perf_event_exit", "15 cgroup_exit", "16 exit_notify",
                         "17 proc_exit_connector", "18 exit_io_context", "19 exit_rcu",
                         "20 do_task_dead")
                out.append("  do_exit step and sleep site (return addresses of the last schedule(), "
                           "relative to lkl_cpu_get; lkl_cpu_get was at %s in the process: add the "
                           "address of lkl_cpu_get in the linked ELF and addr2line):"
                           % (hdr.get("base"),))
                table = []
                for r in stuck:
                    if len(r) > 32:
                        st = r[29]
                        table.append([str(r[0]), r[17],
                                      names[st - 1] if 1 <= st <= len(names) else str(st),
                                      "%+d" % r[30], "%+d" % r[31], "%+d" % r[32]])
                out.extend(render_table(["pid", "comm", "do_exit step", "sleep pc 0",
                                         "caller 1", "caller 2"], table))
    sl = hp.get("slice")
    if sl:
        out.append("")
        out.append("per-slice host-thread CPU time (each lease slice = one Linux task "
                   "running; gap = hand-off latency from the previous task closing to "
                   "this thread running, with the lease held; run = resumed -> closed, "
                   "cpu = that thread's CPU time, lost = off a core while running):")
        table = []
        tot = [0, 0.0, 0.0, 0.0, 0.0, 0, 0.0]
        for k, n, run_u, gap_u, cpu_us, lost_us, max_us, unm, unm_u in sorted(
                sl, key=lambda r: -(r[2] + r[3] + r[8])):
            name = (KEY_NAMES.get(k) if k >= 512 else syscall_name(k)) or str(k)
            run_s, gap_s = run_u * u / hz, gap_u * u / hz
            tot[0] += n; tot[1] += run_s; tot[2] += gap_s
            tot[3] += cpu_us / 1e6; tot[4] += lost_us / 1e6
            tot[5] += unm; tot[6] += unm_u * u / hz
            table.append([name[:34], str(int(n)), "%.2f" % run_s, "%.2f" % gap_s,
                          "%.1f" % (gap_s * 1e6 / n if n else 0),
                          "%.2f" % (cpu_us / 1e6), "%.2f" % (lost_us / 1e6),
                          "%.2f" % (max_us / 1e3), str(int(unm)),
                          "%.2f" % (unm_u * u / hz)])
        table.append(["(shown total)", str(int(tot[0])), "%.2f" % tot[1],
                      "%.2f" % tot[2], "%.1f" % (tot[2] * 1e6 / tot[0] if tot[0] else 0),
                      "%.2f" % tot[3], "%.2f" % tot[4], "", str(int(tot[5])),
                      "%.2f" % tot[6]])
        out.extend(render_table(["task key", "slices", "run s", "gap s", "gap us/slice",
                                 "cpu s", "lost s", "max lost ms", "unmeasured",
                                 "unm s"], table))
        sh = hp.get("slice_hist")
        if sh:
            for label, name in (("hand-off gap", "gap"), ("lost while running", "lost")):
                out.append("  %s per slice: " % label + "  ".join(
                    "<%dus:%d" % (2 ** b if b else 1, c)
                    for b, c in enumerate(sh.get(name) or []) if c))
    irqs = hp.get("irqs")
    if irqs and irqs.get("rows"):
        out.append("")
        out.append("softirq / hardirq cost on the lease (irq_exit total %s runs, "
                   "%.3f s, longest %.2f ms; includes softirqs run inline):"
                   % (irqs["irq_exit"][0], irqs["irq_exit"][1] * u / hz,
                      irqs["irq_exit"][2] * u * 1e3 / hz))
        table = []
        for kind, num_, runs, cyc_u, mx_u in sorted(irqs["rows"],
                                                    key=lambda r: -r[3]):
            name = ("softirq " + SIRQ_NAMES[num_] if kind == 0 and
                    num_ < len(SIRQ_NAMES) else "irq %d" % num_)
            table.append([name, str(int(runs)), f_num(cyc_u * u / hz, ".3f"),
                          f_num(us(cyc_u, runs), ".1f"),
                          f_num(mx_u * u * 1e3 / hz, ".2f")])
        out.extend(render_table(["source", "runs", "total s", "mean us",
                                 "longest ms"], table[:14]))
        df = irqs.get("defer")
        if df and df[0]:
            out.append("IRQs deferred because the lease was busy/reserved: %d, "
                       "mean wait %.1f us, longest %.2f ms"
                       % (df[0], df[1] * u * 1e6 / hz / df[0],
                          df[2] * u * 1e3 / hz))
    else:
        out.append("n/a")
    out.append("")
    return out


def render(result, show_series, top):
    out = []
    report = result["report"]
    stats = result["parse"]
    out.append("=" * 78)
    out.append("boot budget: %s" % result["source"])
    out.append("lkl_acct lines: %d parsed records, %d unparsable/garbage lines skipped"
               % (result["records"], stats["garbage"]))
    for warning in result["warnings"]:
        out.append("WARNING: " + warning)
    if report is None:
        return out
    rec = report["record"]
    wall = rec["wall_s"]
    out.append("record: point=%s seq=%s wall=%s s (%s) tsc_hz=%s u=%s parts=%d/%d"
               % (rec["point"], rec["seq"], f_num(wall, ".3f"), rec["wall_source"],
                  f_num(rec["tsc_hz"], ".0f"), rec["u"], rec["parts_seen"],
                  rec["parts_expected"]))
    out.append("")
    out.append("(1) guest-thread time partition, ranked "
               "(sum = total guest-thread time)")
    headers = ["#", "category", "cycles(G)", "sec", "%total", "thr-eq", "%wall",
               "events", "mean cyc", "mean us"]
    rows = []
    for rank, cat in enumerate(report["categories"], 1):
        if cat["missing"]:
            rows.append([str(rank), cat["label"]] + ["n/a"] * 8)
            continue
        rows.append([
            str(rank), cat["label"], f_num(cat["cycles"] / 1e9, ".3f"),
            f_num(cat["seconds"], ".3f"), f_num(cat["pct"], ".2f", "%"),
            f_num(cat["thr_eq"], ".3f"), f_num(cat["pct_wall"], ".2f", "%"),
            str(int(cat["count"])) if cat["count_known"] else "n/a",
            f_num(cat["mean_cycles"], ".0f"), f_num(cat["mean_us"], ".2f")])
    out.extend(render_table(headers, rows, left=(1,)))
    out.append("%-30s %9s %9s %7s %7s" % (
        "TOTAL guest-thread time", f_num(report["total_cycles"] / 1e9, ".3f"),
        f_num(report["total_seconds"], ".3f"), "100.00%",
        f_num(report["thread_equivalents"], ".3f")))
    out.append("memo (inclusive sub-intervals of in-LKL / LKL->reply; NOT in the sum):")
    for memo in report["memo"]:
        if memo["missing"]:
            out.append("    %-26s n/a" % memo["label"])
        else:
            out.append("    %-26s %9s G  %9s s  %7s of total  %s ops"
                       % (memo["label"], f_num(memo["cycles"] / 1e9, ".3f"),
                          f_num(memo["seconds"], ".3f"),
                          f_num(memo["pct"], ".2f", "%"),
                          str(int(memo["count"])) if memo["count_known"] else "n/a"))
    out.append("")
    xs = report.get("xs")
    if xs:
        out.append("(1b) translator sub-accounting (cycles per installed block)")
        blocks = xs["blocks"] or 0
        hz = xs["hz"]
        out.append("events=%d blocks=%d (%s per event) speculative=%d (%s of blocks)"
                   % (xs["events"], blocks,
                      f_num(blocks / xs["events"] if xs["events"] else None, ".2f"),
                      xs["spec_blocks"],
                      f_num(100.0 * xs["spec_blocks"] / blocks if blocks else None,
                            ".1f", "%")))
        rows = []
        for label, key in (("event total (run.xl)", "xl_cycles"),
                           ("  trampoline entry/exit (xl-stop-resolve)",
                            "trampoline_cycles"),
                           ("  stop recovery (runner_translator_stop)",
                            "stp_cycles"),
                           ("  resolve wrapper total", "wrp_cycles"),
                           ("    wrapper overhead (lock/preflight/maint)",
                            "wrapper_cycles"),
                           ("      slot/worker prep + pending (lean)",
                            "prp_cycles"),
                           ("      resume overhead excl. body (lean)",
                            "resume_overhead_cycles"),
                           ("      resume_target (lean)", "tgt_cycles"),
                           ("      wrapper rest (locks/preflight/maint)",
                            "wrapper_rest_cycles"),
                           ("    worker resolve body", "wrk_cycles"),
                           ("      decode+emit", "dec_cycles"),
                           ("      source fetch/lookup", "src_cycles"),
                           ("      block install", "ins_cycles"),
                           ("        reloc/cache_exits/limits (lean)",
                            "ipr_cycles"),
                           ("        metadata alloc/maps (lean)", "imt_cycles"),
                           ("        JIT chunk map (lean)", "imp_cycles"),
                           ("        link slots+prelink (lean)", "iln_cycles"),
                           ("        cold-suffix write (lean)", "icd_cycles"),
                           ("        install tail: record/copy/hash (lean)",
                            "install_tail_cycles"),
                           ("      publication", "pub_cycles"),
                           ("      other (lookup, translate-ahead)",
                            "worker_other_cycles"),
                           ("memo: native alias/chunk map syscalls",
                            "als_cycles"),
                           ("  chunk map: JIT create+alias (lean)", "mcr_cycles"),
                           ("  chunk map: RX mmap incl. map lock (lean)",
                            "mrx_cycles"),
                           ("  chunk map: supervisor JIT validate (lean)",
                            "mvl_cycles"),
                           ("  chunk map: RW mmap (lean)", "mrw_cycles"),
                           ("  chunk map: registry/locks (lean)", "mrg_cycles")):
            cyc = xs[key]
            rows.append([label, f_num(cyc / 1e9, ".3f"),
                         f_num(cyc / blocks if blocks else None, ".0f"),
                         f_num(cyc / blocks / hz * 1e6 if blocks and hz else None,
                               ".2f")])
        out.extend(render_table(["stage", "cycles(G)", "cyc/block", "us/block"],
                                rows, left=(0,)))
        out.append("JIT chunk creations (code_map)=%d (%s us each)"
                   % (xs["map_calls"],
                      f_num((xs["mcr_cycles"] + xs["mrx_cycles"]
                             + xs["mvl_cycles"] + xs["mrw_cycles"]
                             + xs["mrg_cycles"]) / xs["map_calls"] / hz * 1e6
                            if xs["map_calls"] and hz else None, ".0f")))
        out.append("alias/chunk map ops=%d (%s per block)"
                   % (xs["alias_ops"],
                      f_num(xs["alias_ops"] / blocks if blocks else None, ".3f")))
        ru = xs.get("ru")
        if ru and ru["n"]:
            n = ru["n"]
            out.append("reaped runner processes: n=%d  mean wall %.1f ms, mean "
                       "on-CPU %.1f ms (cpu/wall %.2f), voluntary switches "
                       "%.0f, involuntary %.0f per process"
                       % (n, ru["wall"] / n / 1e3, ru["cpu"] / n / 1e3,
                          ru["cpu"] / ru["wall"] if ru["wall"] else 0.0,
                          ru["nv"] / n, ru["niv"] / n))
            tot = sum(ru["cpus"]) or 1
            out.append("  last CPU of reaped runners: " + " ".join(
                "cpu%d=%.0f%%" % (i, 100.0 * c / tot)
                for i, c in enumerate(ru["cpus"]) if c))
        if xs["images"]:
            labels = ["<256", "<1k", "<2k", "<4k", "<8k", "<16k", "<32k",
                      ">=32k"]
            rows = []
            tot_n = sum(r[0] for r in xs["images"]) or 1
            tot_c = sum(r[2] for r in xs["images"]) or 1
            for label, (n, b, c) in zip(labels, xs["images"]):
                if n == 0:
                    continue
                rows.append([label, f_num(n, ".0f"), f_num(b / n, ".0f"),
                             f_num(c / n / hz * 1e3 if hz else None, ".1f"),
                             f_num(c / hz if hz else None, ".2f"),
                             f_num(100.0 * c / tot_c, ".1f")])
            out.append("per-image translation (runner image = birth/fork child "
                       "or exec image; stop+wrapper cycles):")
            out.extend(render_table(["blocks/image", "images", "mean blocks",
                                     "mean ms", "total s", "% of total"],
                                    rows, left=(0,)))
        out.append("")

    lease = report["lease"]
    out.append("(2) LKL CPU lease")
    headers = ["holder", "holds", "held(G cyc)", "held s", "%wall", "mean hold us"]
    rows = []
    for k in lease["kinds"]:
        if k["missing"]:
            rows.append([k["kind"]] + ["n/a"] * 5)
            continue
        rows.append([k["kind"], str(int(k["holds"])),
                     f_num(k["cycles"] / 1e9, ".3f"), f_num(k["seconds"], ".3f"),
                     f_num(k["pct_wall"], ".2f", "%"), f_num(k["mean_us"], ".2f")])
    rows.append(["TOTAL", str(int(sum(k["holds"] for k in lease["kinds"]))),
                 f_num(lease["held_total_cycles"] / 1e9, ".3f"),
                 f_num(lease["held_total_cycles"] / rec["tsc_hz"]
                       if rec["tsc_hz"] else None, ".3f"),
                 f_num(lease["held_total_pct_wall"], ".2f", "%"), ""])
    out.extend(render_table(headers, rows))
    out.append("contention: gets=%s waits=%s (%s of gets waited) blocked=%s s "
               "(%s of wall) mean wait=%s us max waiters=%s"
               % (str(int(lease["gets"])) if lease["gets_known"] else "n/a",
                  str(int(lease["waits"])) if lease["waits_known"] else "n/a",
                  f_num(lease["pct_gets_waited"], ".2f", "%"),
                  f_num(lease["wait_seconds"], ".3f"),
                  f_num(lease["wait_pct_wall"], ".2f", "%"),
                  f_num(lease["mean_wait_us"], ".2f"),
                  str(int(lease["max_waiters"])) if lease["maxw_known"] else "n/a"))
    out.append("waiters at acquire (runnable guest threads waiting on the lease), "
               "%d samples:" % lease["hist_total"])
    out.extend(render_table(
        ["waiters"] + [h["bucket"] for h in lease["hist"]],
        [["acquires"] + [str(int(h["count"])) if h["known"] else "n/a"
                         for h in lease["hist"]],
         ["%"] + [f_num(h["pct"], ".1f") if h["known"] else "n/a"
                  for h in lease["hist"]]]))
    out.append("")

    out.append("(2b) syscall lease hold, per sub-step (kernel lease holds of "
               "syscall entries whose body ran)")
    for cls in report["steps"]:
        if not cls["known"] or not cls["count"]:
            out.append("%s: n/a (no lkl_acct 'st' data or no such holds)"
                       % cls["label"])
            continue
        out.append("%s: %d holds, mean hold %s us, total %s s"
                   % (cls["label"], int(cls["count"]),
                      f_num(cls["mean_hold_us"], ".2f"),
                      f_num(cls["total_seconds"], ".3f")))
        rows = [[st["step"], f_num(st["mean_us"], ".2f"),
                 f_num(st["seconds"], ".3f"), f_num(st["pct"], ".1f", "%"),
                 st["desc"]] for st in cls["steps"]]
        out.extend(render_table(["step", "mean us", "total s", "%hold", "what"],
                                rows, left=(0, 4)))
    out.append("")

    out.append("(2c) bind -> task (switch_to_host_task, all callers)")
    rows = []
    for sw in report["switch"]:
        if not sw["known"]:
            rows.append([sw["path"], "n/a", "", "", "", "", "", sw["desc"]])
            continue
        w, s_, t = sw["mean_us"]
        rows.append([sw["path"], str(int(sw["count"])), f_num(w, ".2f"),
                     f_num(s_, ".2f"), f_num(t, ".2f"),
                     f_num(sw["mean_total_us"], ".2f"),
                     f_num(sw["seconds"], ".3f"), sw["desc"]])
    out.extend(render_table(["path", "binds", "wake us", "schedule us",
                             "tail us", "mean us", "total s", "what"], rows,
                            left=(0, 7)))
    out.append("")

    js = report["jump_split"]
    if len(js) >= 4 and js[0]:
        hz_ = rec["tsc_hz"]
        u_ = rec["u"] or 1024

        def jus(v):
            return f_num(v * u_ * 1e6 / hz_ / js[0], ".2f") if hz_ else "n/a"
        out.append("jump schedule() split over %d binds (mean us): scheduler core "
                   "up to __switch_to=%s, __switch_to glue (change_owner+sem_up)=%s, "
                   "longjmp back+sem_down=%s" % (int(js[0]), jus(js[1]),
                                                 jus(js[2]), jus(js[3])))
        out.append("")

    ck = report["clock"]
    if len(ck) >= 3:
        out.append("time sources: sched_clock calls=%d clocksource reads=%d "
                   "sched_clock on TSC (no syscall)=%s"
                   % (num(ck[0]) or 0, num(ck[1]) or 0,
                      "yes" if num(ck[2]) else "NO (host clock_gettime)"))
        out.append("")

    out.append("(3) lifecycle")
    headers = ["interval", "count", "total s", "mean ms", "%wall"]
    rows = []
    for life in report["life"]:
        if life["missing"]:
            rows.append([life["label"]] + ["n/a"] * 4)
            continue
        rows.append([life["label"], str(int(life["count"])),
                     f_num(life["seconds"], ".3f"), f_num(life["mean_ms"], ".3f"),
                     f_num(life["pct_wall"], ".2f", "%")])
    out.extend(render_table(headers, rows))
    out.append("")

    adj = report["adjusted"]
    out.append("(4) top syscalls by supervisor time (claim->lease + in-LKL + "
               "LKL->reply)")
    if not report["syscalls"]:
        out.append("n/a (no lkl_acct_sys record)")
    else:
        headers = ["nr", "name", "count", "total s", "mean us", "%total", "note"]
        rows = []
        for r in report["syscalls"]:
            rows.append([str(r["nr"]), r["name"], str(int(r["count"])),
                         f_num(r["seconds"], ".3f"), f_num(r["mean_us"], ".2f"),
                         f_num(r["pct"], ".2f", "%"),
                         BLOCK_NOTE if r["blocking"] else ""])
        out.extend(render_table(headers, rows, left=(1, 6)))
        out.append("")
        if adj["enabled"]:
            out.append("adjusted view: in-LKL time of blocking syscalls excluded "
                       "(%s G cycles removed from syscall in-LKL; a thread blocked "
                       "in futex/poll/epoll_wait/nanosleep/wait4 is not slowness)"
                       % f_num(adj["removed_cycles"] / 1e9, ".3f"))
            out.append("note: only the top %d syscalls are known, so the removal "
                       "is a lower bound." % adj["syscalls_listed"])
            headers = ["nr", "name", "count", "adj total s", "adj mean us",
                       "%adj total"]
            rows = []
            for r in report["syscalls_adjusted"]:
                seconds = (r["adj_total"] / rec["tsc_hz"]) if rec["tsc_hz"] else None
                rows.append([str(r["nr"]), r["name"], str(int(r["count"])),
                             f_num(seconds, ".3f"), f_num(r["adj_mean_us"], ".2f"),
                             f_num(r["adj_pct"], ".2f", "%")])
            out.extend(render_table(headers, rows, left=(1,)))
        else:
            out.append("blocking adjustment disabled (--no-adjust)")
    out.append("")

    if show_series:
        out.append("(5) series: per-interval deltas%s"
                   % (" (blocking in-LKL time excluded, approx.)"
                      if adj["enabled"] else ""))
        headers = ["end ms", "point", "dt s", "thr-eq", "#1", "#2", "#3"]
        rows = []
        for s in result["series"]:
            tops = ["%s %s" % (t["label"], f_num(t["pct"], ".0f", "%"))
                    for t in s["top"]]
            tops += [""] * (3 - len(tops))
            rows.append([f_num(s["end_ms"], ".0f"), s["point"],
                         f_num(s["interval_s"], ".1f"),
                         f_num(s["thread_equivalents"], ".2f")] + tops)
        if rows:
            out.extend(render_table(headers, rows, left=(1, 4, 5, 6)))
        else:
            out.append("n/a (no periodic records)")
        out.append("")

    out.extend(render_hold_profile(result.get("hold_profile"), rec["tsc_hz"]))
    out.extend(render_xlate_profile(result.get("hold_profile") or {},
                                    rec["tsc_hz"]))
    out.extend(render_fork_exec_route(result.get("hold_profile"),
                                      report["life"], rec["tsc_hz"]))
    out.extend(render_cold_profile(result.get("hold_profile") or {},
                                   rec["tsc_hz"],
                                   ((report.get("xs") or {}).get("oimg"))))

    out.append("(6) verdict: top 5 categories of %s guest-thread time"
               % ("non-blocking" if adj["enabled"] else "total"))
    for rank, v in enumerate(report["verdict"], 1):
        out.append("  %d. %-30s %7s  -> %s" % (rank, v["label"],
                                               f_num(v["adj_pct"], ".2f", "%"),
                                               v["hint"]))
    notable = [l for l in report["life"] if not l["missing"] and l["seconds"]]
    notable.sort(key=lambda l: -l["cycles"])
    if notable and notable[0]["pct_wall"]:
        out.append("  lifecycle: largest is %s at %s of wall -> spawn/exec cost"
                   % (notable[0]["label"], f_num(notable[0]["pct_wall"], ".2f", "%")))
    lease_wait = report["lease"]["wait_pct_wall"]
    if lease_wait is not None:
        out.append("  lease: blocked acquisitions total %s of wall capacity "
                   "(see claim->lease)" % f_num(lease_wait, ".2f", "%"))
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Rank where a PS5/LKL boot spends its time from lkl_acct "
        "records (see module docstring).")
    parser.add_argument("logs", nargs="+", metavar="LOG",
                        help="payload log(s), e.g. artifacts/ps5/*/04-payload-log"
                        ".stdout; '-' reads stdin")
    parser.add_argument("--series", action="store_true",
                        help="print per-interval deltas between periodic records")
    parser.add_argument("--json", action="store_true",
                        help="print machine-readable JSON instead of tables")
    parser.add_argument("--no-adjust", dest="adjust", action="store_false",
                        help="do not exclude blocking syscalls' in-LKL time")
    parser.add_argument("--top", type=int, default=12,
                        help="syscall rows to show (default 12)")
    parser.add_argument("--tsc-hz", type=float, default=0,
                        help="override the record's tsc_hz")
    parser.add_argument("--wall-ms", type=float, default=0,
                        help="override the record's wall_ms")
    args = parser.parse_args(argv)

    results = []
    for path in args.logs:
        if path == "-":
            text = sys.stdin.read()
        else:
            with open(path, "r", errors="replace") as handle:
                text = handle.read()
        results.append(analyze_log(text, path, args))
    if args.json:
        json.dump({"logs": results}, sys.stdout, indent=1)
        print()
    else:
        for result in results:
            print("\n".join(render(result, args.series, args.top)))
    return 0 if all(r["report"] is not None for r in results) else 1


if __name__ == "__main__":
    sys.exit(main())
