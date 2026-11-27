"""Schedule independent single-run K6 rows on explicitly admitted slots.

The caller owns deadlines, result persistence, and the all-rows group gate.
This module never probes slot availability or retries a failed row.
"""

from collections import deque
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait

K6_RUN_BUDGET_SECONDS = 900
K6_STALL_TIMEOUT_SECONDS = 120
K6_INIT_TIMEOUT_SECONDS = 300
K6_DRIVER_FLAGS = ('--runs', '1', '--run-budget', str(K6_RUN_BUDGET_SECONDS),
                   '--stall-timeout', str(K6_STALL_TIMEOUT_SECONDS),
                   '--init-timeout', str(K6_INIT_TIMEOUT_SECONDS))


def parallel_rows(slots, runs_11=5, runs_14=2, runs_110=0, controls=False):
    """Plan 11.4 first, then stock 11.0 (only when runs_110 > 0), then 14.4, with nominal round-robin slots and one run per row.
    controls=True interleaves one CONTROL row after every candidate row (k6-<tier>-c<n> right after k6-<tier>-r<n>): the same driver and fixture on the REFERENCE production blob
    (variant core-ref), so the pair runs minutes apart on the same host load and the gate can compare candidate with reference instead of with an absolute number."""
    slots = list(dict.fromkeys(slots))
    if not slots:
        raise ValueError('at least one explicitly admitted slot is required')
    rows = []
    for tier, count in (('11', runs_11), ('11.0', runs_110), ('14', runs_14)):
        for repeat in range(1, count + 1):
            rows.append(dict(id=f'k6-{tier}-r{repeat}', component='k6', tier=tier,
                             phase=3, variant='core', runs=1, repeat=repeat,
                             group=f'k6-{tier}', wall_timeout_seconds=K6_RUN_BUDGET_SECONDS,
                             slot=slots[len(rows) % len(slots)]))
            if controls:
                rows.append(dict(id=f'k6-{tier}-c{repeat}', component='k6', tier=tier,
                                 phase=3, variant='core-ref', runs=1, repeat=repeat, control=True,
                                 blob_qualification='reference',
                                 group=f'k6-{tier}', wall_timeout_seconds=K6_RUN_BUDGET_SECONDS,
                                 slot=slots[len(rows) % len(slots)]))
    return rows


def dispatch(rows, slots, execute, on_result, extra_slots=None):
    """Execute each row once; deliver results serially on the calling thread.

    ``extra_slots`` may return explicitly admitted additional slots while work
    remains. Repeated admissions are harmless. At most six rows run at once,
    and an occupied slot is never assigned another row until its future settles.
    Returned metadata describes scheduling, not qualification; callers retain
    every result through ``on_result`` and require every row in each group.
    """
    pending = deque(rows)
    row_count = len(pending)
    admitted = list(dict.fromkeys(slots))
    if pending and not admitted:
        raise ValueError('at least one explicitly admitted slot is required')
    metadata = dict(max_concurrency=0, slots_used=[], row_count=row_count)
    if not pending:
        return metadata

    active = {}
    busy = set()
    with ThreadPoolExecutor(max_workers=min(6, row_count)) as pool:
        while pending or active:
            for slot in admitted:
                if not pending or len(active) == 6:
                    break
                if slot in busy:
                    continue
                row = pending.popleft()
                row['slot'] = slot
                active[pool.submit(execute, row)] = row
                busy.add(slot)
                if slot not in metadata['slots_used']:
                    metadata['slots_used'].append(slot)
                metadata['max_concurrency'] = max(metadata['max_concurrency'], len(active))

            # Initial rows are submitted before consulting late admissions.
            if extra_slots is not None and pending:
                added = False
                for slot in extra_slots():
                    if slot not in admitted:
                        admitted.append(slot)
                        added = True
                if added and len(active) < 6:
                    continue

            done, _ = wait(active, timeout=1 if extra_slots is not None and pending else None,
                           return_when=FIRST_COMPLETED)
            for future in done:
                row = active.pop(future)
                busy.remove(row['slot'])
                try:
                    result = future.result()
                except Exception as error:
                    result = {**row, 'exit_status': None, 'qualified': False,
                              'error': f'{type(error).__name__}: {error}'}
                on_result(result)
    return metadata
