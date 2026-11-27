"""Exact native boot WITNESS baselines; never exempt runtime/load findings.

This module is also prepended to the remote harness's stdin program, so it
has no repository-path dependencies or import-time filesystem operations.
"""

import re

_LOCK_LINE = re.compile(r'^[ \t]*(?:1st|2nd)\s+0x[0-9a-f]+\s+(.+?)\s+\([^\r\n]*\)\s+@\s+(\S+):(\d+)[ \t\r]*$', re.I | re.M)
_ORDER_HEADER = re.compile(r'lock order reversal:[^\r\n]*', re.I)
_SLEEP_WARNING = re.compile(r'[^\r\n]*(?:may sleep|sleeping)[^\r\n]*non-sleepable locks[^\r\n]*', re.I)
_WITNESS_HEADER = re.compile(r'^(?!WARNING: WITNESS option enabled)[^\r\n]*\bWITNESS:[^\r\n]*', re.I | re.M)


def witness_reports(text, allow_baseline=False):
    headers = list(_ORDER_HEADER.finditer(text))
    reports = []
    for index, header in enumerate(headers):
        end = headers[index + 1].start() if index + 1 < len(headers) else len(text)
        locks = [{'name': match.group(1), 'file': match.group(2), 'line': int(match.group(3))}
                 for match in _LOCK_LINE.finditer(text, header.end(), end)][:2]
        reports.append({'kind': 'lock_order_reversal', 'locks': locks,
                        'offset': header.start(), 'baseline_eligible': allow_baseline})
    for warning in _SLEEP_WARNING.finditer(text):
        # FreeBSD prints a sleep warning/backtrace followed by the same LOR.
        # Tie it only to that following pair; a standalone warning is never
        # silently admitted by a lock-pair baseline.
        following = next((report for report in reports if 0 <= report['offset'] - warning.start() < 8192), None)
        if following is not None and following['locks'] and following['locks'][0]['name'] in text[warning.end():following['offset']]:
            following['sleep_warning'] = warning.group().strip()
        else:
            reports.append({'kind': 'witness_sleep_warning', 'message': warning.group().strip(), 'locks': [],
                            'offset': warning.start(), 'baseline_eligible': False})
    for header in _WITNESS_HEADER.finditer(text):
        reports.append({'kind': 'witness_message', 'message': header.group().strip(), 'locks': [],
                        'offset': header.start(), 'baseline_eligible': False})
    return sorted(reports, key=lambda report: report['offset'])


def classify_reports(reports, baseline):
    matched, unexpected = [], []
    for report in reports:
        if (report.get('baseline_eligible') and report.get('kind') == 'lock_order_reversal'
                and len(report.get('locks', [])) == 2 and report['locks'] in baseline):
            matched.append(report)
        else:
            unexpected.append(report)
    return {'witness_observed': bool(reports), 'witness_detected': bool(unexpected),
            'witness_reports': reports, 'witness_baseline_matches': matched, 'witness_unexpected': unexpected}


def classify_serial(text, baseline, allow_baseline=False):
    return classify_reports(witness_reports(text, allow_baseline=allow_baseline), baseline)
