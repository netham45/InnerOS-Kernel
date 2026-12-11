#!/usr/bin/env python3
"""Durable host collector for the standalone loader's PHASE3_ACK_CHANNEL (loader patch 10-ack-channel).

The loader listens on TCP 9634 after launch, accepts exactly one connection, sends
`PHASE3_ACK <name> a=<hex16> b=<hex16>\\n` per phase marker and waits for one `K` byte. Each line is appended
to the marker log and fsynced BEFORE the `K` is sent, so the last durable line names the last step reached if
the console is lost. The terminal line is `PHASE3_RESULT status=N ...`. Silence longer than `silence` seconds
(the loader may be wedged) ends the collection with outcome `silence`; the caller decides about the owned stop.

This is the only thing that may connect to 9634 (same rule as ps5_iface_gateway). Use it only through
`ps5/loader_run.py`, which owns the console safety gates.
"""
import json
import os
from pathlib import Path
import re
import socket
import threading
import time

PORT = 9634
RESULT_RE = re.compile(r'PHASE3_RESULT status=(-?\d+) pid=(\d+)')
MARKER_RE = re.compile(r'PHASE3_ACK ([A-Za-z0-9_-]+) a=([0-9a-f]{16}) b=([0-9a-f]{16})$')
# Core mode (loader patch 40) ring dump and klog capture (patch 50): data lines of <= 0x1000 bytes.
RING_RE = re.compile(r'PHASE3_ACK (ring|ring-header|ring0|ring0-header|klog-pre|klog-post|sys-buf) off=([0-9a-f]{16}) len=([0-9a-f]{4}) ((?:[0-9a-f]{2})*)$')


def _durable_append(path, data, created):
    flags = os.O_WRONLY | os.O_CREAT | os.O_APPEND
    fd = os.open(path, flags, 0o600)
    try:
        os.write(fd, data)
        os.fsync(fd)
    finally:
        os.close(fd)
    if created:
        dir_fd = os.open(os.path.dirname(path) or '.', os.O_RDONLY)
        try:
            os.fsync(dir_fd)
        finally:
            os.close(dir_fd)


class AckCollector(threading.Thread):
    """Connect (bounded retries), acknowledge every marker, stop at PHASE3_RESULT, EOF, error or silence."""

    def __init__(self, host, log_path, *, port=PORT, connect_window=120.0, connect_interval=2.0, connect_timeout=15.0, silence=120.0, follow=False):
        super().__init__(daemon=True, name='loader-ack-collector')
        self.host, self.port = host, port
        self.log_path = Path(log_path)
        self.connect_window, self.connect_interval, self.connect_timeout, self.silence = connect_window, connect_interval, connect_timeout, silence
        self.follow = follow   # keep reading after PHASE3_RESULT (the InnerOS manager keeps forwarding its log)
        self.markers = []
        self.ring_header = None
        self.ring_chunks = []     # (image offset, bytes) in arrival order
        self.prev_ring_chunks = []   # previous run's ring, read before the re-init overwrote it (patch 94): [(offset, bytes)] incl. the header at 0
        self.sys_buf = []   # `sys` session step buffers (patch 99): [(offset, bytes)]
        self.klog = {'klog-pre': [], 'klog-post': []}   # tag -> [(stream offset, bytes)]
        self.result_line = None
        self.loader_status = None
        self.loader_pid = None
        self.outcome = None       # 'result' | 'eof' | 'silence' | 'never-connected' | 'error'
        self.error = None
        self.connected = False
        self.last_marker_at = None
        self._cancel = threading.Event()
        self._tw_restored = set()      # which of the two restore markers were seen since the temporary route last opened
        self._tw_open = False

    # The temporary-route window: from the first marker that says the loader's temporary syscall vector / landing is being installed until BOTH restore markers came back.  While it is open the
    # kernel holds loader-installed state (a temporary syscall vector, flipped leaves): killing the loader there is never the recovery (loader_run.py suppresses its owned stop).
    TW_OPEN = ('temp-route-preflight', 'temp-vector-live', 'temp-syscall-begin')
    TW_CLOSE = ('temp-vector-restored', 'temp-landing-restored')

    @property
    def temp_window_open(self):
        return self._tw_open

    def _track_window(self, line):
        parts = line.split()
        name = parts[1] if len(parts) > 1 and parts[0] == 'PHASE3_ACK' else None
        if name in self.TW_OPEN:
            self._tw_open = True
            self._tw_restored = set()
        elif name in self.TW_CLOSE and self._tw_open:
            self._tw_restored.add(name)
            if len(self._tw_restored) == len(self.TW_CLOSE):
                self._tw_open = False

    def cancel(self):
        self._cancel.set()

    def _log(self, text):
        line = f'{time.time():.3f} {text}\n'.encode()
        _durable_append(self.log_path, line, not self.log_path.exists())

    def _connect(self):
        deadline = time.monotonic() + self.connect_window
        while not self._cancel.is_set():
            try:
                return socket.create_connection((self.host, self.port), timeout=self.connect_timeout)
            except OSError as error:
                if time.monotonic() + self.connect_interval > deadline:
                    self.error = f'{type(error).__name__}: {error}'
                    return None
                self._cancel.wait(self.connect_interval)
        return None

    def run(self):
        try:
            conn = self._connect()
            if conn is None:
                self.outcome = 'cancelled' if self._cancel.is_set() else 'never-connected'
                return
            self.connected = True
            self._log('CONNECTED')
            self.last_marker_at = time.monotonic()
            conn.settimeout(1.0)
            pending = b''
            with conn:
                while not self._cancel.is_set():
                    try:
                        data = conn.recv(4096)
                    except socket.timeout:
                        if time.monotonic() - self.last_marker_at > self.silence:
                            self._log(f'SILENCE>{self.silence}s')
                            self.outcome = 'silence'
                            return
                        continue
                    if not data:
                        self._log('EOF')
                        if self.outcome != 'result':
                            self.outcome = 'eof'
                        return
                    pending += data
                    while b'\n' in pending:
                        raw, pending = pending.split(b'\n', 1)
                        line = raw.decode('ascii', 'replace')
                        self.last_marker_at = time.monotonic()
                        if line.startswith('PHASE3_RESULT '):
                            self._log(line)
                            self.result_line = line
                            found = RESULT_RE.match(line)
                            if found:
                                self.loader_status, self.loader_pid = int(found[1]), int(found[2])
                            self.outcome = 'result'
                            if self.follow:
                                continue
                            return
                        ring = RING_RE.match(line)
                        if ring:
                            data = bytes.fromhex(ring[4])
                            if len(data) != int(ring[3], 16) or len(data) > 0x1000:
                                raise ValueError(f'ring line length mismatch: {line[:80]!r}')
                            self._log(line)   # fsynced before the reply
                            if ring[1] == 'ring-header':
                                self.ring_header = data
                            elif ring[1] in ('ring0', 'ring0-header'):
                                self.prev_ring_chunks.append((int(ring[2], 16), data))
                            elif ring[1] == 'sys-buf':
                                self.sys_buf.append((int(ring[2], 16), data))
                            elif ring[1].startswith('klog-'):
                                self.klog[ring[1]].append((int(ring[2], 16), data))
                            else:
                                self.ring_chunks.append((int(ring[2], 16), data))
                            self.markers.append(f'PHASE3_ACK {ring[1]} off={ring[2]} len={ring[3]}')
                            conn.sendall(b'K')
                            continue
                        if MARKER_RE.match(line):
                            self._log(line)   # fsynced before the reply
                            self.markers.append(line)
                            self._track_window(line)
                            conn.sendall(b'K')
                            continue
                        raise ValueError(f'unexpected loader line: {line!r}')
        except Exception as error:  # noqa: BLE001 - recorded, never raised into the harness
            self.error = f'{type(error).__name__}: {error}'
            self.outcome = 'error'
            try:
                self._log('ERROR ' + self.error)
            except OSError:
                pass
        finally:
            if self.outcome is None:
                self.outcome = 'cancelled'

    def summary(self):
        return {'outcome': self.outcome, 'error': self.error, 'connected': self.connected,
                'log_bytes': self.log_path.stat().st_size if self.log_path.exists() else 0,
                'markers': len(self.markers),
                'last_marker': self.markers[-1] if self.markers else None, 'temp_window_open': self._tw_open,
                'loader_status': self.loader_status, 'loader_pid': self.loader_pid,
                'result_line': self.result_line, 'log': str(self.log_path),
                'ring_header_bytes': len(self.ring_header or b''),
                'ring_chunks': len(self.ring_chunks), 'ring_bytes': sum(len(c) for _o, c in self.ring_chunks),
                'klog_pre_bytes': sum(len(c) for _o, c in self.klog['klog-pre']),
                'klog_post_bytes': sum(len(c) for _o, c in self.klog['klog-post'])}


if __name__ == '__main__':
    import argparse
    import sys
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', default=os.environ.get('PS5_HOST', '192.168.3.211'))
    parser.add_argument('--log', required=True, type=Path)
    parser.add_argument('--connect-window', type=float, default=120.0)
    parser.add_argument('--silence', type=float, default=120.0)
    parser.add_argument('--follow', action='store_true', help='keep reading after PHASE3_RESULT')
    args = parser.parse_args()
    collector = AckCollector(args.host, args.log, connect_window=args.connect_window, silence=args.silence, follow=args.follow)
    collector.start()
    collector.join()
    print(json.dumps(collector.summary(), sort_keys=True))
    sys.exit(0 if collector.outcome == 'result' and collector.loader_status == 0 else 1)
