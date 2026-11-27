#!/usr/bin/env python3
"""slot_owner_guard.py SLOT OWNER [--record PATH]: exit 0 only if the current-owner record names OWNER for SLOT; any destructive slot operation (down/reset/up) in a proof script runs this first and aborts otherwise.
The record is JSON {"<slot>": "<agent>"} (default artifacts/slot-owners.json); a missing record, a missing slot or another owner is a refusal (exit 3), never a guess."""
import argparse
import json
import sys
from pathlib import Path

DEFAULT_RECORD = Path(__file__).resolve().parent.parent / 'artifacts/slot-owners.json'


def check(slot, owner, record=DEFAULT_RECORD):
    """(ok, reason) for `owner` operating on `slot` according to `record`."""
    try:
        owners = json.loads(Path(record).read_text())
    except (OSError, ValueError) as error:
        return False, f'owner record unreadable: {error}'
    if not isinstance(owners, dict):
        return False, 'owner record is not an object'
    current = owners.get(str(slot))
    if current is None:
        return False, f'slot {slot} has no owner in the record'
    if current != owner:
        return False, f'slot {slot} is owned by {current}, not {owner}'
    return True, f'slot {slot} is owned by {owner}'


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('slot', type=int)
    parser.add_argument('owner')
    parser.add_argument('--record', type=Path, default=DEFAULT_RECORD)
    args = parser.parse_args(argv)
    ok, reason = check(args.slot, args.owner, args.record)
    print(('OK ' if ok else 'REFUSED ') + reason, file=sys.stderr if not ok else sys.stdout)
    return 0 if ok else 3


if __name__ == '__main__':
    sys.exit(main())
