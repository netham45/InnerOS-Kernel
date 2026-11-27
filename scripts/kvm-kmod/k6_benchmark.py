"""Build and measure the real static Linux getppid percentile fixture."""

import hashlib
import json
import math
import os
from pathlib import Path
import shlex
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "fixtures/ps5-syscall-bench/getppid_pct.c"
BENCHMARK_TIMEOUT_SECONDS = 120


def run_command(command, *, timeout, env=None, input=None):
    """Preserve actual exits; on timeout stop the complete local probe group."""
    process = subprocess.Popen(command, stdin=subprocess.PIPE if input is not None else subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env,
                               start_new_session=True)
    timed_out = False
    try:
        stdout, stderr = process.communicate(input=input, timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        stdout, stderr = process.communicate()
    return {"command": list(command), "exit_status": process.returncode, "timed_out": timed_out,
            "stdout": stdout.decode(errors="replace"), "stderr": stderr.decode(errors="replace")}


def succeeded(record):
    return record.get("exit_status") == 0 and not record.get("timed_out", False)


def build_benchmark(directory, *, compiler=None):
    """Always rebuild, retaining source/toolchain/binary provenance beside it."""
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    binary = directory / "getppid-linux"
    provenance = directory / "getppid-linux.provenance.json"
    binary.unlink(missing_ok=True)
    compiler = shlex.split(compiler or os.environ.get("CC", "cc"))
    version = run_command([*compiler, "--version"], timeout=30)
    command = [*compiler, "-O2", "-static", "-std=c11", "-Wall", "-Wextra", str(SOURCE), "-o", str(binary)]
    build = run_command(command, timeout=120) if succeeded(version) else None
    passed = succeeded(version) and build is not None and succeeded(build) and binary.is_file()
    record = {"source": str(SOURCE.relative_to(ROOT)),
              "source_sha256": hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
              "binary": str(binary), "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest() if passed else None,
              "toolchain": version, "build": build, "passed": passed}
    provenance.write_text(json.dumps(record, indent=2) + "\n")
    return record


def parse_measurement(stdout):
    try:
        report = json.loads(stdout.strip())
    except (ValueError, TypeError):
        return None
    if not isinstance(report, dict) or report.get("label") != "k6-getppid" or report.get("n") != 200000:
        return None
    fields = ("tsc_ns_per_tick", "min_ns", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "max_ns", "mean_ns")
    if any(type(report.get(key)) not in (int, float) or not math.isfinite(report[key]) or report[key] <= 0
           for key in fields):
        return None
    percentiles = [report[key] for key in ("min_ns", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "max_ns")]
    return report if percentiles == sorted(percentiles) else None


def run_benchmark(ssh, provenance, directory, *, runner=run_command):
    """Copy through SSH stdin, verify its digest, run before the poweroff probe."""
    directory = Path(directory)
    binary = Path(provenance["binary"])
    expected = provenance["binary_sha256"]
    if not provenance.get("passed") or hashlib.sha256(binary.read_bytes()).hexdigest() != expected:
        raise ValueError("getppid binary does not match its successful build provenance")
    remote = "/tmp/lkl-k6-getppid"
    deploy = runner([*ssh, f"umask 077; cat > {remote} && chmod 700 {remote} && sha256sum {remote}"],
                    timeout=60, input=binary.read_bytes())
    digest_ok = succeeded(deploy) and deploy["stdout"].split()[:1] == [expected]
    execution = cleanup = None
    measurement = None
    try:
        if digest_ok:
            execution = runner([*ssh, f"LC_ALL=C timeout -k 5 {BENCHMARK_TIMEOUT_SECONDS} {remote} k6-getppid"],
                               timeout=BENCHMARK_TIMEOUT_SECONDS + 15)
            if succeeded(execution):
                measurement = parse_measurement(execution["stdout"])
    finally:
        cleanup = runner([*ssh, f"rm -f {remote}"], timeout=30)
    result = {"provenance": provenance, "deploy": deploy, "guest_sha256_verified": digest_ok,
              "execution": execution, "measurement": measurement, "cleanup": cleanup,
              "passed": digest_ok and measurement is not None and succeeded(cleanup)}
    (directory / "getppid.json").write_text(json.dumps(result, indent=2) + "\n")
    return result
