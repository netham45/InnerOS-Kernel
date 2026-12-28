#!/usr/bin/env python3
"""Sent over stdin by kvm-kmod.py; runs only on the Linux KVM host."""
from __future__ import annotations

import base64
import contextlib
import datetime
import fcntl
import json
import os
from pathlib import Path
import re
import shlex
import signal
import socket
import subprocess
import sys
import time

# INJECT_SHARED_DEBUG_FINDINGS
# INJECT_SETUP_TRANSPORT

BASE = Path("/root/klkl")
REQUEST = json.loads(sys.argv[1])
SLOT = int(REQUEST["slot"])
if SLOT not in range(1, 7):
    raise ValueError("invalid slot")
DIRECTORY = BASE / f"slot{SLOT}"
DIRECTORY.mkdir(parents=True, exist_ok=True)
PORT = 2300 + SLOT * 10
SERIAL = DIRECTORY / "serial.log"
STATE = DIRECTORY / "state.json"
TIMEOUTS = REQUEST["timeouts"]
SSH = ["ssh", "-i", str(BASE / "id_ed25519"), "-o", "BatchMode=yes",
       "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=no",
       "-o", "UserKnownHostsFile=/dev/null", "-o", "ConnectTimeout=3",
       "-o", "ServerAliveInterval=3", "-o", "ServerAliveCountMax=2",
       "-p", str(PORT), "root@127.0.0.1"]


def decode_output(stdout, stderr):
    decoded, binary = {}, {}
    for name, raw in (("stdout", stdout), ("stderr", stderr)):
        if isinstance(raw, str):
            decoded[name] = raw
            continue
        raw = raw or b""
        try:
            decoded[name] = raw.decode("utf-8")
        except UnicodeDecodeError:
            decoded[name] = raw.decode("utf-8", errors="replace")
            binary[name + "_base64"] = base64.b64encode(raw).decode("ascii")
    return decoded["stdout"], decoded["stderr"], binary


def invoke(command, timeout=30):
    # Console/log output is a byte stream, not a UTF-8 transport contract.
    result = subprocess.run(command, capture_output=True, timeout=timeout, check=False)
    result.stdout, result.stderr, result.non_utf8_output = decode_output(result.stdout, result.stderr)
    return result


def guest(command, timeout=30, *, setup_attempts=None):
    # FreeBSD 11 root uses csh, which rejects literal newlines in quoted
    # arguments. Decode inside sh so commands and argv remain byte-exact.
    encoded = "".join("\\0%03o" % byte for byte in command.encode())
    script = 'eval "$(/usr/bin/printf %b ' + shlex.quote(encoded) + ')"'
    argv = SSH + ["/bin/sh -c " + shlex.quote(script)]
    if setup_attempts is None:
        return invoke(argv, timeout)
    result = run_setup_transport(argv, attempts=setup_attempts,
                                 capture_output=True, timeout=timeout, check=False)
    result.stdout, result.stderr, result.non_utf8_output = decode_output(result.stdout, result.stderr)
    return result


def serial(offset=0):
    if not SERIAL.exists():
        return ""
    with SERIAL.open("rb") as stream:
        stream.seek(offset)
        return stream.read().decode(errors="replace")


def qmp_read(stream, sock, deadline):
    # A per-recv timeout alone permits an endless event/partial-line stream.
    line = bytearray()
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("QMP command deadline expired")
        sock.settimeout(remaining)
        byte = stream.read(1)
        if not byte:
            raise RuntimeError("QMP connection closed before a response")
        line.extend(byte)
        if byte == b"\n":
            return json.loads(line)


def qmp_connect(socket_path=None, deadline=None):
    deadline = time.monotonic() + TIMEOUTS["qmp"] if deadline is None else deadline
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(max(0.001, deadline - time.monotonic()))
    stream = None
    try:
        sock.connect(str(socket_path or DIRECTORY / "qmp.sock"))
        stream = sock.makefile("rwb", buffering=0)
        qmp_read(stream, sock, deadline)
        sock.settimeout(max(0.001, deadline - time.monotonic()))
        stream.write(b'{"execute":"qmp_capabilities"}\n')
        while True:
            response = qmp_read(stream, sock, deadline)
            if "error" in response:
                raise RuntimeError(response["error"])
            if "return" in response:
                return sock, stream
    except BaseException:
        if stream is not None:
            stream.close()
        sock.close()
        raise


def qmp(command, socket_path=None):
    deadline = time.monotonic() + TIMEOUTS["qmp"]
    sock, stream = qmp_connect(socket_path, deadline)
    with sock, stream:
        sock.settimeout(max(0.001, deadline - time.monotonic()))
        stream.write((json.dumps({"execute": command}) + "\n").encode())
        while True:
            response = qmp_read(stream, sock, deadline)
            if "error" in response:
                raise RuntimeError(response["error"])
            if "return" in response:
                return


class QmpEvents:
    """Keep RESET events queued even while SSH is disconnected."""
    def __init__(self):
        self.sock, self.stream = qmp_connect()
        self.sock.setblocking(False)
        self.buffer = b""
        self.resets = []

    def collect(self):
        while True:
            try:
                data = self.sock.recv(65536)
            except BlockingIOError:
                break
            if not data:
                break
            self.buffer += data
        lines = self.buffer.split(b"\n")
        self.buffer = lines.pop()
        for line in lines:
            if line.strip():
                event = json.loads(line)
                if event.get("event") == "RESET":
                    self.resets.append(event)

    def close(self):
        self.stream.close()
        self.sock.close()


def qemu_start_time(pid):
    if pid <= 1:
        return None
    try:
        process = Path(f"/proc/{pid}")
        command = (process / "cmdline").read_bytes()
        if str(DIRECTORY / "disk.qcow2").encode() not in command:
            return None
        return int((process / "stat").read_text().rsplit(")", 1)[1].split()[19])
    except (OSError, ValueError, IndexError):
        return None


def recorded_qemu():
    try:
        pid = int((DIRECTORY / "qemu.pid").read_text())
    except (OSError, ValueError):
        return None
    start = qemu_start_time(pid)
    return (pid, start) if start is not None else None


def process_alive(identity):
    return identity is not None and qemu_start_time(identity[0]) == identity[1]


def running():
    return recorded_qemu() is not None


def wait_stopped(identity, seconds):
    deadline = time.monotonic() + seconds
    while process_alive(identity):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return False
        time.sleep(min(0.05, remaining))
    return True


def stop():
    result = {"exit_status": 0, "timed_out": False, "stopped": True,
              "escalated": False, "phases": []}
    identity = recorded_qemu()
    if identity is None:
        return result
    result.update(pid=identity[0], process_start_time=identity[1])
    path = DIRECTORY / "qmp-debug.sock"
    if not path.exists():
        path = DIRECTORY / "qmp.sock"
    phase = {"operation": "qmp_quit", "socket": str(path)}
    try:
        qmp("quit", path)
        phase["returned"] = True
    except (OSError, ValueError, RuntimeError) as error:
        phase.update(returned=False, error=str(error), timed_out=isinstance(error, TimeoutError))
    result["phases"].append(phase)
    if wait_stopped(identity, TIMEOUTS["stop_quit"]):
        return result
    for name, signum, timeout in (("SIGTERM", signal.SIGTERM, TIMEOUTS["stop_term"]),
                                  ("SIGKILL", signal.SIGKILL, TIMEOUTS["stop_kill"])):
        if not process_alive(identity):
            return result
        result.update(escalated=True, exit_status=1)
        phase = {"operation": name, "sent": False}
        try:
            # Never reread a replaced pidfile and signal a different instance.
            os.kill(identity[0], signum)
            phase["sent"] = True
        except ProcessLookupError:
            pass
        except OSError as error:
            phase["error"] = str(error)
        result["phases"].append(phase)
        if wait_stopped(identity, timeout):
            return result
    result.update(stopped=False, timed_out=True, error="QEMU still alive after SIGKILL; overlay retained")
    return result


def acquire_slot_lock(lock, action):
    if action not in ("down", "reset"):
        fcntl.flock(lock, fcntl.LOCK_EX)
        return True
    deadline = time.monotonic() + TIMEOUTS["stop_lock"]
    while True:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return True
        except BlockingIOError:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return False
            time.sleep(min(0.05, remaining))


def shutdown(action, lock_acquired):
    details = stop()
    details["lock_acquired"] = lock_acquired
    if not lock_acquired:
        details["exit_status"] = 1
        details["lock_wait_timed_out"] = True
    active = recorded_qemu()
    if active is not None:
        details.update(stopped=False, exit_status=1,
                       error="A matching QEMU remains; overlay retained")
    record = {"command": action, "exit_status": details["exit_status"],
              "timed_out": details["timed_out"], "shutdown": details}
    if action == "reset":
        record["overlay_reset"] = False
        # A concurrent lifecycle owner may launch a new QEMU after our check.
        # Stop is permitted without its lock, destructive overlay reset is not.
        if details["stopped"] and lock_acquired:
            (DIRECTORY / "disk.qcow2").unlink(missing_ok=True)
            record["overlay_reset"] = True
        elif not lock_acquired:
            details["error"] = "Lifecycle lock unavailable; overlay retained"
    return record


def wait_ssh(timeout, previous_boot=None):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            result = guest("sysctl -n kern.boottime", TIMEOUTS["ssh_probe"])
            if result.returncode == 0 and (previous_boot is None or result.stdout.strip() != previous_boot):
                return result.stdout.strip()
        except subprocess.TimeoutExpired:
            pass
        time.sleep(TIMEOUTS["ssh_retry"])
    raise TimeoutError("VM SSH did not become ready")


def analyze_debug_serial(text, baseline, allow_baseline=False):
    findings = classify_serial(text, baseline, allow_baseline=allow_baseline)
    findings["assertion_detected"] = bool(re.search(
        r"\b(?:KASSERT|VNASSERT|MPASS)\b|assertion[^\r\n]*failed|panic:[^\r\n]*assert", text, re.I))
    return findings


def bank_serial_findings(text):
    directory = DIRECTORY / "findings"
    directory.mkdir(exist_ok=True)
    path = directory / (str(time.time_ns()) + "-serial.log")
    path.write_text(text)
    return str(path)


def validate_cpu_model(value):
    if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.=,+-]*", value):
        raise ValueError("CPU model must be a nonempty model[,property=value] token")
    return value


def configured_cpu_model(state):
    if "cpu_model" in state:
        return state["cpu_model"]
    command = state.get("command", [])
    for option, value in zip(command, command[1:]):
        if option == "-cpu":
            return value
    return "host"


DEFAULT_SMP = 2


def validate_smp(value):
    if type(value) is not int or not 1 <= value <= 12:
        raise ValueError("smp must be an integer between 1 and 12")
    return value


def configured_smp(state):
    if "smp" in state:
        return state["smp"]
    command = state.get("command", [])
    for option, value in zip(command, command[1:]):
        if option == "-smp":
            return int(value)
    return DEFAULT_SMP


DEFAULT_MEM_MIB = 4096
MAX_MEM_MIB = 16384
VM_RESERVE_MIB = 4096            # the guests' -m values (this VM included) must sum to <= MemTotal - 4 GiB: room for qemu's own overhead, the page cache and kvmhost itself
BIG_VM_MIB = 6144                # a VM ABOVE this (the 8 GiB class) holds the single "big VM" token: at most one such VM at a time
MEM_HEADROOM_MIB = 2048          # left for kvmhost itself, page cache and qemu's own overhead when a VM bigger than the default is started


def validate_mem_mib(value):
    if type(value) is not int or not 1024 <= value <= MAX_MEM_MIB or value % 256:
        raise ValueError(f"mem_mib must be a multiple of 256 between 1024 and {MAX_MEM_MIB}")
    return value


def configured_mem_mib(state):
    if "mem_mib" in state:
        return state["mem_mib"]
    command = state.get("command", [])
    for option, value in zip(command, command[1:]):
        if option == "-m":
            return int(value)
    return DEFAULT_MEM_MIB


def read_file(path):
    try:
        with open(path) as stream:
            return stream.read()
    except OSError:
        return None


def cgroup_memory_mib():
    """(limit_mib, used_mib, where) of the tightest memory cgroup this process lives in, or None when there is no limit.  kvmhost is a container: its memory cgroup, not
    /proc/meminfo, is what kills a qemu (a 4 GiB VM + 8 GiB VM + ... past memory.max is OOM-killed although MemAvailable still looked fine).  used = memory.current minus the
    inactive file cache (reclaimable, so it does not count against a new VM).  cgroup v2 (memory.max/current/stat, own cgroup and every ancestor) with a v1 fallback."""
    own = read_file("/proc/self/cgroup") or ""
    best = None
    for line in own.splitlines():
        hierarchy, _, rest = line.partition(":")
        controllers, _, path = rest.partition(":")
        if hierarchy == "0" and controllers == "":                         # cgroup v2
            root, files = "/sys/fs/cgroup", ("memory.max", "memory.current", "memory.stat", "inactive_file")
        elif "memory" in controllers.split(","):                           # cgroup v1
            root, files = "/sys/fs/cgroup/memory", ("memory.limit_in_bytes", "memory.usage_in_bytes", "memory.stat", "total_inactive_file")
        else:
            continue
        parts = [part for part in path.split("/") if part]
        for depth in range(len(parts), -1, -1):
            directory = "/".join([root] + parts[:depth])
            raw = read_file(directory + "/" + files[0])
            if raw is None or not raw.strip().isdigit() or int(raw) >= 1 << 60:      # missing, "max" or the v1 "unlimited" sentinel
                continue
            limit = int(raw) // 1048576
            current = read_file(directory + "/" + files[1])
            if current is None or not current.strip().isdigit():
                continue
            inactive = 0
            for stat_line in (read_file(directory + "/" + files[2]) or "").splitlines():
                key, _, value = stat_line.partition(" ")
                if key == files[3] and value.strip().isdigit():
                    inactive = int(value)
            used = max(0, int(current) - inactive) // 1048576
            if best is None or limit - used < best[0] - best[1]:
                best = (limit, used, directory)
    return best


def available_memory_mib():
    """What a new VM may claim: the smaller of MemAvailable and the memory cgroup's headroom (limit - used)."""
    available = None
    meminfo = read_file("/proc/meminfo") or ""
    for line in meminfo.splitlines():
        if line.startswith("MemAvailable:"):
            available = int(line.split()[1]) // 1024
    if available is None:
        raise RuntimeError("MemAvailable is missing from /proc/meminfo")
    group = cgroup_memory_mib()
    if group is not None:
        available = min(available, group[0] - group[1])
    return available


def unfaulted_vm_memory_mib():
    """Guest RAM the other running klkl VMs have promised but not yet touched (-m minus resident): it will be claimed later, so it is not free."""
    pending = 0
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/cmdline", "rb") as stream:
                argv = stream.read().split(b"\0")
            if not argv or not argv[0].endswith(b"qemu-system-x86_64") or b"-name" not in argv:
                continue
            name = argv[argv.index(b"-name") + 1].decode()
            if not name.startswith("klkl-slot") or name == f"klkl-slot{SLOT}":
                continue
            configured = int(argv[argv.index(b"-m") + 1])
            with open(f"/proc/{entry}/statm") as stream:
                resident = int(stream.read().split()[1]) * (os.sysconf("SC_PAGE_SIZE") // 1024) // 1024
        except (OSError, ValueError, IndexError):
            continue
        pending += max(0, configured - resident)
    return pending


def total_memory_mib():
    """MemTotal of this host/container: kvmhost is an LXC container whose limit is visible ONLY here (the in-container cgroup file says "max")."""
    for line in (read_file("/proc/meminfo") or "").splitlines():
        if line.startswith("MemTotal:"):
            return int(line.split()[1]) // 1024
    raise RuntimeError("MemTotal is missing from /proc/meminfo")


def other_vms():
    """[(name, -m MiB)] of every OTHER running qemu on this host (klkl slot VMs and strays such as a steamos-t), by their command lines."""
    found = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/cmdline", "rb") as stream:
                argv = stream.read().split(b"\0")
            if not argv or not argv[0].endswith(b"qemu-system-x86_64") or b"-m" not in argv:
                continue
            name = argv[argv.index(b"-name") + 1].decode().split(",")[0] if b"-name" in argv else "qemu-" + entry
            if name == f"klkl-slot{SLOT}":
                continue
            found.append((name, int(argv[argv.index(b"-m") + 1])))
        except (OSError, ValueError, IndexError):
            continue
    return found


def require_vm_budget(mem_mib):
    """Committed guest RAM, every size: (all other VMs' -m) + this one <= MemTotal - 4 GiB, and only one VM above BIG_VM_MIB at a time."""
    others = other_vms()
    committed = sum(size for _, size in others)
    budget = total_memory_mib() - VM_RESERVE_MIB
    listing = ", ".join(f"{name} {size} MiB" for name, size in others) or "none"
    if mem_mib > BIG_VM_MIB:
        holders = [f"{name} {size} MiB" for name, size in others if size > BIG_VM_MIB]
        if holders:
            raise RuntimeError(f"another big VM (> {BIG_VM_MIB} MiB) is running: {', '.join(holders)}; only one at a time")
    if committed + mem_mib > budget:
        raise RuntimeError(f"VM RAM budget exceeded: {committed} MiB committed by other VMs ({listing}) + {mem_mib} MiB > {budget} MiB "
                           f"(MemTotal {budget + VM_RESERVE_MIB} MiB - {VM_RESERVE_MIB} MiB reserve)")


def require_memory(mem_mib):
    """A VM larger than the default must fit: min(MemAvailable, memory-cgroup headroom) minus what the other VMs still have to fault in, minus a fixed headroom.  Refuses cleanly (RuntimeError -> JSON error, exit 1)."""
    require_vm_budget(mem_mib)
    if mem_mib <= DEFAULT_MEM_MIB:
        return
    available = available_memory_mib()
    pending = unfaulted_vm_memory_mib()
    free = available - pending - MEM_HEADROOM_MIB
    if free < mem_mib:
        group = cgroup_memory_mib()
        where = (f"; memory cgroup {group[2]}: limit {group[0]} MiB, used {group[1]} MiB" if group else "; no memory cgroup limit")
        raise RuntimeError(f"insufficient free memory for a {mem_mib} MiB VM: available {available} MiB (min of MemAvailable and cgroup headroom) - {pending} MiB "
                           f"not yet faulted in by other klkl VMs - {MEM_HEADROOM_MIB} MiB headroom = {free} MiB{where}")


def require_room(mem_mib, beside_mib, free_mib):
    """What start() will ask, before this slot's VM exists: refuses while its VM would not fit.  A VM that this slot still has makes room for the new one, so its memory counts as free.
    beside_mib: what the caller itself will have taken by then; free_mib: how much must be available in all."""
    require_vm_budget(mem_mib)
    available = available_memory_mib()
    old = recorded_qemu()
    if old is not None:
        with contextlib.suppress(OSError):              # it may end meanwhile
            with open(f"/proc/{old[0]}/statm") as stream:
                available += int(stream.read().split()[1]) * (os.sysconf("SC_PAGE_SIZE") // 1024) // 1024
    needed = free_mib
    if mem_mib > DEFAULT_MEM_MIB:
        needed = max(needed, mem_mib + beside_mib + MEM_HEADROOM_MIB + unfaulted_vm_memory_mib())
    if available < needed:
        raise RuntimeError(f"insufficient free memory for a {mem_mib} MiB VM: {available} of {needed} MiB available")
    return available


def start(tier, timeout, forwards, cpu_model, mem_mib=DEFAULT_MEM_MIB, smp=DEFAULT_SMP, base_image=None, data_disk=(), usb_stick=None, scratch_disk=()):
    cpu_model = validate_cpu_model(cpu_model)
    mem_mib = validate_mem_mib(mem_mib)
    smp = validate_smp(smp)
    if running():
        existing = json.loads(STATE.read_text())
        if existing["tier"] != tier:
            raise RuntimeError("slot already running another tier; reset it first")
        if existing.get("forwards", []) != forwards:
            raise RuntimeError("slot already running with different forwards; reset it first")
        actual_cpu_model = configured_cpu_model(existing)
        if actual_cpu_model != cpu_model:
            raise RuntimeError(f"slot already running with CPU model {actual_cpu_model!r}, "
                               f"not {cpu_model!r}; reset it first")
        actual_mem_mib = configured_mem_mib(existing)
        if actual_mem_mib != mem_mib:
            raise RuntimeError(f"slot already running with {actual_mem_mib} MiB, not {mem_mib} MiB; reset it first")
        actual_smp = configured_smp(existing)
        if actual_smp != smp:
            raise RuntimeError(f"slot already running with {actual_smp} vCPUs, not {smp}; reset it first")
        wait_ssh(timeout)
        if "cpu_model" not in existing or "smp" not in existing:
            existing.update(cpu_model=actual_cpu_model, smp=actual_smp)
            STATE.write_text(json.dumps(existing) + "\n")
        return False
    image_info = json.loads((BASE / "images/SHA256.json").read_text()).get(tier, {})
    if image_info.get("management_port") != 2200:
        raise RuntimeError(f"tier {tier} needs a prepared FreeBSD image with management SSH on port 2200")
    image = Path(base_image or image_info["prepared_image"])
    if not image.is_file():
        raise RuntimeError(f"provisioned tier is missing: {image}")
    disk = DIRECTORY / "disk.qcow2"
    if disk.exists():
        raise RuntimeError("stopped overlay exists; use reset to discard it before up")
    require_memory(mem_mib)
    result = invoke(["qemu-img", "create", "-f", "qcow2", "-F", "qcow2", "-b", str(image), str(disk)])
    if result.returncode:
        raise RuntimeError(result.stderr)
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S%f")
    if SERIAL.exists():
        SERIAL.rename(DIRECTORY / f"serial-{stamp}.log")
    dump_disk = DIRECTORY / "dump.raw"
    with dump_disk.open("wb") as stream:
        stream.truncate(6 * 1024**3)
    # Do not advertise IPv6 reachability this user-network backend cannot provide.
    network = f"user,id=n0,ipv6=off,hostfwd=tcp:127.0.0.1:{PORT}-:2200"
    for host_port, guest_port in forwards:
        network += f",hostfwd=tcp:127.0.0.1:{host_port}-:{guest_port}"
    command = ["qemu-system-x86_64", "-name", f"klkl-slot{SLOT}", "-machine", "pc",
               "-accel", "kvm", "-cpu", cpu_model, "-m", str(mem_mib), "-smp", str(smp),
               "-drive", f"file={disk},format=qcow2,if=virtio",
               "-netdev", network,
               "-device", "virtio-net-pci,netdev=n0", "-display", "none", "-monitor", "none",
               "-qmp", f"unix:{DIRECTORY}/qmp.sock,server=on,wait=off",
               "-qmp", f"unix:{DIRECTORY}/qmp-debug.sock,server=on,wait=off",
               "-chardev", f"socket,id=ser0,path={DIRECTORY}/serial.sock,server=on,wait=off,logfile={SERIAL}",
               "-drive", f"file={dump_disk},format=raw,if=virtio",
               "-serial", "chardev:ser0", "-pidfile", str(DIRECTORY / "qemu.pid"), "-daemonize"]
    for path in data_disk:              # the third disk (vtbd2 in FreeBSD) and those after it, never written
        command += ["-drive", f"file={path},format=raw,if=virtio,readonly=on"]
    for path in scratch_disk:
        # Not through kvmhost's memory: ZFS lets 860 MB gather there, and then every write waits until they are on its disks, 1 to 7 s
        command += ["-drive", f"file={path},format=raw,if=virtio,cache.direct=on,cache.no-flush=on"]
    if usb_stick:
        command += ["-device", "qemu-xhci,id=xhci", "-blockdev", f"driver=file,filename={usb_stick},node-name=stick",
                    "-device", "usb-storage,bus=xhci.0,drive=stick,serial=INNEROS-STICK"]
    result = invoke(command)
    if result.returncode:
        raise RuntimeError(result.stderr)
    STATE.write_text(json.dumps({"tier": tier, "forwards": forwards, "cpu_model": cpu_model, "mem_mib": mem_mib, "smp": smp,
                                "command": command, "created": stamp,
                                "qmp_sockets": {"harness": str(DIRECTORY / "qmp.sock"),
                                                "external": str(DIRECTORY / "qmp-debug.sock")}}) + "\n")
    wait_ssh(timeout)
    return True


def savecore(timeout):
    result = guest("service savecore onestart", timeout)
    if result.returncode:
        return {"exit_status": result.returncode, "stdout": result.stdout, "stderr": result.stderr, "files": []}
    listing = guest("find /var/crash -type f -print", timeout)
    if listing.returncode:
        return {"exit_status": listing.returncode, "stdout": listing.stdout,
                "stderr": listing.stderr, "files": []}
    files = listing.stdout.splitlines()
    if not any(re.search(r"/(vmcore|textdump|info)\.", p) for p in files):
        return {"exit_status": 0, "stdout": result.stdout, "files": files, "archive": None}
    target = DIRECTORY / "dumps" / (str(time.time_ns()) + ".tar")
    target.parent.mkdir(exist_ok=True)
    with target.open("wb") as output:
        copied = subprocess.run(SSH + ["tar -C /var/crash -cf - ."], stdout=output,
                                stderr=subprocess.PIPE, timeout=timeout, check=False)
    return {"exit_status": copied.returncode, "stdout": result.stdout,
            "stderr": copied.stderr.decode(errors="replace"), "files": files,
            "archive": str(target), "bytes": target.stat().st_size}


def observe_guest(timeout=TIMEOUTS["guest_observation"]):
    command = ("set -e; sysctl -n kern.boottime; "
               "if [ -d /var/crash ]; then "
               "find /var/crash -type f -name 'vmcore.*' -exec stat -f '%N %m %z' {} +; fi")
    try:
        result = guest(command, timeout)
    except (OSError, subprocess.TimeoutExpired) as error:
        partial = getattr(error, "stdout", None) or ""
        if isinstance(partial, bytes):
            partial = partial.decode(errors="replace")
        lines = partial.splitlines()
        return {"boottime": lines[0].strip() if lines else None, "vmcores": None,
                "exit_status": None, "timed_out": isinstance(error, subprocess.TimeoutExpired),
                "error": str(error)}
    lines = result.stdout.splitlines()
    row = {"boottime": lines[0].strip() if lines else None,
           "vmcores": None, "exit_status": result.returncode, "timed_out": False,
           "stderr": result.stderr}
    if row["boottime"] and result.returncode == 0:
        files = {}
        for line in lines[1:]:
            name, modified, size = line.rsplit(" ", 2)
            files[name] = {"mtime": int(modified), "bytes": int(size)}
        row["vmcores"] = files
    return row


def boot_identity(value):
    if value is None:
        return None
    match = re.search(r"sec\s*=\s*(\d+),\s*usec\s*=\s*(\d+)", value)
    return match.groups() if match else value


def run(command, timeout):
    offset = SERIAL.stat().st_size if SERIAL.exists() else 0
    started = time.monotonic()
    previous = json.loads(STATE.read_text()).get("last_observation") if STATE.exists() else None
    monitor = None
    observation_errors = []
    try:
        monitor = QmpEvents()
    except (OSError, ValueError, RuntimeError) as error:
        observation_errors.append("QMP: " + str(error))
    before = observe_guest()
    timed_out = False
    wrapped = "timeout -s KILL " + str(timeout) + " sh -c " + shlex.quote(command)
    binary_output = {}
    setup_attempts = []
    try:
        if REQUEST.get("setup_transport"):
            result = guest(wrapped, timeout + TIMEOUTS["ssh_command_grace"],
                           setup_attempts=setup_attempts)
        else:
            result = guest(wrapped, timeout + TIMEOUTS["ssh_command_grace"])
        status, stdout, stderr = result.returncode, result.stdout, result.stderr
        binary_output = result.non_utf8_output
        timed_out = status in (124, 137)
    except subprocess.TimeoutExpired as error:
        status, timed_out = None, True
        stdout, stderr, binary_output = decode_output(error.stdout, error.stderr)
    except OSError as error:
        status, stdout, stderr = None, "", str(error)
    # Neither reboot detection nor dump retrieval depends on UART or the
    # command's SSH connection surviving the fault.
    time.sleep(TIMEOUTS["serial_settle"])
    after = observe_guest()
    recovery = None
    recovery_error = None
    forced_reset = False

    def collect_qmp():
        if monitor is not None:
            try:
                monitor.collect()
            except (OSError, ValueError) as error:
                observation_errors.append("QMP events: " + str(error))

    collect_qmp()
    serial_panic = bool(re.search(r"(?:^|[\r\n])panic:|Fatal trap .*kernel mode",
                                 serial(offset), re.I))
    reset_seen = bool(monitor and monitor.resets)
    before_boot = before.get("boottime")
    after_boot = after.get("boottime")
    needs_boot = ((serial_panic or reset_seen) and before_boot is not None
                  and boot_identity(after_boot) == boot_identity(before_boot))
    if running() and (after_boot is None or after.get("exit_status") != 0 or needs_boot):
        try:
            try:
                wait_ssh(TIMEOUTS["reboot"], before_boot if needs_boot else None)
                recovery = "rebooted" if needs_boot else "ssh_reconnected"
            except TimeoutError:
                # Preserve the dump-writing interval before forcing reset.
                qmp("system_reset")
                forced_reset = True
                recovery = "qmp_reset"
                wait_ssh(TIMEOUTS["reset"], before_boot)
            after = observe_guest()
        except (OSError, ValueError, RuntimeError, TimeoutError) as error:
            recovery_error = str(error)
    collect_qmp()
    reset_seen = forced_reset or bool(monitor and monitor.resets)
    after_boot = after.get("boottime")
    baselines = [value for value in (before, previous) if isinstance(value, dict)]
    boot_changed = any(value.get("boottime") is not None and after_boot is not None
                       and boot_identity(value["boottime"]) != boot_identity(after_boot)
                       for value in baselines)

    def added_vmcores(observation):
        files = observation.get("vmcores")
        if not isinstance(files, dict):
            return []
        inventories = [value["vmcores"] for value in baselines if isinstance(value.get("vmcores"), dict)]
        return sorted(name for name, attributes in files.items()
                      if any(inventory.get(name) != attributes for inventory in inventories))

    new_vmcores = added_vmcores(after)
    panic = serial_panic or boot_changed or bool(new_vmcores) or reset_seen
    dumps = None
    if panic and after_boot is not None:
        try:
            dumps = savecore(TIMEOUTS["savecore"])
            refreshed = observe_guest()
            if refreshed.get("boottime") is not None:
                after = refreshed
                after_boot = after["boottime"]
                new_vmcores = added_vmcores(after)
        except (OSError, ValueError, subprocess.TimeoutExpired) as error:
            dumps = {"exit_status": None, "timed_out": isinstance(error, subprocess.TimeoutExpired),
                     "error": str(error), "files": []}
    elif panic:
        dumps = {"exit_status": None, "timed_out": False, "attempted": False,
                 "error": "Guest did not reconnect", "files": []}
    collect_qmp()
    if monitor is not None:
        monitor.close()
    reset_seen = forced_reset or bool(monitor and monitor.resets)
    panic = panic or reset_seen
    new_serial = serial(offset)
    serial_panic = serial_panic or bool(re.search(
        r"(?:^|[\r\n])panic:|Fatal trap .*kernel mode", new_serial, re.I))
    panic = panic or serial_panic
    # Every ordinary run is strict, even for an exact native baseline pair.
    # Exemptions exist only in fresh up (before caller code) and controlled
    # image preparation, which never loads LKL.
    debug = analyze_debug_serial(new_serial, [])
    witness, assertion = debug["witness_detected"], debug["assertion_detected"]
    if boot_changed and recovery is None:
        recovery = "rebooted"
    evidence = None
    if panic or witness or assertion:
        evidence = bank_serial_findings(new_serial)
    if after.get("boottime") is not None and STATE.exists():
        try:
            state = json.loads(STATE.read_text())
            state["last_observation"] = after
            STATE.write_text(json.dumps(state) + "\n")
        except (OSError, ValueError) as error:
            observation_errors.append("Saving guest observation: " + str(error))
    sources = [name for name, present in (("serial", serial_panic), ("boottime_changed", boot_changed),
               ("vmcore_added", bool(new_vmcores)), ("qmp_reset", reset_seen)) if present]
    return {"command": command, "exit_status": status, "timed_out": timed_out,
            "stdout": stdout, "stderr": stderr, "panic_detected": panic, "panic_sources": sources,
            "non_utf8_output": binary_output,
            **({"transport_attempts": setup_attempts} if REQUEST.get("setup_transport") else {}),
            "boottime_before": before_boot, "boottime_after": after_boot,
            "observation_before": before, "observation_after": after,
            "new_vmcores": new_vmcores, "qmp_reset_detected": reset_seen,
            "qmp_reset_events": monitor.resets if monitor is not None else [],
            "recovery_budget_seconds": REQUEST["recovery_budget_seconds"],
            "observation_errors": observation_errors,
            **debug, "serial_evidence": evidence,
            "recovery": recovery, "recovery_error": recovery_error, "dumps": dumps,
            "duration_seconds": time.monotonic() - started, "serial_log_tail": new_serial[-16384:]}


def main():
    action = REQUEST["action"]
    if action == "room":                                # only looks: it waits for nobody and is not recorded
        available = require_room(validate_mem_mib(REQUEST["mem_mib"]), REQUEST["beside_mib"], REQUEST["free_mib"])
        print(json.dumps({"command": "room", "slot": SLOT, "exit_status": 0, "available_mib": available}), flush=True)
        return 0
    lock = (DIRECTORY / "lock").open("a")
    lock_acquired = acquire_slot_lock(lock, action)
    timeout = REQUEST.get("timeout", 300)
    if action == "up":
        forwards = REQUEST.get("forwards", [])
        if not isinstance(forwards, list) or any(
            not isinstance(pair, list) or len(pair) != 2 or
            any(type(port) is not int or not 1 <= port <= 65535 for port in pair)
            for pair in forwards
        ):
            raise ValueError("forwards must be numeric host/guest TCP port pairs")
        if any(pair[0] in (2310, 2320, 2330, 2340, 2350, 2360) for pair in forwards):
            raise ValueError("forward host port is reserved for management SSH")
        forwards.sort()
        if len({pair[0] for pair in forwards}) != len(forwards):
            raise ValueError("forward host ports must be unique")
        created = start(REQUEST["tier"], timeout, forwards, REQUEST.get("cpu_model", "host"),
                        REQUEST.get("mem_mib", DEFAULT_MEM_MIB), REQUEST.get("smp", DEFAULT_SMP),
                        REQUEST.get("base_image"), REQUEST.get("data_disk") or (), REQUEST.get("usb_stick"), REQUEST.get("scratch_disk") or ())
        state = json.loads(STATE.read_text())
        record = {"command": "up", "tier": REQUEST["tier"], "forwards": forwards,
                  "cpu_model": configured_cpu_model(state), "mem_mib": configured_mem_mib(state),
                  "smp": configured_smp(state),
                  "qmp_sockets": state.get("qmp_sockets", {"harness": str(DIRECTORY / "qmp.sock"), "external": None}),
                  "exit_status": 0, "timed_out": False}
        if created:
            manifest = json.loads((BASE / "images/SHA256.json").read_text())
            baseline = manifest[REQUEST["tier"]].get("witness_baseline", [])
            boot_serial = serial(0)
            debug = analyze_debug_serial(boot_serial, baseline, allow_baseline=True)
            record.update(debug, serial_log_tail=boot_serial[-16384:])
            if debug["witness_observed"] or debug["assertion_detected"]:
                record["serial_evidence"] = bank_serial_findings(boot_serial)
    elif action in ("down", "reset"):
        record = shutdown(action, lock_acquired)
    elif action == "savecore":
        record = {"command": "savecore", "timed_out": False, **savecore(timeout)}
    else:
        command = REQUEST.get("command")
        if action == "kmod-build":
            directory = Path("/home/builder/lkl-kernel") / REQUEST["directory"]
            command = "su -m builder -c " + shlex.quote("make -C " + shlex.quote(str(directory)))
            REQUEST["setup_transport"] = True
        record = run(command, timeout)
    record.update({"slot": SLOT, "timestamp": datetime.datetime.now(datetime.timezone.utc).isoformat()})
    with (DIRECTORY / "records.jsonl").open("a") as output:
        output.write(json.dumps(record) + "\n")
    print(json.dumps(record), flush=True)
    return 0 if (record["exit_status"] == 0 and not any(record.get(key) for key in
                 ("panic_detected", "witness_detected", "assertion_detected"))) else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(json.dumps({"command": REQUEST["action"], "slot": SLOT, "exit_status": None,
                          "timed_out": isinstance(error, (TimeoutError, subprocess.TimeoutExpired)),
                          "error": str(error), "serial_log_tail": serial()[-16384:]}), flush=True)
        raise SystemExit(1)
