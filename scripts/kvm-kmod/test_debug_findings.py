#!/usr/bin/env python3
"""Native baseline matching is exact; normal run findings are never exempt."""

import ast
import json
from pathlib import Path
import re

from debug_findings import classify_serial

HERE = Path(__file__).resolve().parent
profiles = json.loads((HERE / 'debug-baselines.json').read_text())


def report(pair):
    return ('lock order reversal:\n' + '\n'.join(
        f' {order} 0xffff0123456789ab {lock["name"]} (lock type) @ {lock["file"]}:{lock["line"]}'
        for order, lock in zip(('1st', '2nd'), pair)) + '\n')


def main():
    cases = 0
    for tier, profile in profiles.items():
        pairs = profile['witness_baseline']
        text = ''.join(report(pair) for pair in pairs)
        allowed = classify_serial(text, pairs, allow_baseline=True)
        assert allowed['witness_observed'] and not allowed['witness_detected'], (tier, allowed)
        assert len(allowed['witness_baseline_matches']) == len(pairs)
        # This is also the policy after kldload: run() never enables exemptions.
        strict = classify_serial(text, pairs)
        assert strict['witness_detected'] and not strict['witness_baseline_matches']
        changed = json.loads(json.dumps(pairs[0]))
        changed[1]['line'] += 1
        assert classify_serial(report(changed), pairs, allow_baseline=True)['witness_detected']
        changed[1]['line'] -= 1
        changed[1]['name'] += '-different'
        assert classify_serial(report(changed), pairs, allow_baseline=True)['witness_detected']
        assert classify_serial(report(list(reversed(pairs[0]))), pairs, allow_baseline=True)['witness_detected']
        cases += 5
    pair = profiles['14m']['witness_baseline'][1]
    warning = ('Invoking IPv6 network device address event may sleep with the following non-sleepable locks held:\n'
               'exclusive sleep mutex vtnet0-rx0 (vtnet0-rx0) locked @ /usr/src/sys/dev/virtio/network/if_vtnet.c:2240\n'
               'stack backtrace:\n#0 witness_warn+0x30\n')
    associated = classify_serial(warning + report(pair), [pair], allow_baseline=True)
    assert not associated['witness_detected'] and len(associated['witness_reports']) == 1
    assert classify_serial(warning, [pair], allow_baseline=True)['witness_detected']
    assert classify_serial('lock order reversal:\n', [pair], allow_baseline=True)['witness_detected']
    assert classify_serial('WITNESS: unexpected lock report\n', [pair], allow_baseline=True)['witness_detected']
    # Compile the actual transmitted helper, including its future import.
    remote = (HERE / 'remote.py').read_text().replace('# INJECT_SHARED_DEBUG_FINDINGS', (HERE / 'debug_findings.py').read_text(), 1)
    tree = ast.parse(remote)
    compile(tree, 'transmitted-remote.py', 'exec')
    analyze = next(node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name == 'analyze_debug_serial')
    namespace = {'re': re, 'classify_serial': classify_serial}
    exec(compile(ast.Module(body=[analyze], type_ignores=[]), 'actual-debug-analyzer', 'exec'), namespace)
    assert namespace['analyze_debug_serial']('panic: assertion foo failed', [pair], True)['assertion_detected']
    assert namespace['analyze_debug_serial'](report(pair), [pair])['witness_detected']
    assert not namespace['analyze_debug_serial'](report(pair), [pair], True)['witness_detected']
    print(json.dumps({'passed': True, 'cases': cases + 8, 'policy': 'all normal run reports strict, exact native pairs only during fresh boot/preparation'}))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
