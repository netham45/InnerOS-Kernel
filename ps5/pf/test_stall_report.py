#!/usr/bin/env python3
"""Host regression: stall_report.py parses one line per emitter (real printf formats) and clusters an episode."""
import importlib.util
import pathlib
import tempfile

SCRIPT = pathlib.Path(__file__).with_name("stall_report.py")
spec = importlib.util.spec_from_file_location("stall_report", SCRIPT)
sr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sr)

C = "ps5wl-compositor: [../../../compositor/src/session_ps5.c:158] guest-console: "
LINES = [
    "[1000 ms] ps5wl-compositor: unrelated line frame",
    "[2000 ms] " + C + "ps5: wakewd sem_granted l=1 tid=412 lkl-gpu obj=ffff8800 age=130 a=1 b=2 sg=5/3/ffff rs=1",
    "[2000 ms] " + C + "ps5: wakewd runq_wait l=0 tid=77 Xwayland cpu=3 age=220 tgid=70",
    "[2001 ms] " + C + "ps5: wakewd ok scans=1 passes=2 armed=0 max_age_ms=0 ev=0 deferred=0 word=0 timer=0 mutex=0 owed=0 granted=0",
    "[2100 ms] " + C + "ps5: irq-stuck cpu=5 age_ms=180 owner=1 count=2 sleepers=0 handoffs=1 events=3 carrier=0 irq_flags=0 held_ms=9 pid=88 comm=kworker/5:1",
    "[2200 ms] " + C + "ps5: frame-stall fence=901 img_seq=42 stage=recv age_ms=250 total_ms=260",
    "[2200 ms] " + C + "ps5: frame-stall fence=901 blocked: guest has not finished with the answer: ctrlq used_idx=1 (answer at 2) used_event=0 avail_idx=2 int_status=0x1 irq_unacked_ms=240 irq=11",
    "[2300 ms] " + C + "[ 12.345678] virtgpu-fence-stall fence=42 ctx=1 age_ms=300 ctrlq_work=pending-not-running ctrlq_run_ms=0",
    "[2300 ms] " + C + "[ 12.345690] virtgpu-fence-stall ctrlq dequeue worker kworker/u33:2/4711 state=2 stack (running or blocked: read the top frame):",
    "[2300 ms] ps5wl-compositor: [x.c:1] guest-process: [ 12.34] bazzite kernel: virtgpu-fence-stall fence=42 ctx=1 age_ms=300 ctrlq_work=idle ctrlq_run_ms=0",
    "[2400 ms] ps5wl-compositor: frame-stall seq=42 handle=7f stage=present-not-composed age_ms=310 output_commit_seq=1 min_commit_seq=2 render_seq=3 active=1 render_inflight=0 waiting_on=a wl output",
    "[2450 ms] ps5wl-compositor: frame-stall videoout commit_seq=9 flip_seq=4 index=1 stage=flip age_ms=120 flip_deferred=0 done_outstanding=1 done_seq=3 render_point=5 waiting_on=x",
    "[9000 ms] " + C + "ps5: wakewd word_lost l=0 tid=5 init obj=1 age=500 a=0 b=0 sg=0/0/0 rs=-1",
]


def run(lines, **kw):
    with tempfile.TemporaryDirectory() as d:
        p = pathlib.Path(d) / "logs-9530.log"
        p.write_text("\n".join(lines) + "\n")
        return list(sr.scan(str(p), **kw))


def test_each_emitter():
    ev = run(LINES)
    got = [(e["source"], e["kind"]) for e in ev]
    assert got == [("wakewd", "sem_granted"), ("runq_wait", "runq_wait"), ("irq-stuck", "irq_stuck"),
                   ("frame-stall", "stall"), ("frame-stall", "blocked"), ("virtgpu", "stall"), ("virtgpu", "worker"),
                   ("compositor", "present"), ("compositor", "videoout"), ("wakewd", "word_lost")], got
    g = ev[0]
    assert (g["tid"], g["comm"], g["age_ms"]) == (412, "lkl-gpu", 130)
    assert ev[1]["cpu"] == 3 and ev[1]["age_ms"] == 220
    assert ev[2]["comm"] == "kworker/5:1" and ev[2]["tid"] == 88
    assert (ev[3]["frame"], ev[3]["stage"], ev[3]["age_ms"]) == (42, "recv", 250)
    assert ev[4]["irq"] == 11
    assert (ev[5]["frame"], ev[5]["stage"]) == (42, "pending-not-running")
    assert (ev[6]["comm"], ev[6]["tid"]) == ("kworker/u33:2", 4711)
    assert ev[7]["stage"] == "present-not-composed" and ev[7]["frame"] == 42


def test_episodes_and_filters():
    ev = run(LINES)
    eps = [sr.describe(e) for e in sr.episodes(ev)]
    assert len(eps) == 2
    e = eps[0]
    assert e["n"] == 9 and e["first"]["source"] == "wakewd" and e["max_age"] == 310
    assert e["sources"] == ["compositor", "frame-stall", "irq-stuck", "runq_wait", "virtgpu", "wakewd"]
    assert "present-not-composed" in e["stuck"]
    assert len(run(LINES, from_line=11)) == 3
    assert len(run(LINES, since=5000)) == 1 and len(run(LINES, until=2000)) == 2


if __name__ == "__main__":
    test_each_emitter()
    test_episodes_and_filters()
    print("ok")
