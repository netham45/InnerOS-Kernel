#!/usr/bin/env python3
"""Build and seal a native FreeBSD debug kernel in an assigned harness slot.

Failed preparations retain their overlay and ownership record for --resume.
All command results, including expected SSH disconnects, are retained in --output.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time

from recovery_budget import RUN_RECOVERY_BUDGET_SECONDS
from debug_findings import classify_reports

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / "scripts/kvm-kmod.py"
GUEST_SCRIPT = "scripts/kvm-kmod/build-debug.sh"
OPTIONS = ("WITNESS", "INVARIANTS", "INVARIANT_SUPPORT", "DEADLKRES")

# This host-side helper does image bookkeeping, never invents a QEMU command.
# A stopped resume replays the command saved by the existing harness itself.
HOST_HELPER = r'''
import datetime
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import socket
import subprocess
import sys
import time

request = json.loads(sys.argv[1])
base = Path('/root/klkl')
slot_number = int(request['slot'])
slot = base / ('slot' + str(slot_number))
port = 2300 + slot_number * 10
images = base / 'images'
tier = request['tier']
base_tier = tier[:-1]
marker = slot / 'prepare-debug.json'
final = images / ('freebsd-' + tier + '.qcow2')
disk = slot / 'disk.qcow2'
archive = images / (base_tier + '-src.txz')
manifest = images / 'SHA256.json'
base_image = json.loads(manifest.read_text())[base_tier]
backing = Path(base_image['prepared_image'])
commands = []

def digest(path):
    value = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            value.update(block)
    return value.hexdigest()

def atomic_json(path, value):
    temporary = path.with_name(path.name + '.tmp-' + str(os.getpid()))
    try:
        with temporary.open('w') as output:
            json.dump(value, output, indent=2)
            output.write('\n')
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)

def invoke(command, timeout):
    started = time.monotonic()
    try:
        result = subprocess.run(command, capture_output=True, text=True,
                                timeout=timeout, check=False)
        row = dict(command=command, exit_status=result.returncode, timed_out=False,
                   stdout=result.stdout, stderr=result.stderr)
    except subprocess.TimeoutExpired as error:
        def text(value):
            return value.decode(errors='replace') if isinstance(value, bytes) else value or ''
        row = dict(command=command, exit_status=None, timed_out=True,
                   stdout=text(error.stdout), stderr=text(error.stderr))
    row['duration_seconds'] = time.monotonic() - started
    commands.append(row)
    if row['timed_out']:
        raise TimeoutError('host command timed out: ' + shlex.join(command))
    if row['exit_status'] != 0:
        raise RuntimeError('host command failed: ' + shlex.join(command))
    return row

def running():
    pidfile = slot / 'qemu.pid'
    try:
        pid = int(pidfile.read_text().strip())
        command = Path('/proc/' + str(pid) + '/cmdline').read_bytes()
        return str(disk).encode() in command
    except (OSError, ValueError):
        return False

def owned():
    value = json.loads(marker.read_text())
    if value.get('tier') != tier or value.get('backing') != str(backing):
        raise RuntimeError('slot ownership does not match requested debug tier')
    return value

def bank(value):
    directory = Path(value['bank'])
    directory.mkdir(parents=True, exist_ok=True)
    for name in ('serial.log', 'records.jsonl', 'state.json', 'prepare-debug.json'):
        source = slot / name
        if source.exists():
            shutil.copy2(source, directory / name)
    if 'report' in request:
        report = request['report']
        attempt = report['started'].replace(':', '')
        atomic_json(directory / ('controller-' + attempt + '.json'), report)
        atomic_json(directory / 'controller.json', report)
    return str(directory)

def baseline_fields(profile, source_sha256):
    if profile['src_sha256'] != source_sha256:
        raise RuntimeError('native baseline belongs to another source archive')
    evidence = Path(profile['source_serial']).resolve()
    if not evidence.is_relative_to(base):
        raise RuntimeError('baseline evidence is outside /root/klkl')
    return dict(witness_baseline=profile['witness_baseline'],
                witness_baseline_provenance=dict(source_serial=str(evidence),
                                                serial_sha256=digest(evidence),
                                                src_sha256=source_sha256,
                                                scope='fresh boot and image preparation before LKL only'))


def operation():
    action = request['action']
    if action == 'record-baseline':
        target = request['target_tier']
        with (images / 'SHA256.json.lock').open('a') as manifest_lock:
            fcntl.flock(manifest_lock, fcntl.LOCK_EX)
            rows = json.loads(manifest.read_text())
            fields = baseline_fields(request['profile'], rows[target]['src_sha256'])
            rows[target].update(fields)
            atomic_json(manifest, rows)
        return dict(tier=target, **fields)
    if action == 'claim':
        if final.exists():
            raise RuntimeError('refusing to overwrite published image: ' + str(final))
        rows = json.loads(manifest.read_text())
        if tier in rows:
            raise RuntimeError('debug tier already has a manifest row')
        expected = rows[base_tier]['src_sha256']
        if not isinstance(expected, str) or len(expected) != 64 or any(c not in '0123456789abcdef' for c in expected.lower()):
            raise ValueError('invalid source checksum in SHA256.json')
        expected = expected.lower()
        actual = digest(archive)
        if actual != expected:
            raise RuntimeError('host source archive SHA256 mismatch')
        if base_image.get('management_port') != 2200 or not backing.is_file() or backing.stat().st_mode & 0o222:
            raise RuntimeError('prepared backing must be immutable and use management SSH on port 2200')
        if request['resume']:
            value = owned()
            if value.get('source_sha256') != expected:
                raise RuntimeError('resume source checksum differs from original preparation')
        else:
            if disk.exists() or running():
                raise RuntimeError('slot already has an overlay; use --resume for an owned debug build, or explicitly reset the slot first')
            if marker.exists():
                previous = json.loads(marker.read_text())
                if previous.get('stage') != 'sealed':
                    raise RuntimeError('unfinished debug ownership exists; use --resume')
            stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')
            value = dict(tier=tier, base_tier=base_tier, backing=str(backing),
                         source_sha256=expected, stage='claimed',
                         bank=str(images / ('debug-build-' + tier + '-' + stamp)))
            atomic_json(marker, value)
        return dict(ownership=value, source_sha256=expected, image=str(final))
    value = owned()
    if action == 'resume':
        if final.exists():
            raise RuntimeError('refusing to restart a published debug image')
        if not disk.exists() or running():
            return dict(running=running(), overlay_present=disk.exists())
        state = json.loads((slot / 'state.json').read_text())
        command = state['command']
        if state.get('tier') != base_tier or state.get('forwards', []) != []:
            raise RuntimeError('saved harness state does not match debug preparation')
        if not isinstance(command, list) or not command or Path(command[0]).name != 'qemu-system-x86_64':
            raise RuntimeError('saved harness command is not a QEMU command')
        # Replay only the exact assigned-slot disk/console/SSH configuration.
        required = ['klkl-slot' + str(slot_number), 'file=' + str(disk) + ',format=qcow2,if=virtio',
                    'user,id=n0,ipv6=off,hostfwd=tcp:127.0.0.1:' + str(port) + '-:2200',
                    'unix:' + str(slot / 'qmp.sock') + ',server=on,wait=off',
                    str(slot / 'qemu.pid')]
        if any(item not in command for item in required):
            raise RuntimeError('saved command is not the expected unforwarded assigned-slot harness configuration')
        info = json.loads(invoke(['qemu-img', 'info', '--output=json', str(disk)], 60)['stdout'])
        if info.get('full-backing-filename', info.get('backing-filename')) != str(backing):
            raise RuntimeError('resume overlay has unexpected backing image')
        serial_log = slot / 'serial.log'
        if serial_log.exists():
            stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')
            shutil.copy2(serial_log, Path(bank(value)) / ('serial-before-resume-' + stamp + '.log'))
        (slot / 'qemu.pid').unlink(missing_ok=True)
        invoke(command, 60)
        return dict(running=running(), overlay_present=True)
    if action == 'transfer':
        if not running():
            raise RuntimeError('assigned slot is not running')
        ssh = ['ssh', '-i', str(base / 'id_ed25519'), '-o', 'BatchMode=yes',
               '-o', 'IdentitiesOnly=yes', '-o', 'StrictHostKeyChecking=no',
               '-o', 'UserKnownHostsFile=/dev/null', '-o', 'ConnectTimeout=10',
               '-o', 'ServerAliveInterval=10', '-o', 'ServerAliveCountMax=3', '-p', str(port)]
        invoke(['rsync', '-aS', '-e', shlex.join(ssh), '--', str(archive),
                'root@127.0.0.1:/tmp/klkl-src.txz'], request['timeout'])
        value['stage'] = 'building'
        atomic_json(marker, value)
        return dict(source_sha256=value['source_sha256'])
    if action == 'wait-stopped':
        deadline = time.monotonic() + request['timeout']
        serial = None
        try:
            while running():
                if time.monotonic() >= deadline:
                    raise TimeoutError('guest did not power off; overlay retained without QMP quit')
                if serial is None:
                    candidate = socket.socket(socket.AF_UNIX)
                    candidate.settimeout(1)
                    try:
                        candidate.connect(str(slot / 'serial.sock'))
                        serial = candidate
                    except OSError:
                        candidate.close()
                        time.sleep(0.2)
                        continue
                try:
                    if not serial.recv(65536):
                        serial.close()
                        serial = None
                        time.sleep(0.1)
                except socket.timeout:
                    pass
                except OSError:
                    serial.close()
                    serial = None
            value['stage'] = 'closed'
            atomic_json(marker, value)
            return dict(running=False, bank=bank(value))
        finally:
            if serial is not None:
                serial.close()
    if action == 'bank':
        return dict(bank=bank(value), running=running())
    if action == 'seal':
        if running():
            raise RuntimeError('refusing to seal while QEMU is running')
        if value.get('stage') != 'closed':
            raise RuntimeError('clean guest shutdown has not been observed')
        if final.exists():
            raise RuntimeError('refusing to overwrite published image')
        info = json.loads(invoke(['qemu-img', 'info', '--output=json', str(disk)], 60)['stdout'])
        if info.get('format') != 'qcow2' or info.get('full-backing-filename', info.get('backing-filename')) != str(backing):
            raise RuntimeError('debug overlay has unexpected format/backing')
        metadata = request['metadata']
        image_hash = digest(disk)
        # The manifest has its own lock because its other image rows are shared.
        with (images / 'SHA256.json.lock').open('a') as manifest_lock:
            fcntl.flock(manifest_lock, fcntl.LOCK_EX)
            rows = json.loads(manifest.read_text())
            if tier in rows:
                raise RuntimeError('refusing to replace an existing debug manifest row')
            rows[tier] = dict(prepared_sha256=image_hash, prepared_image=str(final),
                             prepared_backing=str(backing), management_port=2200, src_sha256=value['source_sha256'],
                             kernel_sha256=metadata['kernel_sha256'], kernel_ident=metadata['kernel_ident'],
                             kernel_config=metadata['kernel_ident'], options=metadata['options'],
                             metadata=metadata, runtime=request['runtime'],
                             build_records=value['bank'])
            rows[tier].update(baseline_fields(request['profile'], value['source_sha256']))
            disk.chmod(0o444)
            # The destination is on the same filesystem; publishing is atomic.
            os.rename(disk, final)
            atomic_json(manifest, rows)
        value.update(stage='sealed', prepared_image=str(final), prepared_sha256=image_hash)
        atomic_json(marker, value)
        return dict(image=str(final), prepared_sha256=image_hash, bank=bank(value),
                    manifest_row=rows[tier])
    raise ValueError('unknown host action: ' + action)

started = time.monotonic()
row = dict(command=request['action'], exit_status=None, timed_out=False, stdout='', stderr='')
try:
    slot.mkdir(parents=True, exist_ok=True)
    with (slot / 'lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        row['result'] = operation()
    row['exit_status'] = 0
except Exception as error:
    row['error'] = str(error)
    row['stderr'] = str(error)
    row['exit_status'] = 1
    row['timed_out'] = isinstance(error, (TimeoutError, subprocess.TimeoutExpired))
row['commands'] = commands
row['duration_seconds'] = time.monotonic() - started
print(json.dumps(row), flush=True)
sys.exit(0 if row['exit_status'] == 0 and not row['timed_out'] else 1)
'''


class PreparationError(RuntimeError):
    pass


def timestamp() -> str:
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def positive(value: str) -> int:
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("must be positive")
    return number


class Controller:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.baseline_profile = json.loads((ROOT / "scripts/kvm-kmod/debug-baselines.json").read_text())[args.tier]
        self.kernel_ident = "KLKLMEMGUARD" if args.tier == "14m" else "KLKLDEBUG"
        self.report = {
            "tier": args.tier, "base_tier": args.tier[:-1], "slot": args.slot,
            "jobs": args.jobs, "build_timeout_seconds": args.timeout,
            "resume": args.resume, "started": timestamp(), "records": [],
            "exit_status": None, "timed_out": False,
        }
        self.claimed = False

    def save(self) -> None:
        output = self.args.output
        output.parent.mkdir(parents=True, exist_ok=True)
        temporary = output.with_name(output.name + ".tmp-" + str(os.getpid()))
        try:
            temporary.write_text(json.dumps(self.report, indent=2) + "\n")
            os.replace(temporary, output)
        finally:
            temporary.unlink(missing_ok=True)

    def execute(self, command: list[str], timeout: int, source: str | None = None) -> dict:
        started = time.monotonic()
        transport = {"command": command, "timeout_seconds": timeout,
                     "timestamp": timestamp()}
        try:
            result = subprocess.run(command, cwd=ROOT, input=source, capture_output=True,
                                    text=True, timeout=timeout, check=False)
            transport.update(exit_status=result.returncode, timed_out=False,
                             stdout=result.stdout, stderr=result.stderr)
        except subprocess.TimeoutExpired as error:
            def text(value):
                return value.decode(errors="replace") if isinstance(value, bytes) else value or ""
            transport.update(exit_status=None, timed_out=True,
                             stdout=text(error.stdout), stderr=text(error.stderr))
        except OSError as error:
            transport.update(exit_status=None, timed_out=False, stdout="", stderr=str(error))
        transport["duration_seconds"] = time.monotonic() - started
        try:
            row = json.loads(transport["stdout"])
            if not isinstance(row, dict) or "exit_status" not in row or "timed_out" not in row:
                raise ValueError("command did not return a status record")
        except (ValueError, TypeError):
            row = {"command": command, "exit_status": transport["exit_status"],
                   "timed_out": transport["timed_out"], "stdout": transport["stdout"],
                   "stderr": transport["stderr"], "invalid_json_record": True}
        row.setdefault("stdout", "")
        row.setdefault("stderr", "")
        row["transport"] = transport
        self.report["records"].append(row)
        self.save()
        print(json.dumps(row), flush=True)
        return row

    @staticmethod
    def expected_reboot(row: dict) -> bool:
        sources = row.get("panic_sources") or []
        return (bool(row.get("panic_detected")) and bool(sources)
                and set(sources) <= {"boottime_changed", "qmp_reset"}
                and not row.get("new_vmcores") and not row.get("recovery_error")
                and row.get("recovery") != "qmp_reset")

    def require(self, row: dict, statuses=(0,), allow_reboot=False) -> dict:
        transport = row["transport"]
        expected = allow_reboot and self.expected_reboot(row)
        native_baseline = False
        if (allow_reboot and row.get("command") in ("shutdown -r now", "shutdown -p now")
                and row.get("witness_detected") and (not row.get("panic_detected") or expected)):
            reports = [dict(report, baseline_eligible=True) for report in row.get("witness_reports", [])]
            classified = classify_reports(reports, self.baseline_profile["witness_baseline"])
            native_baseline = bool(reports) and not classified["witness_detected"]
            if native_baseline:
                row["native_baseline_accepted_for_image_preparation"] = classified["witness_baseline_matches"]
                self.save()
        if (row.get("invalid_json_record") or row.get("timed_out") or transport["timed_out"]
                or row.get("exit_status") not in statuses
                or (row.get("panic_detected") and not expected)
                or (row.get("witness_detected") and not native_baseline) or row.get("assertion_detected")
                or transport["exit_status"] not in (0, 1)):
            raise PreparationError("command failed; see output records: " + str(row.get("command")))
        if row["exit_status"] == 0 and transport["exit_status"] != 0 and not (expected or native_baseline):
            raise PreparationError("command transport failed despite successful nested status")
        return row

    def host(self, action: str, host_timeout=120, **fields) -> dict:
        request = {"action": action, "tier": self.args.tier, "slot": self.args.slot, **fields}
        command = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                   "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=4",
                   "kvmhost", "python3 -"]
        # Large build logs belong on stdin, not in an SSH command-line argument.
        source = HOST_HELPER.replace("request = json.loads(sys.argv[1])",
                                     "request = " + repr(request), 1)
        return self.require(self.execute(command, host_timeout, source))

    def harness(self, action: str, *extra: str, timeout=300, check=True) -> dict:
        command = [sys.executable, str(HARNESS), action, "--slot", str(self.args.slot)]
        if action in ("up", "run"):
            command += ["--timeout", str(timeout)]
        row = self.execute(command + list(extra),
                           timeout + (RUN_RECOVERY_BUDGET_SECONDS if action == "run" else 90))
        return self.require(row) if check else row

    def run(self, command: str, timeout=60, check=True) -> dict:
        return self.harness("run", "--", command, timeout=timeout, check=check)

    def prepare(self) -> None:
        claim = self.host("claim", host_timeout=600, resume=self.args.resume)["result"]
        self.claimed = True
        self.report["ownership"] = claim["ownership"]
        source_hash = claim["source_sha256"]
        if source_hash != self.baseline_profile["src_sha256"]:
            raise PreparationError("source archive differs from the recorded native baseline")
        self.save()
        if self.args.resume:
            self.host("resume")
        else:
            # Claim refused any existing overlay; reset only clears stale slot state.
            self.harness("reset")
        self.harness("up", "--tier", self.args.tier[:-1], timeout=600)
        original_boot = self.run("sysctl -n kern.boottime")["stdout"].strip()
        if not original_boot:
            raise PreparationError("original kern.boottime is empty")
        self.report["original_boot"] = original_boot
        reuse_build = False
        if self.args.resume:
            prior = self.run("cat /var/db/klkl-debug-kernel.json", check=False)
            self.require(prior, statuses=(0, 1))
            if prior["exit_status"] == 0:
                built = json.loads(prior["stdout"])
                if (built.get("source_sha256") == source_hash and built.get("kernel_ident") == self.kernel_ident
                        and built.get("exit_status") == 0 and built.get("timed_out") is False):
                    actual = self.run("sha256 -q /boot/kernel/kernel")["stdout"].strip()
                    reuse_build = actual == built.get("kernel_sha256")
        self.report["completed_kernel_build_reused"] = reuse_build
        if not reuse_build:
            self.host("transfer", host_timeout=self.args.timeout + 30, timeout=self.args.timeout)
            self.run("test \"$(sha256 -q /tmp/klkl-src.txz)\" = " + shlex.quote(source_hash), timeout=600)
            self.harness("sync", GUEST_SCRIPT, timeout=300)
            guest_path = "/home/builder/lkl-kernel/" + GUEST_SCRIPT
            build = "env " + shlex.join([
                "DEBUG_TIER=" + self.args.tier, "JOBS=" + str(self.args.jobs),
                "SOURCE_SHA256=" + source_hash, "sh", guest_path,
            ])
            self.run(build, timeout=self.args.timeout)
        reboot = self.run("shutdown -r now", timeout=45, check=False)
        self.require(reboot, statuses=(0, 255), allow_reboot=True)
        deadline = time.monotonic() + 600
        while time.monotonic() < deadline:
            probe = self.run("sysctl -n kern.boottime", timeout=10, check=False)
            if any(probe.get(key) for key in ("panic_detected", "witness_detected", "assertion_detected")):
                self.require(probe, statuses=(0, 255), allow_reboot=True)
            transport = probe["transport"]
            if (not probe.get("invalid_json_record") and probe["exit_status"] == 0
                    and not probe["timed_out"]
                    and (transport["exit_status"] == 0 or self.expected_reboot(probe))
                    and not transport["timed_out"]):
                boot = probe["stdout"].strip()
                if boot and boot != original_boot:
                    self.report["debug_boot"] = boot
                    break
            time.sleep(2)
        else:
            raise TimeoutError("debug reboot did not yield a changed boot identity and ready SSH")
        ident = self.run("uname -i")["stdout"].strip()
        expected_ident = self.kernel_ident
        required_options = (*OPTIONS, "DEBUG_MEMGUARD") if self.args.tier == "14m" else OPTIONS
        if ident != expected_ident:
            raise PreparationError("running kernel ident is not " + expected_ident + ": " + ident)
        configuration = self.run("sysctl -n kern.conftxt")["stdout"]
        for option in required_options:
            if not re.search(r"^\s*options\s+\"?" + option + r"\"?(?:\s|$)", configuration, re.M):
                raise PreparationError("running kernel lacks required option " + option)
        witness = self.run("sysctl -n debug.witness.watch")["stdout"].strip()
        if witness != "1":
            raise PreparationError("WITNESS runtime checking is not enabled: " + witness)
        metadata = json.loads(self.run("cat /var/db/klkl-debug-kernel.json")["stdout"])
        if (not isinstance(metadata, dict) or metadata.get("source_sha256") != source_hash
                or metadata.get("kernel_ident") != expected_ident
                or str(metadata.get("base_tier")) != self.args.tier[:-1]
                or type(metadata.get("exit_status")) is not int or metadata["exit_status"] != 0
                or metadata.get("timed_out") is not False
                or not isinstance(metadata.get("options"), list)
                or not all(option in metadata["options"] for option in required_options)
                or not re.fullmatch(r"[0-9a-fA-F]{64}", str(metadata.get("kernel_sha256", "")))
                or not isinstance(metadata.get("object_dir"), str)
                or not metadata["object_dir"].startswith("/")):
            raise PreparationError("guest kernel metadata does not satisfy the debug-tier contract")
        actual_kernel_hash = self.run("sha256 -q /boot/kernel/kernel")["stdout"].strip()
        if actual_kernel_hash != metadata["kernel_sha256"]:
            raise PreparationError("installed kernel hash differs from build metadata")
        runtime = {"kernel_ident": ident, "kern_conftxt": configuration,
                   "debug.witness.watch": witness, "kern.boottime": self.report["debug_boot"]}
        if self.args.tier == "14m":
            descriptor = self.run("sysctl -n vm.memguard.desc")["stdout"].strip()
            if descriptor != "lkl":
                raise PreparationError("boot-time MEMGUARD descriptor is not lkl: " + descriptor)
            runtime["vm.memguard.desc"] = descriptor
        self.report.update(metadata=metadata, runtime=runtime)
        self.save()
        shutdown = self.run("shutdown -p now", timeout=45, check=False)
        self.require(shutdown, statuses=(0, 255), allow_reboot=True)
        self.host("wait-stopped", host_timeout=330, timeout=300)
        # down is now bookkeeping only: QEMU was observed exited, so no QMP quit.
        self.harness("down")
        self.host("bank", report=self.report)
        sealed = self.host("seal", host_timeout=1800, metadata=metadata, runtime=runtime,
                           profile=dict(self.baseline_profile,
                                        source_serial=self.report["ownership"]["bank"] + "/serial.log"))["result"]
        self.report.update(image=sealed["image"], prepared_sha256=sealed["prepared_sha256"],
                           bank=sealed["bank"], manifest_row=sealed["manifest_row"])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tier", choices=("14d", "11d", "14m"), required=True)
    parser.add_argument("--slot", type=int, choices=range(1, 7), default=1)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--jobs", type=positive, default=2)
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--timeout", type=positive, default=14400,
                        help="explicit guest build/transfer deadline in seconds (default: 14400)")
    args = parser.parse_args()
    controller = Controller(args)
    controller.save()
    status = 1
    try:
        controller.prepare()
        status = 0
    except (PreparationError, OSError, ValueError, KeyError, TimeoutError, KeyboardInterrupt) as error:
        controller.report["error"] = str(error) or type(error).__name__
        controller.report["timed_out"] = isinstance(error, TimeoutError) or any(
            row.get("timed_out") or row["transport"]["timed_out"]
            for row in controller.report["records"])
        print(controller.report["error"], file=sys.stderr, flush=True)
    finally:
        controller.report.update(exit_status=status, finished=timestamp())
        controller.save()
        if controller.claimed:
            try:
                controller.host("bank", report=controller.report)
            except (PreparationError, OSError, ValueError) as error:
                controller.report["bank_error"] = str(error)
                controller.save()
    return status


if __name__ == "__main__":
    raise SystemExit(main())
