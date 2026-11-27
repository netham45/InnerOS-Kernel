#!/usr/bin/env python3
"""Bootstrap only the project's disposable VM through its serial login."""
import base64
import json
from pathlib import Path
import re
import shlex
import socket
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]

def main():
    key = ROOT / 'vm/id_ed25519'
    if not key.exists():
        subprocess.run(['ssh-keygen', '-t', 'ed25519', '-N', '', '-f', str(key)], check=True)
    public = key.with_suffix('.pub').read_text().strip()
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(600)
    sock.connect(str(ROOT / 'artifacts/serial.sock'))
    transcript = bytearray()
    def expect(pattern):
        pending = bytearray()
        deadline = time.monotonic() + 600
        while time.monotonic() < deadline:
            match = re.search(pattern, pending)
            if match:
                return match
            data = sock.recv(65536)
            if not data:
                raise RuntimeError('serial socket closed')
            transcript.extend(data)
            pending.extend(data)
            print(data.decode(errors='replace'), end='', flush=True)
        raise TimeoutError(pattern)
    def send(text):
        # Pace writes so KVM cannot overrun the emulated UART's guest-side
        # input queue. TCG was slow enough to hide dropped long command lines.
        encoded = text.encode()
        for offset in range(0, len(encoded), 16):
            sock.sendall(encoded[offset:offset + 16])
            time.sleep(0.01)
        sock.sendall(b'\r')
        time.sleep(0.05)
    try:
        send('')
        prompt = expect(rb'login:|root@[^\r\n]*[#] ?')
        if prompt.group() == b'login:':
            send('root')
            expect(rb'root@[^\r\n]*[#] ?')
        payload = base64.b64encode((ROOT / 'scripts/vm-provision.sh').read_bytes()).decode()
        send(': > /tmp/lkl-provision.b64')
        expect(rb'root@[^\r\n]*[#] ?')
        for offset in range(0, len(payload), 400):
            send('echo ' + shlex.quote(payload[offset:offset + 400]) + ' >> /tmp/lkl-provision.b64')
            expect(rb'root@[^\r\n]*[#] ?')
        send('base64 -d /tmp/lkl-provision.b64 > /tmp/lkl-provision.sh')
        expect(rb'root@[^\r\n]*[#] ?')
        send('env SSH_PUBLIC_KEY=' + shlex.quote(public) + ' sh /tmp/lkl-provision.sh; printf "\\nBOOTSTRAP_STATUS:%d\\n" $?')
        match = expect(rb'\r?\nBOOTSTRAP_STATUS:(\d+)\r?\n')
        status = int(match.group(1))
        (ROOT / 'artifacts/bootstrap-result.json').write_text(json.dumps({'exit_status': status}) + '\n')
        if status:
            raise SystemExit(status)
    finally:
        (ROOT / 'artifacts/bootstrap-console.log').write_bytes(transcript)
        sock.close()

if __name__ == '__main__':
    main()
