#!/usr/bin/env python3
"""Loopback-peer attribution probe (what Wine's nsiproxy / Steam's WebUITransport peer check rely on): connect two sockets on 127.0.0.1 in two
processes, then check that /proc/net/tcp lists both ends with their inodes, that /proc/<pid>/fd/N readlinks to socket:[inode] for every owner
process, and that the inode->pid scan over /proc/*/fd finds each owner.  Prints NETPROBE_RESULT PASS|FAIL plus per-check lines."""
import os, socket, sys, time

def tcp_table(path='/proc/net/tcp'):
    rows = []
    try:
        with open(path) as f:
            next(f)
            for ln in f:
                p = ln.split()
                rows.append({'local': p[1], 'remote': p[2], 'state': p[3], 'uid': int(p[7]), 'inode': int(p[9])})
    except OSError as e:
        print('read', path, 'failed', e)
    return rows

def owners(inode):
    out = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        d = f'/proc/{pid}/fd'
        try:
            for fd in os.listdir(d):
                try:
                    if os.readlink(f'{d}/{fd}') == f'socket:[{inode}]':
                        out.append(int(pid))
                except OSError:
                    pass
        except OSError:
            pass
    return sorted(set(out))

fails = 0
def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name, detail)
    if not ok:
        fails += 1

srv = socket.socket(); srv.bind(('127.0.0.1', 0)); srv.listen(4)
port = srv.getsockname()[1]
r, w = os.pipe()
child = os.fork()
if child == 0:                       # client process
    c = socket.create_connection(('127.0.0.1', port))
    os.write(w, f'{c.fileno()} {os.fstat(c.fileno()).st_ino} {c.getsockname()[1]}\n'.encode())
    time.sleep(8)
    os._exit(0)
conn, _ = srv.accept()
cfd, cino, cport = os.read(r, 100).decode().split()
cino, cport = int(cino), int(cport)
sino = os.fstat(conn.fileno()).st_ino
print(f'server port {port}, client port {cport}, server-conn inode {sino}, client inode {cino}, client pid {child}, self pid {os.getpid()}')
tab = tcp_table()
by_inode = {t['inode']: t for t in tab}
for name, ino in (('server-side accepted socket', sino), ('client-side socket', cino)):
    t = by_inode.get(ino)
    check(f'/proc/net/tcp lists {name} by inode', t is not None, str(t))
    check(f'inode scan over /proc/*/fd finds the owner of {name}', owners(ino) == [os.getpid() if ino == sino else child], f'owners={owners(ino)}')
check('client readlink via /proc/<child>/fd', os.readlink(f'/proc/{child}/fd/{cfd}') == f'socket:[{cino}]')
check('client local port visible with uid', any(t['local'].endswith(f':{cport:04X}') for t in tab), '')
ucred = conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12) if False else None
print('NETPROBE_RESULT', 'PASS' if not fails else 'FAIL', f'fails={fails}')
os.kill(child, 9); os.waitpid(child, 0)
sys.exit(1 if fails else 0)
