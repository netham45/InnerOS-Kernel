#!/usr/bin/env python3
"""Failing mutants of the ICMP echo proxy (LKL_TARGET_NET_ICMP): each one breaks one rule of core/net/net_icmp.inc, core/dev/dev_net.c or core/dev/dev_net_nic.c in a private copy of the
tree and the suite that owns the rule MUST then fail on a check (a build error or a timeout does not count).  The unmodified tree must pass first.
Usage: tests/core_net_icmp_mutants.py [-j N] [name ...]"""
import argparse, concurrent.futures, json, os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NET, DEV = "core/net/net_icmp.inc", "core/dev/dev_net.c"
NIC = "core/dev/dev_net_nic.c"

# name -> (suite, [(file, old, new)], what the suite must notice)
MUTANTS = {
    # ---- the NIC's classifier and frame builder (suite nic) ----
    "nic_subnet_forwarded": ("nic", [(NIC, "    return same;\n}", "    return same && 0;\n}")], "an echo into the guest's subnet (its own address included) is refused"),
    "nic_multicast_forwarded": ("nic", [(NIC, "d[0] >= 224", "d[0] > 239")], "multicast / class E / the limited broadcast are refused"),
    "nic_fragments_forwarded": ("nic", [(NIC, "if ((rd16(ip + 6) & 0x3fff) != 0)", "if (0)")], "a fragment is refused"),
    "nic_ttl1_forwarded": ("nic", [(NIC, "if (ip[8] <= 1)", "if (ip[8] == 0)")], "TTL <= 1 is refused"),
    "nic_oversize_forwarded": ("nic", [(NIC, "    if (n > LKL_NIC_ICMP_MAX)\n        return LKL_NIC_ECHO_REFUSE_SIZE;", "")], "more than LKL_NIC_ICMP_MAX is refused"),
    "nic_foreign_mac_forwarded": ("nic", [(NIC, " || !eq(f, c->gw_mac, 6))\n        return LKL_NIC_ECHO_NONE;\n    ip = f + ETH_LEN;", ")\n        return LKL_NIC_ECHO_NONE;\n    ip = f + ETH_LEN;")], "only frames addressed to the router are considered"),
    "nic_reply_ttl_lost": ("nic", [(NIC, "    ip[8] = ttl;                                        /* the host's remaining TTL: the checksum follows */\n", "")], "the reply carries the host's TTL"),
    "nic_reply_checksum_stale": ("nic", [(NIC, "    wr16(ip + 10, 0);\n    wr16(ip + 10, (~csum(ip, 20, 0)) & 0xffff);\n    cp(out + off, icmp, n);", "    cp(out + off, icmp, n);")], "the reply's IP checksum is recomputed after the TTL changes"),
    # ---- the device's hand-off and sink (suite nic) ----
    "dev_echo_not_forwarded": ("nic", [(DEV, "(void)lkl_net_icmp_echo(e.dst, e.icmp, e.icmp_len); break;", "break;")], "a forwardable echo reaches lkl_net_icmp_echo"),
    "dev_refusal_not_counted": ("nic", [(DEV, "lkl_net_icmp_refused(LKL_NET_ICMP_REFUSE_DST); break;", "break;")], "a refused destination is counted"),
    "dev_sink_not_registered": ("nic", [(DEV, "    lkl_net_icmp_sink(net_icmp_sink, n);\n#endif\n    return 0;", "    (void)net_icmp_sink;\n#endif\n    return 0;")], "the device registers its reply sink"),
    "dev_sink_not_withdrawn": ("nic", [(DEV, "    lkl_net_icmp_sink((lkl_net_icmp_sink_fn)0, n);     /* waits until", "    (void)0;     /* waits until")], "shutdown withdraws the sink"),
    "dev_sink_fifo_unbounded": ("nic", [(DEV, "    struct dev_net *n = ctx;\n    u32 flen;\n\n    lkl_host_hlock_lock(n->lock);\n    if (n->stopping || n->wr - n->rd >= NET_RX_FIFO) {",
                                         "    struct dev_net *n = ctx;\n    u32 flen;\n\n    lkl_host_hlock_lock(n->lock);\n    if (n->stopping) {")], "a full RX FIFO refuses the reply"),
    # ---- the lkl-net side (suite host) ----
    "net_no_expiry": ("host", [(NET, "if (ic->tab[i].used && ic->tab[i].deadline <= now) {", "if (ic->tab[i].used && ic->tab[i].deadline <= now && 0) {")], "an unanswered echo expires"),
    "net_table_65": ("host", [("core/net/net_icmp.h", "#define ICMP_TAB 64u", "#define ICMP_TAB 65u")], "the outstanding table is bounded at 64"),
    "net_ring_unbounded": ("host", [(NET, "if (ic->head - ic->tail >= ICMP_RING) {", "if (0) {")], "the pending ring is bounded"),
    "net_ring_33": ("host", [("core/net/net_icmp.h", "#define ICMP_RING 32u", "#define ICMP_RING 33u")], "the pending ring is bounded at 32"),
    "net_socket_failure_not_latched": ("host", [(NET, "        icmp_set_state(ic, ICMP_SOCK_FAILED);\n        return e;", "        return e;")], "a refused raw socket is not retried per request"),
    "net_socket_retry_without_pause": ("host", [(NET, "now + __atomic_load_n(&ic_retry_ns, __ATOMIC_RELAXED)", "now")], "a refused raw socket pauses before the next attempt"),
    "net_socket_leaked_at_close": ("host", [(NET, "    (void)KI->kern_close(td, ic->fd);\n    lkl_fd_acct_close(LKL_FA_SOCK);\n    KI->fdrop(ic->fp, td);\n    ic->fd = -1;", "    lkl_fd_acct_close(LKL_FA_SOCK);\n    KI->fdrop(ic->fp, td);\n    ic->fd = -1;")], "the raw socket is closed at teardown"),
    "net_upcall_left_armed": ("host", [(NET, "    KI->soupcall_clear(ic->so, SB_RCV);\n    ST_SUB(upcalls_armed, 1);\n    (void)KI->kern_close", "    ST_SUB(upcalls_armed, 1);\n    (void)KI->kern_close")], "the raw socket's upcall is cleared before it is closed"),
    "net_match_ignores_identifier": ("host", [(NET, "memeq(t->idseq, idseq, 4)", "memeq(t->idseq + 2, idseq + 2, 2)")], "echoes are told apart by identifier"),
    "net_entry_kept_after_reply": ("host", [(NET, "    t->used = 0;\n    if (icmp_deliver", "    if (icmp_deliver")], "a reply is delivered once"),
    "net_entry_kept_after_send_failure": ("host", [(NET, "        if (fresh)\n            t->used = 0;", "        if (0)\n            t->used = 0;")], "a failed send leaves no entry behind"),
    "net_sink_withdrawal_does_not_wait": ("host", [(NET, "        if (busy == 0)\n            break;\n        (void)lkl_host_wait_ms_teardown(&ic_sink_busy", "        if (busy == 0 || 1)\n            break;\n        (void)lkl_host_wait_ms_teardown(&ic_sink_busy")], "withdrawing the sink waits for a running call"),
    "net_non_reply_accepted": ("host", [(NET, " || b[ihl] != 0 || b[ihl + 1] != 0)\n        return;", ")\n        return;")], "only echo replies are taken"),
    "net_reply_ttl_wrong": ("host", [(NET, "icmp_deliver(b + 12, b[8], b + ihl, got - ihl)", "icmp_deliver(b + 12, 64, b + ihl, got - ihl)")], "the reply keeps the host's TTL"),
    "net_reply_source_wrong": ("host", [(NET, "icmp_deliver(b + 12, b[8]", "icmp_deliver(b + 16, b[8]")], "the reply keeps the host's address"),
    "net_upcall_does_not_wake": ("host", [(NET, "    lkl_host_irq_raise(__atomic_load_n(&N.icmp_src, __ATOMIC_RELAXED));\n    return 0;", "    return 0;")], "a reply wakes the lkl-net thread"),
    "net_budget_not_resumed": ("host", [("core/net/net_icmp.h", "#define ICMP_RX_BUDGET 64u", "#define ICMP_RX_BUDGET 1u"),
                                        (NET, "    net_kick();                                          /* budget used up: more may be queued */\n", "")], "replies beyond one pump pass are picked up"),
    "net_send_error_not_counted": ("host", [(NET, "        IC_ADD(drop_send);\n", "")], "a failed host send is counted"),
    "net_sent_not_registered_first": ("host", [(NET, "        copy(t->idseq, p->icmp + 4, 4);\n        fresh = 1;", "        copy(t->idseq, p->icmp + 4, 4);\n        t->used = 0;\n        fresh = 1;")], "an echo is remembered before it is sent"),
}


def run_suite(tree, suite):
    if suite == "host":
        r = subprocess.run([sys.executable, "tests/core_net_host.py", "--icmp", "1", "--timeout", "90"], cwd=tree, capture_output=True, text=True)
        try:
            rec = json.loads(r.stdout.strip().splitlines()[-1])
        except Exception:
            return "error", r.stdout[-400:] + r.stderr[-400:]
        if rec["build_exit"] != 0:
            return "build", rec["build_stderr"][-600:]
        run = rec["runs"][0]
        if run["timed_out"]:
            return "timeout", ""
        if run["exit"] == 0:
            return "pass", ""
        return "fail", "\n".join(run["stderr_tail"])
    r = subprocess.run([sys.executable, "tests/core_net_nic_host.py", "NetNic.test_plain_icmp", "NetNic.test_sanitized_icmp"], cwd=tree, capture_output=True, text=True)
    out = r.stdout + r.stderr
    if r.returncode == 0:
        return "pass", ""
    if "FAIL " in out and "core_net_nic_host:" in out:
        return "fail", "\n".join(l for l in out.splitlines() if l.startswith("FAIL "))[:300]
    return "build", out[-600:]


def one(name):
    suite, edits, what = MUTANTS[name]
    with tempfile.TemporaryDirectory(prefix="icmp-mut-", dir=os.path.join(ROOT, "build")) as tree:
        for d in ("core", "tests", os.path.join("kernel", "arch", "lkl", "include")):
            shutil.copytree(os.path.join(ROOT, d), os.path.join(tree, d), symlinks=True)
        os.makedirs(os.path.join(tree, "build"), exist_ok=True)
        for f, old, new in edits:
            p = os.path.join(tree, f)
            s = open(p).read()
            if s.count(old) != 1:
                return name, "BAD-MUTANT", "%s: anchor found %d times" % (f, s.count(old)), what
            open(p, "w").write(s.replace(old, new))
        verdict, detail = run_suite(tree, suite)
    return name, verdict, detail, what


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-j", type=int, default=3)
    ap.add_argument("names", nargs="*")
    a = ap.parse_args()
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    names = a.names or list(MUTANTS)
    bad = 0
    for suite in ("host", "nic"):                                   # the unmodified tree passes first
        v, d = run_suite(ROOT, suite)
        print("baseline %-5s %s" % (suite, v), flush=True)
        if v != "pass":
            print(d)
            return 2
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        for name, verdict, detail, what in ex.map(one, names):
            ok = verdict == "fail"
            bad += 0 if ok else 1
            print("%-38s %-10s %s%s" % (name, "KILLED" if ok else "SURVIVED(" + verdict + ")", what, "" if ok else "\n    " + detail.replace("\n", "\n    ")), flush=True)
    print("%d mutants, %d not killed" % (len(names), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
