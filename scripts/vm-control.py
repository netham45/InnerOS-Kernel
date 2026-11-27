#!/usr/bin/env python3
"""Control only the project's QEMU instance through its private QMP socket."""
import argparse
import json
from pathlib import Path
import socket
import time

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument('action', choices=['screenshot', 'type', 'reset', 'powerdown', 'quit'])
parser.add_argument('text', nargs='?', default='')
args = parser.parse_args()
sock = socket.socket(socket.AF_UNIX)
sock.settimeout(30)
sock.connect(str(ROOT / 'artifacts/qmp.sock'))
stream = sock.makefile('rwb', buffering=0)

def receive():
    while True:
        value = json.loads(stream.readline())
        if 'return' in value or 'error' in value or 'QMP' in value:
            return value

def execute(name, arguments=None):
    stream.write((json.dumps({'execute': name, 'arguments': arguments or {}}) + '\n').encode())
    value = receive()
    if 'error' in value:
        raise RuntimeError(value)
    return value

receive()
execute('qmp_capabilities')
if args.action == 'screenshot':
    print(execute('screendump', {'filename': str(ROOT / 'artifacts/screen.ppm')}))
elif args.action == 'type':
    punctuation = {' ': 'spc', '\n': 'ret', '\r': 'ret', '\x1b': 'esc', '-': 'minus', '_': 'shift-minus',
                   '=': 'equal', '+': 'shift-equal', '/': 'slash', '.': 'dot', ':': 'shift-semicolon',
                   ';': 'semicolon', "'": 'apostrophe', '"': 'shift-apostrophe', '|': 'shift-backslash',
                   '>': 'shift-dot', '<': 'shift-comma', ',': 'comma', '(': 'shift-9', ')': 'shift-0',
                   '$': 'shift-4', '!': 'shift-1', '#': 'shift-3', '&': 'shift-7', '?': 'shift-slash',
                   '\\': 'backslash', '[': 'bracket_left', ']': 'bracket_right'}
    for char in args.text:
        if char in punctuation:
            key = punctuation[char]
        elif char.isascii() and char.isalnum():
            key = ('shift-' if char.isupper() else '') + char.lower()
        else:
            raise ValueError(f'unsupported keyboard character: {char!r}')
        execute('human-monitor-command', {'command-line': 'sendkey ' + key + ' 20'})
        time.sleep(0.03)
else:
    print(execute({'reset': 'system_reset', 'powerdown': 'system_powerdown', 'quit': 'quit'}[args.action]))
stream.close()
sock.close()
