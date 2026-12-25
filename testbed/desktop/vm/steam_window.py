"""Runs in the guest: how long Steam's update window needs to go, three times, in ms.

After an update Steam tells the process of its update window to end, waits 250 ms for it and starts itself again under the same process number. If somebody
still has ~/.steam/steam.pipe open for reading then, it says "Steam is already running" and quits, and the window's process has it open until it ends: Steam
doesn't start. This opens the same window with Steam's own program, in a home of its own, and ends it as Steam does."""
import json
import os
import socket
import struct
import subprocess
import tempfile
import time

STEAM = os.path.expanduser('~/.local/share/Steam')
CREATE, SHOW, END, STATUS = 1, 3, 4, 5


def closes():
    with tempfile.TemporaryDirectory() as home:
        os.mkdir(f'{home}/.steam')
        pipe = f'{home}/.steam/steam.pipe'
        os.mkfifo(pipe)
        ours, its = socket.socketpair()
        window = subprocess.Popen([f'{STEAM}/steamrt64/steam', '-child-update-ui', '-child-update-ui-socket', str(its.fileno()), '-srt-logger-opened'],
                                  pass_fds=[its.fileno()], cwd=STEAM, env={**os.environ, 'HOME': home}, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL)
        its.close()

        def tell(what, text=b''):
            ours.sendall(struct.pack('<II', 4 + len(text), what) + text)
        try:
            for message in ((CREATE,), (STATUS, b'Installing update...\0'), (SHOW,)):
                tell(*message)
            time.sleep(3)
            os.close(os.open(pipe, os.O_WRONLY | os.O_NONBLOCK))        # fails unless the window has it open, as Steam's look does
            tell(STATUS, b'Update complete, launching Steam...\0')
            tell(END)
            ours.close()
            start = time.monotonic()
            window.wait(30)
            return round((time.monotonic() - start) * 1000)
        finally:
            window.kill()
            window.wait()


print(json.dumps([closes() for _ in range(3)]))
