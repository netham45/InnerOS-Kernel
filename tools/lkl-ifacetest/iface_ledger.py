#!/usr/bin/env python3
"""Persistent, tracked results ledger for PS5 interface cases (ps5/iface/results-ledger.json).

An entry is valid only for the same firmware and the same case key. The key hashes the
catalog case (binding, typed prototype, supporting bindings, invariant, macro, owner,
phase) and the source text of the case's native fixture function, with catalog positions
removed so unrelated catalog growth does not invalidate it. A valid entry is skipped on
later runs; a crashed or failed case stays skipped (with its crash analysis) until its
key or the firmware changes, or an operator forces it by ID.

Every state change is written atomically and fsynced, so a console crash, a gateway
crash or a workstation crash still leaves the last in-flight case on disk.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import time

SCHEMA = 1
POSITION_KEYS = {'index', 'catalog_index', 'runnable_index'}
HARNESS_FILES = ('ps5/iface_module.c', 'ps5/iface_runtime_mode.h', 'ps5/iface/runtime_witness.h',
                 'ps5/iface/runtime_witness_user.h', 'ps5/iface/runtime_register_witness.h',
                 'ps5/iface/runtime/callback_wait.h', 'ps5/iface/runtime/clone_extension.h')
GOOD, FAILED, CRASHED, IN_FLIGHT = 'good', 'fail', 'crash', 'in_flight'


def _strip(value):
    if isinstance(value, dict):
        return {k: _strip(v) for k, v in value.items() if k not in POSITION_KEYS}
    if isinstance(value, list):
        return [_strip(v) for v in value]
    return value


def _canonical(value):
    return json.dumps(value, sort_keys=True, separators=(',', ':')).encode()


def fixture_source(root, native_fixture):
    """Text of the case's fixture function (or its whole file when it cannot be isolated)."""
    reference = (native_fixture or '').split(';')[0].strip()
    path_text, _, name = reference.partition(':')
    path = Path(root) / path_text
    if not path_text or not path.is_file():
        return b''
    text = path.read_text(errors='replace')
    if name:
        for match in re.finditer(r'\b' + re.escape(name) + r'\s*\(', text):
            depth, index = 0, match.end() - 1
            while index < len(text):
                if text[index] == '(':
                    depth += 1
                elif text[index] == ')':
                    depth -= 1
                    if depth == 0:
                        break
                index += 1
            tail = text[index + 1:].lstrip()
            if not tail.startswith('{'):
                continue
            start = text.index('{', index)
            depth, end = 0, start
            while end < len(text):
                if text[end] == '{':
                    depth += 1
                elif text[end] == '}':
                    depth -= 1
                    if depth == 0:
                        return text[match.start():end + 1].encode()
                end += 1
    return text.encode()


def case_key(root, case):
    digest = hashlib.sha256()
    digest.update(_canonical(_strip(case)))
    digest.update(fixture_source(root, (case.get('binding') or {}).get('native_fixture')))
    return digest.hexdigest()


def harness_sha256(root):
    digest = hashlib.sha256()
    for name in HARNESS_FILES:
        path = Path(root) / name
        digest.update(name.encode() + b'\0')
        digest.update(path.read_bytes() if path.is_file() else b'<absent>')
    return digest.hexdigest()


def _fsync_dir(path):
    fd = os.open(path, os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0))
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


class Ledger:
    def __init__(self, path, root, firmware, loader_sha256, module_sha256=None, clock=time.time, provenance=None):
        self.provenance = dict(provenance or {})   # e.g. harness_commit / harness_dirty, stamped on every entry
        self.path = Path(path)
        self.root = Path(root)
        self.firmware = firmware
        self.loader_sha256 = loader_sha256
        self.module_sha256 = module_sha256
        self.clock = clock
        self.harness = harness_sha256(root)
        if self.path.exists():
            self.data = json.loads(self.path.read_text())
            if self.data.get('schema') != SCHEMA or not isinstance(self.data.get('entries'), dict):
                raise ValueError(f'{self.path}: unsupported ledger schema')
        else:
            self.data = {'schema': SCHEMA, 'entries': {}}

    @staticmethod
    def _slot(inventory_id, firmware):
        return f'{firmware}|{inventory_id}'

    def _save(self):
        temporary = self.path.with_name(self.path.name + '.tmp')
        with open(temporary, 'wb') as output:
            output.write((json.dumps(self.data, sort_keys=True, indent=1) + '\n').encode())
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, self.path)
        _fsync_dir(self.path.parent)

    def _stamp(self):
        return time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(self.clock()))

    def entry(self, case):
        return self.data['entries'].get(self._slot(case['inventory_id'], self.firmware))

    def valid_entry(self, case):
        """Results are recorded, never used to skip or ban a case or a crash sibling: every run runs what it is given."""
        return None

    def recover_in_flight(self, run_id):
        """A case still in flight from an earlier run is that run's crash culprit."""
        changed = False
        for entry in self.data['entries'].values():
            if entry.get('status') == IN_FLIGHT:
                entry.update(status=CRASHED, analysis=entry.get('analysis'),
                             reason=f'in flight when run {entry["run_id"]} ended; recovered by run {run_id}',
                             recovered_by=run_id, recovered_at=self._stamp())
                changed = True
        if changed:
            self._save()
        return changed

    def _write(self, case, status, run_id, **fields):
        key = self._slot(case['inventory_id'], self.firmware)
        previous = self.data['entries'].get(key, {})
        entry = dict(inventory_id=case['inventory_id'], firmware=self.firmware, case_key=case_key(self.root, case),
                     status=status, run_id=run_id, timestamp=self._stamp(), loader_sha256=self.loader_sha256,
                     module_sha256=self.module_sha256, harness_sha256=self.harness, analysis=None)
        if previous.get('case_key') == entry['case_key'] and previous.get('analysis'):
            entry['analysis'] = previous['analysis']
        entry.update(fields)
        entry.update(self.provenance)
        self.data['entries'][key] = entry
        self._save()

    def begin(self, case, run_id):
        """Called after the BEGIN record is durable and before the runtime may execute the case."""
        self._write(case, IN_FLIGHT, run_id)

    def finish(self, case, run_id, qualified, checks, failed, reason=None):
        self._write(case, GOOD if qualified else FAILED, run_id, checks=checks, failed_checks=failed,
                    reason=reason)

    def forget(self, case, run_id):
        """The runtime answered NOT_IMPLEMENTED: nothing to skip, nothing proven."""
        key = self._slot(case['inventory_id'], self.firmware)
        if self.data['entries'].pop(key, None) is not None:
            self._save()

    def crashed(self, case, run_id, analysis=None, reason=None):
        self._write(case, CRASHED, run_id, analysis=analysis, reason=reason)
