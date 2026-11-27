#!/usr/bin/env python3
"""Exercise the strict physical-free parser without touching a guest."""

import importlib.util
import json
import shlex
import subprocess
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('fragment_memory', HERE / 'fragment-memory.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def table(domain, free_list, rows):
    return ('\nDOMAIN ' + str(domain) + ':\n\nFREE LIST ' + str(free_list) + ':\n\n'
            '  ORDER (SIZE)  |  NUMBER\n                |  POOL 0  |  POOL 1\n'
            '--            -- --      -- --      --\n' + ''.join(
                f' {order} ( {4 << order}K) | {left} | {right}\n'
                for order, left, right in rows))


def rejects(raw):
    try:
        module.parse_phys_free(raw, 4096)
    except ValueError:
        return
    raise AssertionError('invalid buddy report was accepted')


def main():
    rows = [(3, 0, 0), (2, 0, 0), (1, 3, 4), (0, 5, 6)]
    raw = table(0, 0, rows)
    parsed = module.parse_phys_free(raw, 4096)
    assert parsed['order0'] == 11 and parsed['order1'] == 7 and parsed['order2_plus'] == 0
    assert parsed['free_pages_from_runs'] == 25
    # Include another list in the same domain, and another complete domain.
    second_list = table(0, 1, rows).split('FREE LIST', 1)[1]
    combined = raw + '\nFREE LIST' + second_list + table(1, 0, rows)
    parsed = module.parse_phys_free(combined, 4096)
    assert len(parsed['tables']) == 3 and parsed['order0'] == 33 and parsed['order1'] == 21
    high = module.parse_phys_free(table(0, 0, [(3, 1, 2), (2, 4, 5), (1, 0, 0), (0, 0, 0)]), 4096)
    assert high['order2'] == 9 and high['order3_plus'] == 3 and high['order2_plus'] == 12
    rejects('')
    rejects(raw.replace(' 0 ( 4K) | 5 | 6\n', ''))
    rejects(raw.replace('( 16K)', '( 32K)'))
    rejects(raw.replace('POOL 1', 'POOL 2'))
    rejects(raw + 'unrecognized suffix\n')
    rejects(raw + table(0, 1, rows))
    # Exercise the actual POSIX AWK program embedded in the guest BOOT gate.
    # shlex reads the single-quoted shell argument; no alternate test parser.
    script = (HERE / 'fragment-boot.sh').read_text()
    tokens = shlex.split(script[script.index('required buddy_gate awk'):], comments=True)
    assert tokens[:4] == ['required', 'buddy_gate', 'awk', '-v']
    program = tokens[5]
    for data, expected in ((raw, 0), (combined, 0),
                           (table(0, 0, [(3, 1, 2), (2, 4, 5), (1, 0, 0), (0, 0, 0)]), 1),
                           (raw + 'unknown line\n', 2), ('', 2)):
        result = subprocess.run(['awk', '-v', 'page_size=4096', program], input=data,
                                capture_output=True, text=True)
        assert result.returncode == expected, (result.returncode, expected, result.stdout, result.stderr)
    setup = {"kind": "setup_transport", "command": "setup-transport",
             "transport_exit_status": 0, "transport_timed_out": False, "slot": 3,
             "transport_attempts": [{"attempt": 1, "exit_status": 0}]}
    terminal = {"command": "run", "slot": 3, "exit_status": 0, "timed_out": False,
                "panic_detected": False, "witness_detected": False, "assertion_detected": False}
    framed = json.dumps(setup) + "\n" + json.dumps(terminal) + "\n"
    parsed = module.parse_harness_output(framed)
    assert parsed["exit_status"] == 0 and parsed["setup_transport_records"] == [setup]
    assert module.parse_harness_output(json.dumps(terminal))["setup_transport_records"] == []
    multi_setup = json.dumps(setup) + "\n" + framed
    assert module.parse_harness_output(multi_setup)["setup_transport_records"] == [setup, setup]
    for invalid in (json.dumps(setup), framed + json.dumps(terminal),
                    json.dumps(terminal) + "\n" + json.dumps(setup),
                    framed + "truncated-json\n", json.dumps([terminal]),
                    json.dumps(dict(setup, transport_attempts=None)) + "\n" + json.dumps(terminal),
                    json.dumps(dict(setup, slot=2)) + "\n" + json.dumps(terminal),
                    json.dumps(dict(terminal, timed_out=0))):
        try:
            module.parse_harness_output(invalid)
        except (ValueError, TypeError):
            pass
        else:
            raise AssertionError("malformed or duplicate terminal record accepted")
    with mock.patch.object(module.subprocess, "run",
                           return_value=subprocess.CompletedProcess([], 0, framed, "")):
        observed = module.invoke(["simulated-harness"], 1)
    assert module.successful(observed) and observed["setup_transport_records"] == [setup]
    with mock.patch.object(module.subprocess, "run",
                           return_value=subprocess.CompletedProcess([], 0, json.dumps(setup), "")):
        invalid = module.invoke(["simulated-harness"], 1)
    assert invalid["invalid_json_record"] and not module.successful(invalid)
    failed = dict(terminal, exit_status=1)
    assert not module.successful(dict(module.parse_harness_output(json.dumps(failed)),
                                      transport={"exit_status": 1, "timed_out": False}))
    print(json.dumps({'passed': True, 'cases': 28, 'guest_touched': False}))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
