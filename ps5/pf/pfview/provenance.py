"""Bundle binding, kind headers by commit, and the capability matrix.

Kind headers are always read from git objects (`git show <commit>:<path>`), never
from a working tree. Hosts without the repos (kvmhost) read the same content from
a snapshot cache written by `python3 -m pfview export-provenance`.
"""

import fnmatch
import hashlib
import json
import os
import re
import subprocess
import sys
from collections import OrderedDict

import pf_analyze

HOME = os.path.expanduser('~')
REPOS = {
    'kernel': os.environ.get('PFVIEW_KERNEL_REPO', os.path.join(HOME, 'lkl-freebsd')),
    'frontend': os.environ.get('PFVIEW_FRONTEND_REPO', os.path.join(HOME, 'ps5_wayland')),
    'launcher': os.environ.get('PFVIEW_LAUNCHER_REPO',
                               os.path.join(HOME, 'inneros', 'InnerOS-Launcher')),
}
KIND_DIRS = {'kernel': ('core/include', 'lkl_pf_kinds_*.h'),
             'frontend': ('common/ps5log', 'pf_kinds_*.h')}
# A launch's `attaching before exec` line precedes the compositor entry by well under 1 s.
LAUNCH_TO_ENTRY_MS = 1500
PREFIX_DECREASE_MS = 1000
LAYERS = ('core', 'comp', 'gpud', 'radv', 'venus', 'hcpu')


# ---------------------------------------------------------------- git access

def _git(repo, *args):
    if not os.path.isdir(repo):
        return None
    try:
        out = subprocess.run(['git', '-C', repo, *args], stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, check=True)
    except (subprocess.CalledProcessError, FileNotFoundError):
        return None
    return out.stdout.decode('utf-8', 'replace')


def resolve_commit(repo, ref):
    out = _git(repo, 'rev-parse', '--verify', '--quiet', f'{ref}^{{commit}}')
    return out.strip() if out else None


def git_show(repo, commit, path):
    return _git(repo, 'show', f'{commit}:{path}')


def git_list(repo, commit, folder):
    out = _git(repo, 'ls-tree', '--name-only', commit, folder.rstrip('/') + '/')
    return out.split() if out else []


def collect_headers(repo, commit, which):
    folder, pattern = KIND_DIRS[which]
    files = OrderedDict()
    for path in sorted(git_list(repo, commit, folder)):
        if fnmatch.fnmatch(os.path.basename(path), pattern):
            text = git_show(repo, commit, path)
            if text is not None:
                files[path] = text
    return files


def collect_snapshot(kernel_tag, frontend_tag, repos=None):
    """Read tag -> commit -> kind headers out of git. Returns a JSON-able dict."""
    repos = repos or REPOS
    snap = {'kernel_tag': kernel_tag, 'frontend_tag': frontend_tag}
    for which, tag in (('kernel', kernel_tag), ('frontend', frontend_tag)):
        commit = resolve_commit(repos[which], tag)
        if not commit:
            raise LookupError(f'{which} tag {tag} not found in {repos[which]}')
        files = collect_headers(repos[which], commit, which)
        if not files:
            raise LookupError(f'{which} {tag} ({commit}) has no kind headers')
        snap[f'{which}_commit'] = commit
        snap[f'{which}_headers'] = files
    return snap


def collect_pins(launcher_tag, repos=None):
    repos = repos or REPOS
    text = git_show(repos['launcher'], launcher_tag, 'deps/pins.json')
    if text is None:
        raise LookupError(f'launcher tag {launcher_tag} deps/pins.json not found')
    return {'launcher_tag': launcher_tag, 'launcher_commit': resolve_commit(repos['launcher'], launcher_tag),
            'pins': json.loads(text)}


def _snap_name(kernel_tag, frontend_tag):
    return f'bundle-{kernel_tag}__{frontend_tag}.json'


def _pins_name(launcher_tag):
    return f'pins-{launcher_tag}.json'


def _cache_read(cache_dir, name):
    if cache_dir:
        path = os.path.join(cache_dir, name)
        if os.path.isfile(path):
            with open(path) as f:
                return json.load(f)
    return None


def load_snapshot(kernel_tag, frontend_tag, cache_dir=None):
    snap = _cache_read(cache_dir, _snap_name(kernel_tag, frontend_tag))
    if snap:
        return snap
    try:
        return collect_snapshot(kernel_tag, frontend_tag)
    except LookupError as e:
        raise LookupError(f'{e}; run `python3 -m pfview export-provenance --kernel {kernel_tag} '
                          f'--frontend {frontend_tag} --to <host>:<cache dir>` on a host with the repos')


def load_pins(launcher_tag, cache_dir=None):
    pins = _cache_read(cache_dir, _pins_name(launcher_tag))
    if pins:
        return pins
    return collect_pins(launcher_tag)


def export_provenance(kernel_tag, frontend_tag, launcher_tag=None):
    """-> {filename: json_text} to install into the cache directory of another host."""
    out = {_snap_name(kernel_tag, frontend_tag):
           json.dumps(collect_snapshot(kernel_tag, frontend_tag), sort_keys=True)}
    if launcher_tag:
        out[_pins_name(launcher_tag)] = json.dumps(collect_pins(launcher_tag), sort_keys=True)
    return out


# ------------------------------------------------------------ kind parsing

class TextTree:
    """Path-like view over in-memory header texts, enough for pf_analyze.read_kinds."""

    def __init__(self, files, prefix=''):
        self.files = files
        self.prefix = prefix

    def __truediv__(self, name):
        return TextTree(self.files, (self.prefix.rstrip('/') + '/' + name).lstrip('/'))

    def __str__(self):
        return self.prefix

    def glob(self, pattern):
        folder = self.prefix.rstrip('/') + '/'
        for path in self.files:
            if path.startswith(folder) and '/' not in path[len(folder):] \
                    and fnmatch.fnmatch(path[len(folder):], pattern):
                yield TextFile(self.files, path)


class TextFile(str):
    def __new__(cls, files, path):
        obj = super().__new__(cls, path)
        obj.files = files
        return obj

    def read_text(self, encoding='utf-8'):
        return self.files[str(self)]


def read_kinds_from_snapshot(snap):
    """pf_analyze.read_kinds over the snapshot's header texts. -> (names, numbers)."""
    return pf_analyze.read_kinds(TextTree(snap['kernel_headers']), TextTree(snap['frontend_headers']))


def kinds_json(kinds):
    names, numbers = kinds
    out = {}
    for layer, by_number in numbers.items():
        out[layer] = {str(num): {'name': name, 'doc': names[layer].get(name, '')}
                      for num, name in sorted(by_number.items())}
    return out


def kind_family(name):
    if name.startswith('RADV_'):
        return 'radv'
    if name.startswith('VIRGL_'):
        return 'venus'
    if name.startswith('HCPU_'):
        return 'hcpu'
    return None


# ----------------------------------------------------------- manager log

_MGR_LINE = re.compile(rb'^\[(\d+) ms\] ([^:]+): (.*?)\r?$')
_BUILD = re.compile(r'Bundle: build (\w+) tag=(\S+)')
_STAGED = re.compile(r'Bundle: staged (\S+) sha256=([0-9a-f]{64})')
_ASSET = re.compile(r'BigApp asset path=(\S+) sha256=([0-9a-f]{64})')
_LAUNCH = re.compile(r'BigApp child=(\d+) parent=\d+; attaching before exec')


class ManagerLog:
    """Blocks (`main entered`) and BigApp launches from the manager stream (logs-9645)."""

    def __init__(self):
        self.blocks = []
        self.launches = []
        self.errors = []        # (prefix_ms, order, text)
        self.hosterr_maps = []  # (prefix_ms, order, text, pos)
        self.lines = 0

    @classmethod
    def parse(cls, lines):
        """lines: iterable of bytes lines in file order, newline kept (for byte offsets)."""
        self = cls()
        epoch = 0
        last_prefix = None
        block = None
        asset = {}
        pos = 0
        for order, line in enumerate(lines):
            pos += len(line)
            self.lines += 1
            m = _MGR_LINE.match(line)
            if not m:
                continue
            prefix = int(m.group(1))
            text = m.group(3).decode('utf-8', 'replace')
            if last_prefix is not None and prefix < last_prefix - PREFIX_DECREASE_MS:
                epoch += 1
            last_prefix = prefix
            if text == 'main entered':
                block = {'order': order, 'prefix_ms': prefix, 'epoch': epoch,
                         'tags': {}, 'staged': {}}
                self.blocks.append(block)
                asset = {}
                continue
            b = _BUILD.search(text)
            if b and block is not None:
                block['tags'][b.group(1)] = b.group(2)
                continue
            s = _STAGED.search(text)
            if s and block is not None:
                block['staged'][s.group(1)] = s.group(2)
                continue
            a = _ASSET.search(text)
            if a:
                asset[os.path.basename(a.group(1))] = a.group(2)
                continue
            if 'BigApp' in text or text.startswith('Bundle') or 'rc=0x' in text:
                l = _LAUNCH.search(text)
                if l:
                    self.launches.append({
                        'order': order, 'prefix_ms': prefix, 'epoch': epoch, 'pid': int(l.group(1)),
                        'end': pos, 'block': block, 'assets': dict(asset), 'bound': False})
                continue
            if text.startswith('hosterr-map '):         # manager/src/hosterr.c: the host part file's hole/mapped state for a core host read error
                self.hosterr_maps.append((prefix, order, text, pos))
                continue
            low = text.lower()
            if ('error' in low or 'fail' in low or 'terminated' in low or 'signal' in low
                    or 'crash' in low or 'exit' in low) and 'rc=0x0' not in text:
                self.errors.append((prefix, order, text, pos))
        return self


def bind_launch(mlog, pid, entry_prefix_ms):
    """Bind a compositor entry to its manager launch and bundle block, or None."""
    best = None
    for launch in mlog.launches:
        if launch['pid'] != pid or launch['bound']:
            continue
        delta = entry_prefix_ms - launch['prefix_ms']
        if 0 <= delta <= LAUNCH_TO_ENTRY_MS and (best is None or delta < best[0]):
            best = (delta, launch)
    if best is None:
        return None
    launch = best[1]
    launch['bound'] = True
    block = launch['block']
    if block is None or block['epoch'] != launch['epoch']:
        return {'launch': launch, 'bundle': None}
    staged = block['staged']
    compositor = staged.get('ps5wl-compositor.elf')
    tags = block['tags']
    bundle = {
        'launcher': tags.get('launcher'), 'kernel': tags.get('kernel'),
        'loader': tags.get('loader'), 'frontend': tags.get('frontend'),
        'images': tags.get('images'), 'blob_sha': staged.get('lkl-core-ps5.blob'),
        'compositor_sha': compositor,
        'verified': bool(compositor and launch['assets'].get('ps5wl-compositor.elf') == compositor),
        'launch_prefix_ms': launch['prefix_ms'],
    }
    return {'launch': launch, 'bundle': bundle}


# ------------------------------------------------------------ legacy runs

def _file_sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            chunk = f.read(1 << 22)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def find_published_tag(published_dir, sha, size=None, cache_dir=None):
    """Launcher tag whose published inneros-launcher.elf has this sha256, or None."""
    if not os.path.isdir(published_dir):
        return None
    cache_path = os.path.join(cache_dir, 'published-shas.json') if cache_dir else None
    cache = {}
    if cache_path and os.path.isfile(cache_path):
        with open(cache_path) as f:
            cache = json.load(f)
    found = None
    dirty = False
    for tag in sorted(os.listdir(published_dir)):
        elf = os.path.join(published_dir, tag, 'inneros-launcher.elf')
        if not os.path.isfile(elf):
            continue
        st = os.stat(elf)
        if size is not None and st.st_size != size:
            continue
        key = f'{tag}:{st.st_size}:{int(st.st_mtime)}'
        digest = cache.get(key)
        if digest is None:
            digest = _file_sha256(elf)
            cache[key] = digest
            dirty = True
        if digest == sha:
            found = tag
            break
    if dirty and cache_path:
        os.makedirs(cache_dir, exist_ok=True)
        with open(cache_path, 'w') as f:
            json.dump(cache, f, sort_keys=True)
    return found


def bind_legacy(run_dir, cache_dir=None, published_dir=None):
    """Legacy run: result.json bundle_sha256 -> launcher tag -> deps/pins.json."""
    result_path = os.path.join(run_dir, 'result.json')
    if not os.path.isfile(result_path):
        return None
    with open(result_path) as f:
        result = json.load(f)
    sha = result.get('bundle_sha256')
    if not sha:
        return None
    size = None
    run_json = os.path.join(run_dir, 'manager-run.jsonl')
    if os.path.isfile(run_json):
        with open(run_json) as f:
            for line in f:
                try:
                    d = json.loads(line)
                except ValueError:
                    continue
                if d.get('sha256') == sha and d.get('size'):
                    size = int(d['size'])
    published_dir = published_dir or os.path.join(os.path.dirname(os.path.abspath(run_dir.rstrip('/'))),
                                                  '..', 'published')
    published_dir = os.path.normpath(published_dir)
    tag = find_published_tag(published_dir, sha, size, cache_dir)
    bundle = {'launcher': tag, 'kernel': None, 'loader': None, 'frontend': None, 'images': None,
              'blob_sha': None, 'compositor_sha': None, 'verified': False, 'blob_elf_sha': sha}
    if tag:
        bundle['verified'] = True
        try:
            pins = load_pins(tag, cache_dir)['pins']
            bundle['kernel'] = pins.get('core', {}).get('tag')
            bundle['loader'] = pins.get('loader', {}).get('tag')
            bundle['frontend'] = pins.get('frontend', {}).get('tag')
            bundle['images'] = pins.get('provisioner', {}).get('tag')
        except LookupError as e:
            bundle['note'] = str(e)
    return bundle


# ---------------------------------------------------------- capability

def parse_cmdline_pf(text):
    """-> (pf, pf_targets) strings from a kernel command line, either may be None."""
    pf = targets = None
    for tok in text.split():
        if tok.startswith('pf='):
            pf = tok[3:]
        elif tok.startswith('pf_targets='):
            targets = tok[len('pf_targets='):]
    return pf, targets


def capability(facts, layers_seen, kind_families, hcpu, venus_profile):
    """Capability matrix.

    layers_seen: set of layer names with records (core/gpud/comp);
    kind_families: set of 'radv'/'venus'/'hcpu' with records;
    hcpu: dict(first_set=bool, start_rc=int|None, stopped_errno=int|None);
    venus_profile: text of the mirror `venus-profile:` line bound to this entry, or None.
    """
    cmd_pf = facts.get('cmdline_pf')
    targets = facts.get('pf_targets')
    enabled = None
    if cmd_pf is not None:
        enabled = cmd_pf not in ('0', 'off', 'none', '')
    layers = {}
    for layer in ('core', 'comp', 'gpud'):
        if layer in layers_seen:
            layers[layer] = 'on'
        elif enabled is False:
            layers[layer] = 'off'
        elif enabled:
            layers[layer] = 'enabled-but-failed'
        else:
            layers[layer] = 'unknown'
    layers['radv'] = 'on' if 'radv' in kind_families else (
        'enabled-but-failed' if ('comp' in layers_seen or 'gpud' in layers_seen) and enabled else 'unknown')
    if 'venus' in kind_families:
        layers['venus'] = 'on'
    elif venus_profile is not None:
        layers['venus'] = 'off' if 'removed' in venus_profile else 'enabled-but-failed'
    else:
        layers['venus'] = 'unknown'
    if hcpu.get('first_set') or 'hcpu' in kind_families:
        layers['hcpu'] = 'on'
    elif hcpu.get('start_rc') not in (None, 0) or hcpu.get('stopped_errno') is not None:
        layers['hcpu'] = 'enabled-but-failed'
    elif hcpu.get('start_rc') == 0:
        layers['hcpu'] = 'on'
    else:
        layers['hcpu'] = 'unknown'
    out = {'cmdline_pf': cmd_pf, 'pf_targets': targets, 'layers': layers}
    if venus_profile is not None:
        out['venus_profile'] = venus_profile
    if hcpu.get('start_rc') is not None:
        out['hcpu_start_rc'] = hcpu['start_rc']
    if hcpu.get('stopped_errno') is not None:
        out['hcpu_stopped_errno'] = hcpu['stopped_errno']
    return out
