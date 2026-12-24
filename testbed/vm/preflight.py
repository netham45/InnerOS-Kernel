#!/usr/bin/env python3
"""FreeBSD slot VM: initialise gpud's EGL/VirGL before the core's bounded capset probe (as scripts/core-venus-dri3.py does).
   preflight.py SOCKET"""
import socket
import struct
import sys

with socket.socket(socket.AF_UNIX) as sock:
    sock.settimeout(60)
    sock.connect(sys.argv[1])
    with sock.makefile('rwb') as wire:
        name = b'tb-preflight\0'
        wire.write(struct.pack('=II', len(name), 8) + name)  # CREATE_RENDERER

        def request(op, *words):
            wire.write(struct.pack(f'={len(words) + 2}I', len(words), op, *words))
            wire.flush()
            header = wire.read(8)
            if len(header) != 8:
                raise RuntimeError(f'gpud closed during vtest opcode {op}')
            count, reply = struct.unpack('=II', header)
            if reply != op or count > 16385:
                raise RuntimeError(f'bad vtest header for opcode {op}: {reply}, {count}')
            return struct.unpack(f'={count}I', wire.read(4 * count))

        if request(11, 4) != (4,):          # PROTOCOL_VERSION
            raise RuntimeError('gpud does not negotiate protocol 4')
        for capset in (1, 2):               # GET_CAPSET: initialise and cache the EGL capabilities
            reply = request(16, capset, 0)
            if not reply or reply[0] != 1:
                raise RuntimeError(f'gpud refused VirGL capset {capset}')
            print(f'preflight: VirGL capset {capset} = {(len(reply) - 1) * 4} bytes')
