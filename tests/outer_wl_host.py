#!/usr/bin/env python3
"""Host test of fixtures/outer_wl.c (the stand-in outer compositor + grim of the FreeBSD 11.x tiers) with a raw-protocol Wayland client on the workstation: registry and binds,
the xdg_toplevel configure (fullscreen, the output's size), wl_shm pools and buffers over SCM_RIGHTS, frame callbacks and buffer releases, a screenshot through the `grim` mode
(`grim -t ppm FILE`: the pixels of the newest presented buffer, converted from XRGB8888, black outside the buffer), a second connection replacing the first, and the control "info".
Prints one JSON line; exit 0 iff every check holds."""
import array
import json
import os
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / 'fixtures/outer_wl.c'


class Client:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(path)
        self.buf = b''
        self.next_id = 2
        self.events = []

    def new_id(self):
        i = self.next_id
        self.next_id += 1
        return i

    def send(self, obj, op, payload=b'', fds=()):
        msg = struct.pack('<II', obj, ((8 + len(payload)) << 16) | op) + payload
        anc = [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', fds))] if fds else []
        self.s.sendmsg([msg], anc)

    def pump(self, timeout=0.5):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            r, _, _ = select.select([self.s], [], [], 0.05)
            if not r:
                continue
            data = self.s.recv(65536)
            if not data:
                return False
            self.buf += data
            while len(self.buf) >= 8:
                obj, h = struct.unpack_from('<II', self.buf)
                size, op = h >> 16, h & 0xffff
                if len(self.buf) < size:
                    break
                self.events.append((obj, op, self.buf[8:size]))
                self.buf = self.buf[size:]
        return True

    def take(self, obj, op):
        found = [e for e in self.events if e[0] == obj and e[1] == op]
        self.events = [e for e in self.events if not (e[0] == obj and e[1] == op)]
        return found


def string(s):
    b = s.encode() + b'\0'
    return struct.pack('<I', len(b)) + b + b'\0' * (-len(b) % 4)


def main():
    checks = {}
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'sway'
        cc = subprocess.run(['cc', '-O1', '-Wall', '-Wextra', '-o', str(exe), str(SRC)], capture_output=True, text=True)
        checks['compiles_clean'] = cc.returncode == 0 and 'warning: unused' not in cc.stderr
        if cc.returncode != 0:
            print(json.dumps(dict(ok=False, checks=checks, cc=cc.stderr[-500:])))
            return 1
        grim = Path(tmp) / 'grim'
        os.link(exe, grim)
        conf = Path(tmp) / 'sway.conf'
        conf.write_text('output HEADLESS-1 resolution 320x200 position 0,0\n')
        env = dict(os.environ, XDG_RUNTIME_DIR=tmp)
        srv = subprocess.Popen([str(exe), '-c', str(conf)], env=env, stderr=subprocess.PIPE)
        try:
            for _ in range(100):
                if (Path(tmp) / 'wayland-0').exists() and (Path(tmp) / 'outer-wl.ctl').exists():
                    break
                time.sleep(0.05)
            ctl_info = subprocess.run([str(grim), '-t', 'ppm', str(Path(tmp) / 'none.ppm')], env=env, capture_output=True, text=True)
            checks['grim_before_any_frame_fails'] = ctl_info.returncode != 0 and 'no-frame' in ctl_info.stderr

            c = Client(str(Path(tmp) / 'wayland-0'))
            reg = c.new_id()
            c.send(1, 1, struct.pack('<I', reg))                       # get_registry
            c.pump(0.4)
            globs = {}
            for _, _, p in c.take(reg, 0):
                name, n = struct.unpack_from('<II', p)
                iface = p[8:8 + n - 1].decode()
                globs[iface] = name
            checks['registry_lists_five'] = sorted(globs) == ['wl_compositor', 'wl_output', 'wl_seat', 'wl_shm', 'xdg_wm_base']

            def bind(iface, version):
                oid = c.new_id()
                c.send(reg, 0, struct.pack('<I', globs[iface]) + string(iface) + struct.pack('<II', version, oid))
                return oid
            comp, shm, wm, seat, out = bind('wl_compositor', 4), bind('wl_shm', 1), bind('xdg_wm_base', 3), bind('wl_seat', 5), bind('wl_output', 3)
            c.pump(0.4)
            checks['shm_formats'] = sorted(struct.unpack('<I', p)[0] for _, _, p in c.take(shm, 0)) == [0, 1]
            caps = [struct.unpack('<I', p)[0] for _, _, p in c.take(seat, 0)]
            checks['seat_has_pointer_and_keyboard'] = caps == [3]
            mode = c.take(out, 1)
            checks['output_mode_is_the_configured_size'] = bool(mode) and struct.unpack('<IIII', mode[0][2])[1:3] == (320, 200)
            kbd = c.new_id()
            c.send(seat, 1, struct.pack('<I', kbd))                    # get_keyboard
            c.pump(0.3)
            checks['keyboard_gets_a_keymap'] = len(c.take(kbd, 0)) == 1

            surf, xs, top = c.new_id(), c.new_id(), c.new_id()
            c.send(comp, 0, struct.pack('<I', surf))
            c.send(wm, 2, struct.pack('<II', xs, surf))
            c.send(xs, 1, struct.pack('<I', top))
            c.send(top, 11, struct.pack('<I', 0))                      # set_fullscreen(null)
            c.send(surf, 6)                                            # commit: asks for the configure
            c.pump(0.4)
            conf_ev = c.take(top, 0)
            checks['toplevel_configured_fullscreen_to_the_output'] = bool(conf_ev) and struct.unpack_from('<II', conf_ev[0][2]) == (320, 200) and struct.unpack_from('<I', conf_ev[0][2], 8)[0] == 4 \
                and struct.unpack_from('<I', conf_ev[0][2], 12)[0] == 2
            checks['xdg_surface_configure'] = len(c.take(xs, 0)) == 1
            c.send(xs, 4, struct.pack('<I', 101))                      # ack_configure

            w, h = 160, 100
            fd = os.memfd_create('pool')
            os.ftruncate(fd, w * h * 4 * 2)
            pix = bytearray(w * h * 4)
            for y in range(h):
                for x in range(w):
                    pix[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes((x & 255, y & 255, 7, 255))    # B G R X: red 7, green y, blue x
            os.pwrite(fd, bytes(pix), 0)
            os.pwrite(fd, bytes(w * h * 4), w * h * 4)
            pool = c.new_id()
            c.send(shm, 0, struct.pack('<II', pool, w * h * 4 * 2), fds=(fd,))
            b1, b2 = c.new_id(), c.new_id()
            c.send(pool, 0, struct.pack('<IIIIII', b1, 0, w, h, w * 4, 1))
            c.send(pool, 0, struct.pack('<IIIIII', b2, w * h * 4, w, h, w * 4, 1))
            cb = c.new_id()
            c.send(surf, 1, struct.pack('<Iii', b1, 0, 0))             # attach
            c.send(surf, 3, struct.pack('<I', cb))                     # frame
            c.send(surf, 6)
            c.pump(0.5)
            checks['frame_callback_done'] = len(c.take(cb, 0)) == 1

            shot = Path(tmp) / 'shot.ppm'
            r = subprocess.run([str(grim), '-t', 'ppm', str(shot)], env=env, capture_output=True, text=True)
            data = shot.read_bytes() if r.returncode == 0 else b''
            head = b'P6\n320 200\n255\n'
            checks['grim_ppm_header'] = data.startswith(head) and len(data) == len(head) + 320 * 200 * 3
            body = data[len(head):]
            px = lambda x, y: tuple(body[(y * 320 + x) * 3:(y * 320 + x) * 3 + 3])
            checks['grim_pixels_are_the_buffer_rgb'] = checks['grim_ppm_header'] and px(0, 0) == (7, 0, 0) and px(10, 5) == (7, 5, 10) and px(159, 99) == (7, 99, 159)
            checks['grim_black_outside_the_buffer'] = checks['grim_ppm_header'] and px(160, 0) == (0, 0, 0) and px(0, 100) == (0, 0, 0) and px(319, 199) == (0, 0, 0)

            cb2 = c.new_id()
            c.send(surf, 1, struct.pack('<Iii', b2, 0, 0))             # the second (black) buffer becomes the screen
            c.send(surf, 3, struct.pack('<I', cb2))
            c.send(surf, 6)
            c.pump(0.5)
            rel = c.take(b1, 0)
            checks['previous_buffer_released_after_the_next_frame'] = len(rel) == 1 and len(c.take(cb2, 0)) == 1
            r = subprocess.run([str(grim), '-t', 'ppm', str(shot)], env=env, capture_output=True, text=True)
            data = shot.read_bytes() if r.returncode == 0 else b''
            checks['grim_follows_the_newest_buffer'] = len(data) > len(head) and set(data[len(head):]) == {0}

            info = subprocess.run(['python3', '-c', 'import socket,sys;s=socket.socket(1);s.connect(sys.argv[1]);s.send(b"info\\n");print(s.recv(4096).decode().strip())', str(Path(tmp) / 'outer-wl.ctl')],
                                  capture_output=True, text=True)
            row = json.loads(info.stdout) if info.stdout.startswith('{') else {}
            checks['info_counts_frames_and_connection'] = row.get('connected') == 1 and row.get('frames') == 2 and row.get('conns') == 1 and row.get('out_w') == 320

            c2 = Client(str(Path(tmp) / 'wayland-0'))                  # a new client replaces the old one (the core's presenter reconnects after a hiccup)
            c2.send(1, 1, struct.pack('<I', c2.new_id()))
            c2.pump(0.4)
            checks['second_connection_replaces_the_first'] = bool(c2.events) and c.pump(0.4) is False
            sh = subprocess.run([str(grim), '-t', 'ppm', str(shot)], env=env, capture_output=True, text=True)
            checks['screen_is_dropped_with_its_client'] = sh.returncode != 0
            checks['server_alive'] = srv.poll() is None
        finally:
            srv.kill()
            srv.wait()
    ok = all(checks.values())
    print(json.dumps(dict(test='outer_wl_host', ok=ok, checks=checks)))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
