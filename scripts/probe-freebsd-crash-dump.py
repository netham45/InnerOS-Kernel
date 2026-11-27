#!/usr/bin/env python3
"""Build and run the native FreeBSD crash-dump fixture, then decode its dumps."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import sys
import struct
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from crash_dump_read import (  # noqa: E402
    HEADER,
    FOOTER_TYPE,
    MAGIC,
    RECORD_HEADER,
    MAXIMUM_SIZE,
    DumpFormatError,
    VERSION,
    decode_dump,
)


def _run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, text=True, capture_output=True, check=False, **kwargs)


def _dump_files(directory: Path) -> list[Path]:
    result: list[Path] = []
    for candidate in sorted(directory.iterdir()):
        if not candidate.is_file() or candidate.stat().st_size < len(MAGIC):
            continue
        with candidate.open("rb") as stream:
            if stream.read(len(MAGIC)) == MAGIC:
                result.append(candidate)
    return result

def _case_rows(output: str) -> list[dict[str, object]]:
    rows = [json.loads(line) for line in output.splitlines() if line]
    return [row for row in rows if "case" in row and "role" in row]


def _file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            digest.update(block)
    return digest.hexdigest()


def _encoded_record(
    record_type: int, payload: bytes, index: int, address: int = 0
) -> bytes:
    header = RECORD_HEADER.pack(
        record_type,
        len(payload),
        index,
        address,
        zlib.crc32(payload) & 0xFFFFFFFF,
        0,
        0,
    )
    return header + payload


def _decoder_validation() -> dict[str, str]:
    header = HEADER.pack(
        MAGIC, VERSION, HEADER.size, MAXIMUM_SIZE, 101, 3, 11, 0x1234, 0x5678
    )
    metadata = struct.pack("<qQQQQQQQ", -1, 0, 1024, 1, 8192, 4, 55, 64)
    identity = 5 | (6 << 8) | (0x12345678 << 16) | (3 << 48)
    event_payload = struct.pack(
        "<QQQQQQQQQQQQQQQQ",
        7, identity, 1, 2, 3, 7, 0, 9,
        8, identity, 4, 5, 6, 0, 1, 4,
    )
    prefix = (
        header
        + _encoded_record(1, metadata, 0)
        + _encoded_record(0x10203040, b"unknown-record", 1)
        + _encoded_record(9, struct.pack("<QQ", 0x1234, 0x5678), 2)
        + _encoded_record(11, event_payload, 3)
    )
    footer = _encoded_record(FOOTER_TYPE, hashlib.sha256(prefix).digest(), 4)

    with tempfile.TemporaryDirectory(prefix="lkl-dump-decoder-") as temporary:
        directory = Path(temporary)
        complete = directory / "complete.dmp"
        complete.write_bytes(prefix + footer + bytes(128))
        decoded = decode_dump(complete)
        if decoded["status"] != "COMPLETE":
            raise DumpFormatError("valid footer was not accepted")
        if decoded["records"][1]["type_name"] != "unknown":
            raise DumpFormatError("unknown record was not skipped")
        event_record = decoded["records"][3]
        first_event, second_event = event_record["events"]
        if (
            event_record["snapshot_consistency"] != "BEST_EFFORT"
            or event_record["dropped_total"] != 13
            or event_record["committed_candidates"] != 1
            or event_record["torn_candidates"] != 1
            or not first_event["candidate_committed"]
            or first_event["torn"]
            or first_event["phase"] != 5
            or first_event["side"] != 6
            or first_event["step"] != 0x12345678
            or first_event["role"] != 3
            or second_event["candidate_committed"]
            or not second_event["torn"]
        ):
            raise DumpFormatError("runtime event decoding mismatch")

        partial = directory / "partial.dmp"
        partial.write_bytes(prefix + bytes(128))
        partial_decoded = decode_dump(partial)
        if partial_decoded["status"] != "PARTIAL":
            raise DumpFormatError("footerless prefix was marked complete")

        bad_crc = directory / "bad-crc.dmp"
        damaged = bytearray(prefix + footer)
        damaged[HEADER.size + RECORD_HEADER.size] ^= 1
        bad_crc.write_bytes(damaged)
        try:
            decode_dump(bad_crc)
        except DumpFormatError as error:
            if "CRC32" not in str(error):
                raise
        else:
            raise DumpFormatError("damaged record CRC was accepted")

        bad_sha = directory / "bad-sha.dmp"
        wrong_digest = bytes(hashlib.sha256().digest_size)
        bad_sha.write_bytes(prefix + _encoded_record(FOOTER_TYPE, wrong_digest, 4))
        try:
            decode_dump(bad_sha)
        except DumpFormatError as error:
            if "footer SHA256" not in str(error):
                raise
        else:
            raise DumpFormatError("damaged footer SHA was accepted")

        trailing = directory / "bad-tail.dmp"
        trailing.write_bytes(prefix + footer + b"x")
        try:
            decode_dump(trailing)
        except DumpFormatError as error:
            if "nonzero trailing" not in str(error):
                raise
        else:
            raise DumpFormatError("nonzero post-footer tail was accepted")
    return {
        "complete": "accepted",
        "partial": "recovered_not_complete",
        "crc_corruption": "rejected",
        "sha_corruption": "rejected",
        "post_footer_bytes": "rejected",
        "unknown_record": "skipped",
        "runtime_events": "decoded_best_effort",
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument(
        "--keep-directory",
        type=Path,
        help="copy validated dump slots to this new or empty directory",
    )
    parser.add_argument(
        "--build-output",
        type=Path,
        default=ROOT / "build/freebsd_crash_dump",
        help="path for the native fixture executable",
    )
    args = parser.parse_args(argv)

    if platform.system() != "FreeBSD":
        print("probe-freebsd-crash-dump.py: native FreeBSD is required", file=sys.stderr)
        return 2

    standalone = ROOT / "host/freebsd/crash_dump_standalone.c"
    if not standalone.is_file():
        print(f"probe-freebsd-crash-dump.py: missing {standalone}", file=sys.stderr)
        return 2

    output = args.build_output.resolve()
    off_output = output.with_name(output.name + "-off")
    output.parent.mkdir(parents=True, exist_ok=True)
    common_flags = [
        args.cc,
        "-std=gnu11",
        "-O2",
        "-g",
        "-fno-omit-frame-pointer",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Ihost/freebsd",
        "probes/freebsd_crash_dump.c",
    ]
    enabled_command = common_flags + [
        "-DLKL_CRASH_DUMP=1",
        "-DLKL_CRASH_DUMP_STANDALONE=1",
        "host/freebsd/crash_dump_standalone.c",
        "-pthread",
        "-o",
        str(output),
    ]
    off_command = common_flags + [
        "-DLKL_CRASH_DUMP=0",
        "-pthread",
        "-o",
        str(off_output),
    ]
    for command in (enabled_command, off_command):
        build = _run(command, cwd=ROOT)
        if build.returncode != 0:
            sys.stdout.write(build.stdout)
            sys.stderr.write(build.stderr)
            return build.returncode

    try:
        decoder_checks = _decoder_validation()
    except (OSError, DumpFormatError) as error:
        print(
            f"probe-freebsd-crash-dump.py: decoder validation failed: {error}",
            file=sys.stderr,
        )
        return 1

    with tempfile.TemporaryDirectory(prefix="lkl-crash-dump-") as temporary:
        root = Path(temporary)
        dump_directory = root / "normal"
        off_directory = root / "off"
        admission_directory = root / "admission-rejected"
        slot_directory = root / "slots"
        for directory in (
            dump_directory,
            off_directory,
            admission_directory,
            slot_directory,
        ):
            directory.mkdir(mode=0o700)

        environment = os.environ.copy()
        environment["LKL_CRASH_DIRECTORY"] = str(dump_directory)
        print(json.dumps({"proof_stage": "enabled_real_faults", "fixture_only": True}))
        fixture = _run([str(output)], cwd=ROOT, env=environment)
        sys.stdout.write(fixture.stdout)
        sys.stderr.write(fixture.stderr)
        if fixture.returncode != 0:
            return fixture.returncode
        try:
            case_rows = _case_rows(fixture.stdout)
            cases = {int(row["role"]): row for row in case_rows}
        except (KeyError, TypeError, ValueError, json.JSONDecodeError) as error:
            print(
                f"probe-freebsd-crash-dump.py: invalid fixture output: {error}",
                file=sys.stderr,
            )
            return 1
        if len(case_rows) != 3 or set(cases) != {1, 2, 3}:
            print(
                f"probe-freebsd-crash-dump.py: fixture emitted roles {sorted(cases)}",
                file=sys.stderr,
            )
            return 1
        if any(row.get("kind") != "signal" for row in case_rows):
            print(
                "probe-freebsd-crash-dump.py: a real-fault case did not preserve signal death",
                file=sys.stderr,
            )
            return 1
        if int(cases[1]["value"]) != signal.SIGABRT:
            print(
                "probe-freebsd-crash-dump.py: supervisor did not die from SIGABRT",
                file=sys.stderr,
            )
            return 1

        files = _dump_files(dump_directory)
        if len(files) != 3:
            print(
                f"probe-freebsd-crash-dump.py: expected 3 written slots, found {len(files)}",
                file=sys.stderr,
            )
            return 1
        try:
            decoded = [decode_dump(path) for path in files]
        except (OSError, DumpFormatError) as error:
            print(
                f"probe-freebsd-crash-dump.py: decoder rejected dump: {error}",
                file=sys.stderr,
            )
            return 1
        roles = {int(item["header"]["role"]) for item in decoded}
        if roles != {1, 2, 3}:
            print(
                f"probe-freebsd-crash-dump.py: unexpected role set {sorted(roles)}",
                file=sys.stderr,
            )
            return 1
        expected_events = {
            1: (2, 12, 0x2002, 201, 202, 203),
            2: (3, 13, 0x3003, 301, 302, 303),
            3: (1, 11, 0x1001, 101, 102, 103),
        }
        runtime_evidence = {}
        for item in decoded:
            role = int(item["header"]["role"])
            case = cases[role]
            if item["header"]["pid"] != case["pid"]:
                print(
                    f"probe-freebsd-crash-dump.py: role {role} PID does not match wait record",
                    file=sys.stderr,
                )
                return 1
            if item["header"]["signal"] != case["value"]:
                print(
                    f"probe-freebsd-crash-dump.py: role {role} signal does not match wait record",
                    file=sys.stderr,
                )
                return 1
            types = {record["type"] for record in item["records"]}
            if item["status"] != "COMPLETE":
                print(f"probe-freebsd-crash-dump.py: partial {item['path']}", file=sys.stderr)
                return 1
            if item["file_size"] != MAXIMUM_SIZE:
                print(
                    f"probe-freebsd-crash-dump.py: slot is not preallocated: {item['path']}",
                    file=sys.stderr,
                )
                return 1
            required = {1, 2, 5, 9, 11, FOOTER_TYPE}
            if not required.issubset(types):
                print(
                    f"probe-freebsd-crash-dump.py: {item['path']} lacks record types "
                    f"{sorted(required - types)}",
                    file=sys.stderr,
                )
                return 1
            runtime_records = [
                record for record in item["records"] if record["type"] == 11
            ]
            events = [
                event for record in runtime_records for event in record["events"]
            ]
            committed = [
                event for event in events if event["candidate_committed"]
            ]
            expected = expected_events[role]
            if (
                len(events) != 256
                or len(committed) != 1
                or any(
                    record["snapshot_consistency"] != "BEST_EFFORT"
                    for record in runtime_records
                )
                or any(event["torn"] for event in events)
                or sum(event["dropped"] for event in events) != 0
                or (
                    committed[0]["phase"],
                    committed[0]["side"],
                    committed[0]["step"],
                    committed[0]["a"],
                    committed[0]["b"],
                    committed[0]["c"],
                ) != expected
                or committed[0]["role"] != role
            ):
                print(
                    f"probe-freebsd-crash-dump.py: role {role} runtime-event mismatch",
                    file=sys.stderr,
                )
                return 1
            runtime_evidence[str(role)] = {
                "entries": len(events),
                "committed_candidates": len(committed),
                "torn": 0,
                "dropped": 0,
                "snapshot_consistency": "BEST_EFFORT",
            }

        off_environment = os.environ.copy()
        off_environment["LKL_CRASH_DIRECTORY"] = str(off_directory)
        print(json.dumps({"proof_stage": "compile_knob_off", "fixture_only": True}))
        off_fixture = _run([str(off_output)], cwd=ROOT, env=off_environment)
        sys.stdout.write(off_fixture.stdout)
        sys.stderr.write(off_fixture.stderr)
        if off_fixture.returncode != 0:
            return off_fixture.returncode
        try:
            off_rows = _case_rows(off_fixture.stdout)
        except (TypeError, ValueError, json.JSONDecodeError) as error:
            print(
                f"probe-freebsd-crash-dump.py: invalid knob-off output: {error}",
                file=sys.stderr,
            )
            return 1
        off_cases = {int(row["role"]): row for row in off_rows}
        if (
            len(off_rows) != 3
            or set(off_cases) != {1, 2, 3}
            or any(row.get("kind") != "signal" for row in off_rows)
            or any(off_cases[role]["value"] != cases[role]["value"] for role in cases)
        ):
            print(
                "probe-freebsd-crash-dump.py: knob-off wait statuses changed",
                file=sys.stderr,
            )
            return 1
        if any(off_directory.iterdir()):
            print(
                "probe-freebsd-crash-dump.py: knob-off fixture created dump files",
                file=sys.stderr,
            )
            return 1

        admission_environment = os.environ.copy()
        admission_environment["LKL_CRASH_DIRECTORY"] = str(admission_directory)
        print(json.dumps({
            "proof_stage": "admission_rejected",
            "fixture_only": True,
            "parent_locks": 2,
        }))
        admission_fixture = _run(
            [str(output), "--admission-rejected"],
            cwd=ROOT,
            env=admission_environment,
        )
        sys.stdout.write(admission_fixture.stdout)
        sys.stderr.write(admission_fixture.stderr)
        if admission_fixture.returncode != 0:
            return admission_fixture.returncode
        try:
            admission_rows = _case_rows(admission_fixture.stdout)
        except (TypeError, ValueError, json.JSONDecodeError) as error:
            print(
                f"probe-freebsd-crash-dump.py: invalid admission output: {error}",
                file=sys.stderr,
            )
            return 1
        admission_files = sorted(admission_directory.iterdir())
        if (
            len(admission_rows) != 1
            or admission_rows[0].get("kind") != "signal"
            or int(admission_rows[0]["value"]) not in {signal.SIGSEGV, signal.SIGBUS}
            or len(admission_files) != 8
            or _dump_files(admission_directory)
            or any(path.suffix != ".part" for path in admission_files)
            or any(path.stat().st_size != MAXIMUM_SIZE for path in admission_files)
        ):
            print(
                "probe-freebsd-crash-dump.py: rejected admission changed death or wrote a dump",
                file=sys.stderr,
            )
            return 1
        for path in admission_files:
            with path.open("rb") as stream:
                if stream.read(64) != bytes(64):
                    print(
                        "probe-freebsd-crash-dump.py: rejected admission wrote slot bytes",
                        file=sys.stderr,
                    )
                    return 1

        slot_environment = os.environ.copy()
        slot_environment["LKL_CRASH_DIRECTORY"] = str(slot_directory)
        print(json.dumps({"proof_stage": "slot_fill_eight", "fixture_only": True}))
        slot_fill = _run(
            [str(output), "--slot-faults-8"], cwd=ROOT, env=slot_environment
        )
        sys.stdout.write(slot_fill.stdout)
        sys.stderr.write(slot_fill.stderr)
        if slot_fill.returncode != 0:
            return slot_fill.returncode
        first_files = _dump_files(slot_directory)
        if len(first_files) != 8 or len(list(slot_directory.iterdir())) != 8:
            print(
                "probe-freebsd-crash-dump.py: first eight faults did not fill exactly eight slots",
                file=sys.stderr,
            )
            return 1
        first_hashes = {path.name: _file_sha256(path) for path in first_files}

        print(json.dumps({"proof_stage": "slot_overflow_two", "fixture_only": True}))
        slot_overflow = _run(
            [str(output), "--slot-faults-2"], cwd=ROOT, env=slot_environment
        )
        sys.stdout.write(slot_overflow.stdout)
        sys.stderr.write(slot_overflow.stderr)
        if slot_overflow.returncode != 0:
            return slot_overflow.returncode
        slot_files = _dump_files(slot_directory)
        final_hashes = {path.name: _file_sha256(path) for path in slot_files}
        if (
            len(slot_files) != 8
            or len(list(slot_directory.iterdir())) != 8
            or final_hashes != first_hashes
        ):
            print(
                "probe-freebsd-crash-dump.py: overflow faults changed protected slots",
                file=sys.stderr,
            )
            return 1
        try:
            slot_decoded = [decode_dump(path) for path in slot_files]
        except (OSError, DumpFormatError) as error:
            print(
                f"probe-freebsd-crash-dump.py: slot decoder rejection: {error}",
                file=sys.stderr,
            )
            return 1
        if any(item["status"] != "COMPLETE" for item in slot_decoded):
            print(
                "probe-freebsd-crash-dump.py: slot set contains a partial dump",
                file=sys.stderr,
            )
            return 1

        if args.keep_directory is not None:
            destination = args.keep_directory.resolve()
            destination.mkdir(parents=True, exist_ok=True)
            if any(destination.iterdir()):
                print(
                    f"probe-freebsd-crash-dump.py: destination is not empty: {destination}",
                    file=sys.stderr,
                )
                return 2
            normal_destination = destination / "normal"
            slot_destination = destination / "slot-exhaustion"
            normal_destination.mkdir()
            slot_destination.mkdir()
            for source in files:
                shutil.copy2(source, normal_destination / source.name)
            for source in slot_files:
                shutil.copy2(source, slot_destination / source.name)

        summary = {
            "probe": "freebsd_crash_dump",
            "scope": "fixture_only_not_production_runtime",
            "status": "PASS",
            "enabled_wait_signals": {
                str(role): int(cases[role]["value"]) for role in sorted(cases)
            },
            "knob_off": {
                "wait_signals_unchanged": True,
                "files_created": 0,
            },
            "normal_dump_count": len(decoded),
            "normal_records": {
                str(item["header"]["role"]): item["record_count"] for item in decoded
            },
            "runtime_events": runtime_evidence,
            "admission_rejected": {
                "parent_locks": 2,
                "signal_death_preserved": True,
                "dumps_created": 0,
                "slot_headers_unchanged": True,
            },
            "slot_exhaustion": {
                "faults": 10,
                "files": len(slot_files),
                "first_eight_unchanged": True,
            },
            "decoder_checks": decoder_checks,
        }
        print(json.dumps(summary, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
