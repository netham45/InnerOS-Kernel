#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run copied i386/x64 fixtures through SSH (or a native reference executor)."""
import argparse
import asyncio
import json
import shlex
import sys
import time


async def collect(proc, command, started, leading=b"", timeout=180):
    pending = asyncio.create_task(proc.communicate())
    timed_out = False
    try:
        data, _ = await asyncio.wait_for(asyncio.shield(pending), timeout)
    except asyncio.TimeoutError:
        timed_out = True
        proc.kill()  # Only this fixture's exact transport PID.
        data, _ = await pending
    return {
        "command": command,
        "exit_status": proc.returncode,
        "timed_out": timed_out,
        "seconds": time.monotonic() - started,
        "output": (leading + data).decode(errors="replace"),
    }


async def run(args):
    directory = shlex.quote(args.directory)

    async def start(command):
        return await asyncio.create_subprocess_exec(
            *args.transport, command,
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT,
        )

    migration_command = f"exec timeout {args.seconds + 15} {directory}/ia32-migrate {args.seconds}"
    migration_started = time.monotonic()
    migration = await start(migration_command)
    leading = bytearray()
    ready = set()
    readiness_error = None
    try:
        async with asyncio.timeout(45):
            while len(ready) < 24:
                line = await migration.stdout.readline()
                if not line:
                    break
                leading.extend(line)
                if line.startswith(b"ia32 migrate thread="):
                    ready.add(int(line.split(b"thread=", 1)[1].split()[0]))
    except TimeoutError:
        readiness_error = "24 compat threads did not become ready within 45 seconds"
        migration.kill()
    if len(ready) != 24:
        result = await collect(migration, migration_command, migration_started, leading)
        return {"passed": False, "transport": args.transport,
                "readiness_error": readiness_error or "migration exited before all threads were ready",
                "ready_threads": sorted(ready), "migration": result}

    migration_result = asyncio.create_task(collect(
        migration, migration_command, migration_started, leading,
        timeout=args.seconds + 30,
    ))

    async def workload(command, timeout=180):
        started = time.monotonic()
        proc = await start(command)
        result = await collect(proc, command, started, timeout=timeout)
        result["finished_with_workers_running"] = migration.returncode is None
        return result

    semaphore = asyncio.Semaphore(4)

    async def probe(index):
        async with semaphore:
            result = await workload("exec /bin/true", timeout=20)
            result["index"] = index
            return result

    compat, native, *probes = await asyncio.gather(
        workload(f"exec timeout 150 {directory}/process-static fork-stress"),
        workload(f"exec timeout 150 {directory}/forkbench64 1 1024 /bin/true"),
        *(probe(i) for i in range(32)),
    )
    migrated = await migration_result
    passed = (
        migrated["exit_status"] == 0
        and "ia32 TLS migration PASS" in migrated["output"]
        and compat["exit_status"] == 0
        and "ia32 fork stress PASS (256 children)" in compat["output"]
        and all(r["exit_status"] == 0 and r["finished_with_workers_running"]
                for r in [compat, native, *probes])
    )
    return {"passed": passed, "transport": args.transport,
            "ready_threads": sorted(ready), "migration": migrated,
            "compat_fork_exec_256": compat, "x64_fork_exec_1024": native,
            "connection_probes_32_concurrency_4": probes}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", required=True, help="copied fixture directory on Linux")
    parser.add_argument("--seconds", type=int, default=90, choices=range(1, 301), metavar="1..300")
    parser.add_argument("--transport", nargs=argparse.REMAINDER, required=True,
                        help="last option: SSH argv through the target, or a native executor prefix")
    args = parser.parse_args()
    if not args.transport:
        parser.error("--transport needs an executor and its arguments")
    result = asyncio.run(run(args))
    print(json.dumps(result, indent=2))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
