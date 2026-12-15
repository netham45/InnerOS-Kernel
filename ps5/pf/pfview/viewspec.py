"""Shared view spec: what to render, for which sessions and which interval.

JSON shape (every consumer reads the same object):

  {"sessions": [{"run": "...", "session_id": "..."}],
   "t_from_ns": int|null, "t_to_ns": int|null,         # guest ns, [from, to); null = session edge
   "panels": ["overview", "frames", "report", "trace", "compare"],
   "tracks": {"expand_top_processes": 8, "include_kinds": [], "exclude_kinds": []},
   "budget": {"max_slices": 2000000},
   "options": {}}                                       # free-form per-panel knobs, never validated

`load()` returns a normalized dict with every key present. `default()` builds the whole-session
spec with concrete interval numbers taken from the store's windows.tsv. Kind lists hold kind names
as they appear in kinds.json; an empty include list means all kinds.

Helpers every consumer shares:
  store_dir(root, run, session_id)   <root>/store/<run>/<session_id>
  out_dir(root, run, session_id)     <root>/out/<run>/<session_id>
  view_dir(root, run, session_id, spec)
                                     out_dir for a whole-session spec, otherwise
                                     out_dir/views/<t_from>-<t_to> (spec.json is written there)
  session_bounds(store_path)         (t0, t1) guest ns over all windows
  resolve_interval(spec, store_path) (t0, t1) with nulls filled from the store, clamped to it
  window_range(store_path, t0, t1)   (win_lo, win_hi) window ids touching [t0, t1) for
                                     Store.iter_segments(win_lo=, win_hi=)
  wants(spec, panel)                 True when the panel is listed
  kind_allowed(spec, name)           include/exclude filter for a kind name
"""

import json
import os

DEFAULT_ROOT = '/root/pfview'
PANELS = ('overview', 'frames', 'report', 'trace', 'compare')
DEFAULT_TRACKS = {'expand_top_processes': 8, 'include_kinds': [], 'exclude_kinds': []}
DEFAULT_BUDGET = {'max_slices': 2000000}


class SpecError(ValueError):
    pass


def _int_or_none(spec, key):
    v = spec.get(key)
    if v is None:
        return None
    if isinstance(v, bool) or not isinstance(v, int):
        if isinstance(v, float) and v == int(v):
            return int(v)
        raise SpecError(f'{key} must be an integer (guest ns) or null, got {v!r}')
    return v


def _kind_list(tracks, key):
    v = tracks.get(key, [])
    if not isinstance(v, list) or not all(isinstance(k, str) for k in v):
        raise SpecError(f'tracks.{key} must be a list of kind names')
    return list(v)


def validate(spec):
    """Return the normalized copy of `spec` or raise SpecError."""
    if not isinstance(spec, dict):
        raise SpecError('view spec must be a JSON object')
    known = {'sessions', 't_from_ns', 't_to_ns', 'panels', 'tracks', 'budget', 'options'}
    extra = sorted(set(spec) - known)
    if extra:
        raise SpecError(f'unknown view spec keys: {", ".join(extra)}')
    sessions = spec.get('sessions')
    if not isinstance(sessions, list) or not sessions:
        raise SpecError('sessions must be a non-empty list of {run, session_id}')
    norm_sessions = []
    for s in sessions:
        if not isinstance(s, dict) or not isinstance(s.get('run'), str) \
                or not isinstance(s.get('session_id'), str) or not s['run'] or not s['session_id']:
            raise SpecError(f'bad session entry {s!r}: need string run and session_id')
        for part in (s['run'], s['session_id']):
            if '/' in part or part in ('.', '..') or '\0' in part:
                raise SpecError(f'bad session path component {part!r}')
        norm_sessions.append({'run': s['run'], 'session_id': s['session_id']})
    t_from, t_to = _int_or_none(spec, 't_from_ns'), _int_or_none(spec, 't_to_ns')
    if t_from is not None and t_to is not None and t_to <= t_from:
        raise SpecError(f't_to_ns ({t_to}) must be greater than t_from_ns ({t_from})')
    panels = spec.get('panels', list(PANELS))
    if not isinstance(panels, list) or not all(isinstance(p, str) for p in panels):
        raise SpecError('panels must be a list of panel names')
    bad = [p for p in panels if p not in PANELS]
    if bad:
        raise SpecError(f'unknown panels {bad}; known: {", ".join(PANELS)}')
    tracks = spec.get('tracks') or {}
    if not isinstance(tracks, dict):
        raise SpecError('tracks must be an object')
    top = tracks.get('expand_top_processes', DEFAULT_TRACKS['expand_top_processes'])
    if isinstance(top, bool) or not isinstance(top, int) or top < 0:
        raise SpecError('tracks.expand_top_processes must be a non-negative integer')
    budget = dict(DEFAULT_BUDGET)
    budget.update(spec.get('budget') or {})
    ms = budget['max_slices']
    if isinstance(ms, bool) or not isinstance(ms, int) or ms < 1:
        raise SpecError('budget.max_slices must be a positive integer')
    options = spec.get('options') or {}
    if not isinstance(options, dict):
        raise SpecError('options must be an object')
    return {
        'sessions': norm_sessions,
        't_from_ns': t_from, 't_to_ns': t_to,
        'panels': list(dict.fromkeys(panels)),
        'tracks': {'expand_top_processes': top,
                   'include_kinds': _kind_list(tracks, 'include_kinds'),
                   'exclude_kinds': _kind_list(tracks, 'exclude_kinds')},
        'budget': {'max_slices': ms},
        'options': options,
    }


def load(path_or_dict):
    """Validate a spec given as a dict, a JSON string, or a path to a JSON file."""
    if isinstance(path_or_dict, dict):
        return validate(path_or_dict)
    if isinstance(path_or_dict, str) and path_or_dict.lstrip().startswith('{'):
        return validate(json.loads(path_or_dict))
    with open(path_or_dict) as f:
        return validate(json.load(f))


def dump(spec, path):
    with open(path, 'w') as f:
        json.dump(validate(spec), f, indent=1, sort_keys=True)
        f.write('\n')


def store_dir(root, run, session_id):
    return os.path.join(root, 'store', run, session_id)


def out_dir(root, run, session_id):
    return os.path.join(root, 'out', run, session_id)


def session_bounds(store_path):
    """(t0, t1) guest ns spanned by the session's windows."""
    lo = hi = None
    with open(os.path.join(store_path, 'windows.tsv')) as f:
        header = f.readline().rstrip('\n').split('\t')
        i0, i1 = header.index('t0_guest_ns'), header.index('t1_guest_ns')
        for line in f:
            cells = line.split('\t')
            a, b = int(cells[i0]), int(cells[i1])
            if lo is None or a < lo:
                lo = a
            if hi is None or b > hi:
                hi = b
    if lo is None:
        raise SpecError(f'{store_path}: no windows')
    return lo, hi


def resolve_interval(spec, store_path):
    """Interval of `spec` with nulls replaced by the session edges, clamped to the session."""
    lo, hi = session_bounds(store_path)
    t0 = lo if spec['t_from_ns'] is None else max(lo, spec['t_from_ns'])
    t1 = hi if spec['t_to_ns'] is None else min(hi, spec['t_to_ns'])
    if t1 <= t0:
        raise SpecError(f'interval [{spec["t_from_ns"]}, {spec["t_to_ns"]}) is outside the session '
                        f'[{lo}, {hi})')
    return t0, t1


def window_range(store_path, t0, t1):
    """(win_lo, win_hi) ids of the windows overlapping [t0, t1), or None when none do."""
    wins = []
    with open(os.path.join(store_path, 'windows.tsv')) as f:
        header = f.readline().rstrip('\n').split('\t')
        iw, i0, i1 = header.index('win'), header.index('t0_guest_ns'), header.index('t1_guest_ns')
        for line in f:
            cells = line.split('\t')
            if int(cells[i1]) > t0 and int(cells[i0]) < t1:
                wins.append(int(cells[iw]))
    return (min(wins), max(wins)) if wins else None


def default(run, session_id, root=DEFAULT_ROOT):
    """Whole-session spec: every panel, concrete interval from the store when it exists."""
    spec = {'sessions': [{'run': run, 'session_id': session_id}], 't_from_ns': None,
            't_to_ns': None, 'panels': list(PANELS), 'tracks': dict(DEFAULT_TRACKS),
            'budget': dict(DEFAULT_BUDGET), 'options': {}}
    path = store_dir(root, run, session_id)
    if os.path.isfile(os.path.join(path, 'windows.tsv')):
        spec['t_from_ns'], spec['t_to_ns'] = session_bounds(path)
    return validate(spec)


def is_whole_session(spec, store_path):
    lo, hi = session_bounds(store_path)
    return spec['t_from_ns'] in (None, lo) and spec['t_to_ns'] in (None, hi)


def view_dir(root, run, session_id, spec):
    """Where `spec`'s outputs go: the session out dir, or views/<from>-<to> for a sub-interval."""
    base = out_dir(root, run, session_id)
    path = store_dir(root, run, session_id)
    if is_whole_session(spec, path):
        return base
    t0, t1 = resolve_interval(spec, path)
    return os.path.join(base, 'views', f'{t0}-{t1}')


def wants(spec, panel):
    return panel in spec['panels']


def kind_allowed(spec, name):
    tr = spec['tracks']
    if tr['include_kinds'] and name not in tr['include_kinds']:
        return False
    return name not in tr['exclude_kinds']
