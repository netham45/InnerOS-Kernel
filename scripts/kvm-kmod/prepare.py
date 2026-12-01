#!/usr/bin/env python3
"""Run on kvmhost: provision verified images in the assigned slot, then seal bases.

Requires images/official-{11,11.0,14}.qcow2 and matching src.txz archives
verified against FreeBSD's CHECKSUM.SHA256 and release MANIFEST.
"""
import argparse
import datetime
import functools
import hashlib
import http.server
import json
from pathlib import Path
import re
import shlex
import socket
import subprocess
import threading
import time
import urllib.request

BASE = Path('/root/klkl')



def check(command):
    subprocess.run(command, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tier', choices=('11', '11.0', '14'))
    parser.add_argument('--slot', type=int, choices=range(1, 7), default=1)
    parser.add_argument('--resume', action='store_true', help='resume a serial-enabled staging image after failed provisioning')
    args = parser.parse_args()
    tier = args.tier
    images = BASE / 'images'
    slot = BASE / f'slot{args.slot}'
    http_port = 2300 + args.slot * 10 + 1
    slot.mkdir(exist_ok=True)
    final = images / ('freebsd-' + tier + '.qcow2')
    if final.exists():
        raise RuntimeError('prepared base already exists')
    source = images / ('building-' + tier + '.qcow2')
    backing = Path('/root/lkl-freebsd/vm/freebsd-base.qcow2') if tier == '14' else images / f'official-{tier}.qcow2'
    if not args.resume:
        check(['qemu-img', 'create', '-f', 'qcow2', '-F', 'qcow2', '-b', str(backing), str(source)])
        check(['qemu-img', 'resize', str(source), '24G'])
    dump = slot / 'provision-dump.raw'
    with dump.open('wb') as stream:
        stream.truncate(6 * 1024**3)
    (images / 'provision.sh').write_bytes((BASE / 'provision.sh').read_bytes())
    rsync = images / 'rsync-3.1.3.tar.gz'
    if not rsync.exists():
        urllib.request.urlretrieve('https://download.samba.org/pub/rsync/src/rsync-3.1.3.tar.gz', rsync)
    server = http.server.ThreadingHTTPServer(('0.0.0.0', http_port), functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(images)))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%SZ')
    attempt = tier + (('-resume-' if args.resume else '-') + stamp if tier == '11.0'
                      else '-resume-' + stamp if args.resume else '')
    log = slot / ('provision-' + attempt + '.log')
    sockpath = slot / 'provision.sock'
    process = subprocess.Popen(['qemu-system-x86_64', '-machine', 'pc', '-accel', 'kvm', '-cpu', 'host', '-m', '4096', '-smp', '2',
        '-drive', f'file={source},format=qcow2,if=virtio', '-drive', f'file={dump},format=raw,if=virtio',
        '-netdev', f'user,id=n0,hostfwd=tcp:127.0.0.1:{2300 + args.slot * 10}-:2200', '-device', 'virtio-net-pci,netdev=n0',
        '-display', 'none', '-monitor', 'none', '-chardev', f'socket,id=s0,path={sockpath},server=on,wait=off,logfile={log}',
        '-serial', 'chardev:s0', '-qmp', f'unix:{slot}/provision-qmp.sock,server=on,wait=off'])
    sock = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try:
            sock.connect(str(sockpath))
            break
        except (FileNotFoundError, ConnectionRefusedError):
            time.sleep(.1)
    sock.settimeout(5)
    pending = bytearray()
    def expect(pattern, timeout=600):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            match = re.search(pattern, bytes(pending))
            if match:
                del pending[:match.end()]
                return match
            try:
                block = sock.recv(65536)
            except socket.timeout:
                continue
            if not block:
                raise RuntimeError('serial disconnected: ' + log.read_text(errors='replace')[-4000:])
            pending.extend(block)
        raise TimeoutError(str(pattern) + ': ' + log.read_text(errors='replace')[-4000:])
    def send(text):
        encoded = text.encode()
        for offset in range(0, len(encoded), 16):
            sock.sendall(encoded[offset:offset+16])
            time.sleep(.01)
        sock.sendall(b'\r')
    try:
        # The archive image initially uses VGA. Reuse vm-control.py's QMP
        # keyboard method to enable the serial console, then reboot once.
        with socket.socket(socket.AF_UNIX) as control:
            control.settimeout(10)
            control.connect(str(slot / 'provision-qmp.sock'))
            stream = control.makefile('rwb', buffering=0)
            json.loads(stream.readline())
            def execute(name, arguments=None):
                stream.write((json.dumps({'execute':name,'arguments':arguments or {}})+'\n').encode())
                while True:
                    response = json.loads(stream.readline())
                    if 'error' in response:
                        raise RuntimeError(response)
                    if 'return' in response:
                        return
            execute('qmp_capabilities')
            def keyboard(text):
                punctuation = {' ':'spc', '\n':'ret', '-':'minus', '_':'shift-minus',
                               '=':'equal', '/':'slash', '.':'dot', ';':'semicolon'}
                for char in text:
                    key = punctuation.get(char, ('shift-' if char.isupper() else '') + char.lower())
                    execute('human-monitor-command', {'command-line':'sendkey '+key+' 20'})
                    time.sleep(.03)
            if not args.resume:
                time.sleep(35)
                execute('screendump', {'filename':str(slot / ('provision-' + tier + '-login.ppm'))})
                keyboard('root\n')
                time.sleep(2)
                keyboard('sysrc -f /boot/loader.conf console=comconsole boot_serial=YES comconsole_speed=115200; reboot\n')
        expect(rb'login:')
        send('root')
        expect(rb'root@[^\r\n]*[#] ?')
        send('sh')
        expect(rb'[#] ?')
        if tier == '11.0':
            # Unlike the 11.4 cloud image, the 11.0 archive image has no DHCP
            # setting; establish it before fetching any provision inputs.
            send('sysrc ifconfig_vtnet0=DHCP && '
                 '{ ifconfig vtnet0 | grep -q "inet " || dhclient vtnet0; } && '
                 'ifconfig vtnet0 | grep -q "inet "; printf "\\nNETWORK_EXIT:%d\\n" $?')
            network = expect(rb'\r?\nNETWORK_EXIT:(\d+)\r?\n', 180)
            if int(network.group(1)) != 0:
                raise RuntimeError('11.0 DHCP setup failed; see ' + str(log))
        send(f'fetch -o /tmp/provision.sh http://10.0.2.2:{http_port}/provision.sh')
        expect(rb'[#] ?')
        public = (BASE / 'id_ed25519.pub').read_text().strip()
        send('test -s /tmp/provision.sh && env TIER=' + tier + f' HTTP_PORT={http_port} SSH_PUBLIC_KEY=' + shlex.quote(public) + ' sh /tmp/provision.sh; printf "\\nPROVISION_EXIT:%d\\n" $?')
        match = expect(rb'\r?\nPROVISION_EXIT:(\d+)\r?\n', 1800)
        status = int(match.group(1))
        (slot / ('provision-' + attempt + '.json')).write_text(json.dumps({'tier':tier, 'slot':args.slot, 'exit_status':status, 'timed_out':False, 'log':str(log)})+'\n')
        # A rejected provision still shuts down cleanly: a SIGTERM of QEMU
        # leaves the UFS staging disk dirty and can invalidate a later resume.
        send('shutdown -p now')
        # Drain the UART socket during shutdown: a backpressured chardev can
        # otherwise stall the guest in its final kernel console output.
        deadline = time.monotonic() + 240
        while process.poll() is None and time.monotonic() < deadline:
            try:
                if not sock.recv(65536):
                    break
            except socket.timeout:
                pass
        process.wait(timeout=10)
        if process.returncode:
            raise RuntimeError('QEMU status ' + str(process.returncode))
        if status:
            raise RuntimeError('provisioning failed; see ' + str(log))
        source.chmod(0o444)
        source.rename(final)
        manifest = images / 'SHA256.json'
        rows = json.loads(manifest.read_text())
        with final.open('rb') as image:
            rows[tier]['prepared_sha256'] = hashlib.file_digest(image, 'sha256').hexdigest()
        rows[tier]['prepared_image'] = str(final)
        rows[tier]['prepared_backing'] = str(backing)
        rows[tier]['management_port'] = 2200
        manifest.write_text(json.dumps(rows, indent=2) + '\n')
        print(json.dumps({'tier':tier,'exit_status':0,'timed_out':False,'image':str(final)}))
    finally:
        sock.close()
        server.shutdown()
        if process.poll() is None:
            process.terminate()
            process.wait(timeout=20)


if __name__ == '__main__':
    main()
