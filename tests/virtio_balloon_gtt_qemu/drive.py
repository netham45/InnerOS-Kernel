#!/usr/bin/env python3
"""Host side of tests/virtio_balloon_gtt_qemu.sh: boots the guest (init.c) under QEMU, drives QEMU's virtio-balloon over QMP and judges the numbers.

usage: drive.py GTT(0|1) KERNEL INITRD SWAPIMG [--target-mib 640] [--ram-mib 1024]

The balloon asks the guest to give back RAM_MIB - TARGET_MIB; the guest's anonymous memory (HOG_MB of it) is most of its RAM, so the inflation can only succeed by swapping the hog out; a second, impossible ask (200 MiB left) must stall without killing anything.
Prints the timeline ("TL seconds actual_mib") and the verdict lines; exit status 0 = pass.
"""
import json, os, re, socket, subprocess, sys, threading, time

gtt, kernel, initrd, swap = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
target_mib = int(sys.argv[sys.argv.index("--target-mib") + 1]) if "--target-mib" in sys.argv else 640
ram_mib = int(sys.argv[sys.argv.index("--ram-mib") + 1]) if "--ram-mib" in sys.argv else 1024
sock = swap + ".qmp"
if os.path.exists(sock):
    os.unlink(sock)
qemu = subprocess.Popen(["qemu-system-x86_64", "-enable-kvm", "-cpu", "host", "-m", f"{ram_mib}M", "-smp", "4", "-kernel", kernel, "-initrd", initrd, "-append",
                         f"console=ttyS0 panic=-1 loglevel=4 init=/init virtio_balloon.gtt={gtt} {f'movablecore={ram_mib * 3 // 5}M' if gtt != '0' else ''}", "-nographic", "-no-reboot",
                         "-drive", f"file={swap},if=virtio,format=raw,cache=unsafe", "-device", "virtio-balloon-pci", "-qmp", f"unix:{sock},server,nowait"],
                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
lines, lock = [], threading.Lock()


def reader():
    for line in qemu.stdout:
        with lock:
            lines.append(line.rstrip("\n"))


threading.Thread(target=reader, daemon=True).start()


def wait_line(pattern, timeout):
    end = time.time() + timeout
    seen = 0
    while time.time() < end:
        with lock:
            snap = list(lines)
        for l in snap[seen:]:
            if re.search(pattern, l):
                return l
        seen = len(snap)
        if qemu.poll() is not None and seen == len(lines):
            return None
        time.sleep(0.1)
    return None


def qmp():
    for _ in range(100):
        try:
            s = socket.socket(socket.AF_UNIX)
            s.connect(sock)
            break
        except OSError:
            time.sleep(0.1)
    f = s.makefile("rw")
    f.readline()
    f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()

    def call(cmd, **args):
        f.write(json.dumps({"execute": cmd, "arguments": args}) + "\n"); f.flush()
        while True:
            r = json.loads(f.readline())
            if "return" in r or "error" in r:
                return r
    return call


fail = []


def check(cond, msg):
    if not cond:
        fail.append(msg)
        print("FAIL", msg)


ready = wait_line(r"^READY", 240)
check(ready is not None, "guest never reached READY")
if ready is None:
    print("\n".join(lines[-40:]))
    qemu.kill()
    sys.exit(1)
call = qmp()
banner = wait_line(r"INFO gtt_banner=", 5)


def stat(lastn=1):
    with lock:
        s = [l for l in lines if l.startswith("STAT ")]
    return [dict((k, int(v)) for k, v in re.findall(r"(\w+)=(-?\d+)", l)) for l in s[-lastn:]]


time.sleep(2)
base = stat()[0]
print("BASE", base)
check(base["SwapTotal"] > 200000, "no swap")


def actual_mib():
    r = call("query-balloon")
    return r["return"]["actual"] >> 20


def drive_to(mib, limit):
    call("balloon", value=mib << 20)
    t0 = time.time()
    tl = []
    reached = None
    while time.time() - t0 < limit:
        a = actual_mib()
        tl.append((round(time.time() - t0, 1), a))
        if (mib <= a <= mib + 8) or (mib >= ram_mib and a >= ram_mib - 8):
            reached = time.time() - t0
            break
        time.sleep(0.5)
    return reached, tl


reached, tl = drive_to(target_mib, 45)
print("TL inflate", " ".join(f"{t}s={a}M" for t, a in tl[::4] + tl[-1:]))
time.sleep(1.5)
hold = stat()[0]
print("HELD", hold, "reached_after_s", reached)
inflated_mib = ram_mib - actual_mib()
if gtt:
    check(reached is not None, f"GTT mode did not reach the {target_mib} MiB target in 45 s (actual {tl[-1][1]} MiB)")
    check(hold["MemTotal"] >= base["MemTotal"] - 1024, f"GTT mode: MemTotal fell {base['MemTotal'] - hold['MemTotal']} kB (the pages must stay counted as used RAM)")
    check(hold["MemAvailable"] * 1024 >= 300 << 20, f"GTT mode inflated into the guest's headroom: MemAvailable {hold['MemAvailable']} kB")
    check(banner is not None and "gtt_banner=1" in banner, "driver did not log GTT mode")
else:
    if reached is not None:
        check(base["MemTotal"] - hold["MemTotal"] > (inflated_mib - 64) * 1024 // 2, f"stock mode: MemTotal fell only {base['MemTotal'] - hold['MemTotal']} kB for {inflated_mib} MiB inflated")
    print("STOCK inflated", inflated_mib, "MiB of", ram_mib - target_mib, "asked")
reached2, tl2 = drive_to(ram_mib, 60)
print("TL deflate", " ".join(f"{t}s={a}M" for t, a in tl2[::4] + tl2[-1:]))
check(reached2 is not None, f"deflate to {ram_mib} MiB did not finish (actual {tl2[-1][1]} MiB)")
# Phase 2: ask for more than the guest can give (it keeps ~200 MiB for itself, its swap holds 256 MiB, so what it can give is about 540 MiB).  The inflation may stall where reclaim runs out, but it must never kill anything: the hog
# survives, the guest keeps running (STAT lines keep coming) and the kernel log stays clean; the next deflate returns everything.
if gtt:
    qemu.stdin.write("FRAG\n"); qemu.stdin.flush()
call("balloon", value=200 << 20)
t0 = time.time()
tl3 = []
avail_kb = []
before_t = stat()[0]["t"]
while time.time() - t0 < 25:
    try:
        gone = qemu.poll() is not None
        if not gone:
            tl3.append((round(time.time() - t0, 1), actual_mib()))
            avail_kb.append(stat()[0]["MemAvailable"])
    except OSError:
        gone = True
    if gone:
        time.sleep(1)
        with lock:
            print("\n".join(l for l in lines[-80:] if re.search(r"oom|Out of memory|Killed|panic|order=|Mem-Info|Kernel", l)))
        check(False, "the guest died during the over-ask (OOM kill of its only task: kernel panic)")
        print("RESULT fail", f"({len(fail)} failures) gtt={gtt}")
        sys.exit(1)
    time.sleep(1)
print("TL overask", " ".join(f"{t}s={a}M" for t, a in tl3[::5] + tl3[-1:]))
check(stat()[0]["t"] > before_t + 10, "guest stopped answering during the over-ask")
if gtt:
    # The balloon is held at the guest's headroom (the larger of 10 % of RAM and 384 MiB of MemAvailable) while the churn runs (the churn's own 256 MiB is not the balloon's: it may take MemAvailable lower still); what a task's own
    # order-3 allocation (the fork that killed Steam) can get now?
    floor_kb = max(base["MemTotal"] // 10, 384 * 1024)
    took_mib = ram_mib - tl3[-1][1]
    room_mib = (base["MemAvailable"] - floor_kb) // 1024
    print("OVERASK took", took_mib, "MiB of", ram_mib - 200, "asked; the guest had", room_mib, "MiB above its floor; MemAvailable min", min(avail_kb), "kB")
    check(took_mib <= room_mib + 64, f"the inflation ate into the guest's headroom: took {took_mib} MiB, the guest had {room_mib} MiB above its floor")
    qemu.stdin.write(f"O3 {os.environ.get('O3_PAGES', '4096')}\n"); qemu.stdin.flush()
    o3 = wait_line(r"^O3 got ", 120)
    wait_line(r"^O3DONE", 30)
    print("O3", o3)
    m = re.search(r"got (\d+) of (\d+)", o3 or "")
    check(m is not None and m.group(1) == m.group(2), f"order-3 allocations failed in the ballooned guest: {o3}")
reached3, tl4 = drive_to(ram_mib, 90)
print("TL deflate2", " ".join(f"{t}s={a}M" for t, a in tl4[::4] + tl4[-1:]))
check(reached3 is not None, f"deflate after the over-ask did not finish (actual {tl4[-1][1]} MiB)")
time.sleep(2)
end = stat()[0]
print("END", end)
check(abs(end["MemTotal"] - base["MemTotal"]) <= 1024, f"MemTotal after deflate {end['MemTotal']} kB, before {base['MemTotal']} kB (count drifted)")
qemu.stdin.write("END\n"); qemu.stdin.flush()
res = wait_line(r"^RESULT", 120)
with lock:
    for l in lines:
        if l.startswith(("FAIL", "KMSG")):
            print(l)
check(res is not None and "pass" in res, f"guest verdict: {res}")
try:
    qemu.wait(timeout=20)
except subprocess.TimeoutExpired:
    qemu.kill()
print("RESULT", "fail" if fail else "pass", f"({len(fail)} failures) gtt={gtt}")
sys.exit(1 if fail else 0)
