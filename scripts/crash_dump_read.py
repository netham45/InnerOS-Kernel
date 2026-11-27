#!/usr/bin/env python3
"""Validate and summarize an LKLDMP v1 in-process crash dump.

A dump without a valid SHA-256 footer is reported as PARTIAL.  Every complete
record before that boundary is still returned.  Corrupt headers, indexes,
lengths, CRCs, footer hashes, and nonzero bytes after a footer are rejected.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys
import zlib
from typing import Any, Iterable

MAGIC = b"LKLDMP\x00\x00"
VERSION = 1
HEADER_SIZE = 64
MAXIMUM_SIZE = 16 * 1024 * 1024
MAX_RECORD_SIZE = 1024 * 1024
FOOTER_TYPE = 0xFFFFFFFF

HEADER = struct.Struct("<8sIIQQQQQQ")
RECORD_HEADER = struct.Struct("<IIQQIIQ")
U64X2 = struct.Struct("<QQ")
U64X8 = struct.Struct("<QQQQQQQQ")
EVENT = U64X8

TYPE_NAMES = {
    1: "metadata",
    2: "raw_mcontext",
    3: "native_self_vmmap",
    4: "stack_memory",
    5: "runtime_state",
    6: "pc_memory",
    7: "fault_address_memory",
    8: "hole",
    9: "portable_registers",
    10: "durable_prefix_checkpoint",
    11: "runtime_lifecycle_events",
    FOOTER_TYPE: "footer",
}
ROLE_NAMES = {1: "supervisor", 2: "zygote", 3: "runner"}


class DumpFormatError(ValueError):
    """The file is not a valid recoverable LKLDMP container."""


def _nonzero(view: memoryview) -> bool:
    return any(view)


def _record_summary(
    record_type: int,
    payload: memoryview,
    index: int,
    address: int,
    crc32: int,
    flags: int,
    offset: int,
) -> dict[str, Any]:
    result: dict[str, Any] = {
        "index": index,
        "type": record_type,
        "type_name": TYPE_NAMES.get(record_type, "unknown"),
        "offset": offset,
        "payload_offset": offset + RECORD_HEADER.size,
        "payload_length": len(payload),
        "address": address,
        "flags": flags,
        "crc32": f"{crc32:08x}",
        "payload_sha256": hashlib.sha256(payload).hexdigest(),
    }
    if record_type == 1:
        if len(payload) != U64X8.size:
            raise DumpFormatError(
                f"record {index}: metadata length {len(payload)} is not {U64X8.size}"
            )
        words = list(U64X8.unpack(payload))
        result["words"] = words
        result["metadata"] = {
            "native_code": struct.unpack_from("<q", payload)[0],
            "fault_address": words[1],
            "mcontext_size": words[2],
            "captured_lwps": words[3],
            "io_call_limit": words[4],
            "runtime_state_size": words[5],
            "native_lwp": words[6],
            "pointer_bits": words[7],
        }
    elif record_type == 8:
        if payload:
            raise DumpFormatError(f"record {index}: hole record has a payload")
        result["native_errno"] = flags
    elif record_type == 9:
        if len(payload) != U64X2.size:
            raise DumpFormatError(
                f"record {index}: portable-register length {len(payload)} "
                f"is not {U64X2.size}"
            )
        pc, sp = U64X2.unpack(payload)
        result["registers"] = {"pc": pc, "sp": sp}
    elif record_type == 10:
        if len(payload) != 8:
            raise DumpFormatError(f"record {index}: checkpoint length is not 8")
        durable_prefix = struct.unpack_from("<Q", payload)[0]
        if durable_prefix > offset:
            raise DumpFormatError(f"record {index}: checkpoint exceeds prior prefix")
        result["durable_prefix"] = durable_prefix
        result["sync_errno"] = flags
        result["durability"] = "FILE_SYNC_RETURNED" if flags == 0 else "STORAGE_FAILED"
        result["directory_durability"] = "NOT_ESTABLISHED_BY_CONTAINER"
    elif record_type == 11:
        if len(payload) == 0 or len(payload) % EVENT.size != 0:
            raise DumpFormatError(
                f"record {index}: runtime-event length {len(payload)} "
                f"is not a nonzero multiple of {EVENT.size}"
            )
        events = []
        dropped_total = 0
        committed_candidates = 0
        torn_candidates = 0
        for entry, payload_offset in enumerate(range(0, len(payload), EVENT.size)):
            before, identity, a, b, c, after, held, dropped = (
                EVENT.unpack_from(payload, payload_offset)
            )
            candidate_committed = before == after and before != 0 and held == 0
            torn = before != after or held != 0
            dropped_total += dropped
            committed_candidates += int(candidate_committed)
            torn_candidates += int(torn)
            events.append({
                "entry": entry,
                "before_sequence": before,
                "identity": identity,
                "phase": identity & 0xFF,
                "side": (identity >> 8) & 0xFF,
                "step": (identity >> 16) & 0xFFFFFFFF,
                "role": (identity >> 48) & 0xFFFF,
                "a": a,
                "b": b,
                "c": c,
                "after_sequence": after,
                "held": held,
                "dropped": dropped,
                "candidate_committed": candidate_committed,
                "torn": torn,
            })
        result["snapshot_consistency"] = "BEST_EFFORT"
        result["events"] = events
        result["dropped_total"] = dropped_total
        result["committed_candidates"] = committed_candidates
        result["torn_candidates"] = torn_candidates
    return result


def decode_dump(path: str | Path) -> dict[str, Any]:
    """Decode *path*, returning checked complete records and completion state."""
    dump_path = Path(path)
    size = dump_path.stat().st_size
    if size > MAXIMUM_SIZE:
        raise DumpFormatError(
            f"file size {size} exceeds the {MAXIMUM_SIZE}-byte format cap"
        )
    data = dump_path.read_bytes()
    view = memoryview(data)
    if len(view) < HEADER_SIZE:
        raise DumpFormatError(
            f"truncated file header: have {len(view)} bytes, need {HEADER_SIZE}"
        )

    (
        magic,
        version,
        header_size,
        maximum,
        pid,
        role,
        signal,
        pc,
        sp,
    ) = HEADER.unpack_from(view)
    if magic != MAGIC:
        raise DumpFormatError(f"bad magic {bytes(magic)!r}")
    if version != VERSION:
        raise DumpFormatError(f"unsupported version {version}")
    if header_size != HEADER_SIZE:
        raise DumpFormatError(f"header size {header_size} is not {HEADER_SIZE}")
    if maximum != MAXIMUM_SIZE:
        raise DumpFormatError(f"maximum {maximum} is not {MAXIMUM_SIZE}")
    if len(view) > maximum:
        raise DumpFormatError(f"file size {len(view)} exceeds declared maximum {maximum}")

    result: dict[str, Any] = {
        "path": str(dump_path),
        "status": "PARTIAL",
        "file_size": len(view),
        "header": {
            "version": version,
            "header_size": header_size,
            "maximum": maximum,
            "pid": pid,
            "role": role,
            "role_name": ROLE_NAMES.get(role, "unknown"),
            "signal": signal,
            "pc": pc,
            "sp": sp,
        },
        "records": [],
    }

    offset = header_size
    expected_index = 0
    partial_reason = "missing_footer"
    while offset < len(view):
        remaining = len(view) - offset
        if remaining < RECORD_HEADER.size:
            if _nonzero(view[offset:]):
                partial_reason = "truncated_record_header"
                result["partial_bytes"] = remaining
            else:
                partial_reason = "zero_reserve_before_footer"
            break
        next_header = view[offset : offset + RECORD_HEADER.size]
        if not _nonzero(next_header):
            if _nonzero(view[offset + RECORD_HEADER.size :]):
                partial_reason = "uncommitted_record_tail"
                result["partial_bytes_begin"] = offset + RECORD_HEADER.size
            else:
                partial_reason = "zero_reserve_before_footer"
            break

        (
            record_type,
            payload_length,
            index,
            address,
            payload_crc,
            flags,
            reserved,
        ) = RECORD_HEADER.unpack_from(view, offset)
        if payload_length > MAX_RECORD_SIZE:
            raise DumpFormatError(
                f"record {expected_index}: payload length {payload_length} exceeds "
                f"the {MAX_RECORD_SIZE}-byte record cap"
            )
        if index != expected_index:
            raise DumpFormatError(
                f"record at offset {offset}: index {index}, expected {expected_index}"
            )
        if reserved != 0:
            raise DumpFormatError(f"record {index}: reserved field is nonzero")
        if (
            record_type in {2, 3, 4, 5, 6, 7, 11}
            and address > (1 << 64) - 1 - payload_length
        ):
            raise DumpFormatError(f"record {index}: address plus length overflows u64")

        payload_offset = offset + RECORD_HEADER.size
        payload_end = payload_offset + payload_length
        if payload_end > maximum:
            raise DumpFormatError(
                f"record {index}: end offset {payload_end} exceeds declared maximum {maximum}"
            )
        if payload_end > len(view):
            partial_reason = "truncated_record_payload"
            result["partial_record"] = {
                "index": index,
                "type": record_type,
                "declared_payload_length": payload_length,
                "available_payload_length": max(0, len(view) - payload_offset),
            }
            break

        payload = view[payload_offset:payload_end]
        actual_crc = zlib.crc32(payload) & 0xFFFFFFFF
        if actual_crc != payload_crc:
            raise DumpFormatError(
                f"record {index}: CRC32 {actual_crc:08x}, expected {payload_crc:08x}"
            )
        record = _record_summary(
            record_type, payload, index, address, payload_crc, flags, offset
        )
        result["records"].append(record)
        if record_type == 9 and (
            record["registers"]["pc"] != pc or record["registers"]["sp"] != sp
        ):
            raise DumpFormatError(
                f"record {index}: portable registers do not match the file header"
            )

        if record_type == FOOTER_TYPE:
            if payload_length != hashlib.sha256().digest_size:
                raise DumpFormatError(
                    f"record {index}: footer length {payload_length} is not 32"
                )
            expected_digest = bytes(payload)
            actual_digest = hashlib.sha256(view[:offset]).digest()
            if actual_digest != expected_digest:
                raise DumpFormatError(
                    f"record {index}: footer SHA256 {actual_digest.hex()}, "
                    f"expected {expected_digest.hex()}"
                )
            trailing = view[payload_end:]
            if _nonzero(trailing):
                raise DumpFormatError(
                    f"record {index}: nonzero trailing bytes after footer"
                )
            result["status"] = "COMPLETE"
            result["footer_offset"] = offset
            result["serialized_size"] = payload_end
            result["zero_tail_length"] = len(trailing)
            result["record_count"] = len(result["records"])
            return result

        expected_index += 1
        offset = payload_end

    result["partial_reason"] = partial_reason
    result["serialized_prefix_size"] = offset
    result["record_count"] = len(result["records"])
    return result


def _input_files(paths: Iterable[str]) -> list[Path]:
    files: list[Path] = []
    for item in paths:
        path = Path(item)
        if path.is_dir():
            for candidate in sorted(path.iterdir()):
                if not candidate.is_file() or candidate.stat().st_size < len(MAGIC):
                    continue
                with candidate.open("rb") as stream:
                    if stream.read(len(MAGIC)) == MAGIC:
                        files.append(candidate)
        else:
            files.append(path)
    return files


def _print_text(dump: dict[str, Any]) -> None:
    header = dump["header"]
    print(
        f"{dump['path']}: {dump['status']} pid={header['pid']} "
        f"role={header['role_name']}({header['role']}) signal={header['signal']} "
        f"pc=0x{header['pc']:x} sp=0x{header['sp']:x}"
    )
    for record in dump["records"]:
        print(
            f"  [{record['index']}] {record['type_name']} "
            f"type=0x{record['type']:x} length={record['payload_length']} "
            f"address=0x{record['address']:x} flags={record['flags']} "
            f"crc32={record['crc32']}"
        )
    if dump["status"] != "COMPLETE":
        print(f"  partial_reason={dump['partial_reason']}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "paths", nargs="+", help="dump file or directory containing LKLDMP files"
    )
    parser.add_argument("--json", action="store_true", help="emit machine-readable JSON")
    parser.add_argument(
        "--allow-partial",
        action="store_true",
        help="return success for valid recoverable dumps without a footer",
    )
    args = parser.parse_args(argv)

    try:
        files = _input_files(args.paths)
        if not files:
            print("crash_dump_read.py: no LKLDMP files found", file=sys.stderr)
            return 1

        decoded: list[dict[str, Any]] = []
        for path in files:
            decoded.append(decode_dump(path))
    except (OSError, DumpFormatError) as error:
        print(f"crash_dump_read.py: {error}", file=sys.stderr)
        return 1

    if args.json:
        output: Any = decoded[0] if len(decoded) == 1 else decoded
        print(json.dumps(output, indent=2, sort_keys=True))
    else:
        for dump in decoded:
            _print_text(dump)

    if not args.allow_partial and any(
        item["status"] != "COMPLETE" for item in decoded
    ):
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
