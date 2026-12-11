#!/usr/bin/env python3
"""Host regression: a live collector publishes both logs before shutdown."""
from email.message import Message
import importlib.util
import pathlib
import signal
import sys
import tempfile
import threading
import time

SCRIPT = pathlib.Path(__file__).with_name("sottr-native-log.py")
spec = importlib.util.spec_from_file_location("sottr_native_log", SCRIPT)
collector = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collector)


def test_write_through():
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory)
        cookie = root / "cookie"
        cookie.write_text("inneros=test\n")
        observed = []
        release = threading.Event()

        def fake_pull(capture, _manager, _cookie, _start):
            yield None
            yield {"seq": 1, "ms": 1, "source": "compositor", "level": "info",
                   "text": "pf core win w=1 t0=1 t1=2 recs=0 dropped=0"}
            yield {"seq": 2, "ms": 2, "source": "guest-console", "level": "error",
                   "text": "gpu ctx create"}
            release.wait(2)
            capture.stop()

        def inspect_live_files():
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline:
                try:
                    manager = (root / "manager-ws.log").read_text()
                    pf = (root / "pf.log").read_text()
                except FileNotFoundError:
                    manager = pf = ""
                if "gpu ctx create" in manager and "pf core win" in pf:
                    observed.append(True)
                    break
                time.sleep(.005)
            release.set()

        original_pull, original_argv = collector.Capture.pull, sys.argv
        original_term, original_int = signal.getsignal(signal.SIGTERM), signal.getsignal(signal.SIGINT)
        collector.Capture.pull = fake_pull
        watcher = threading.Thread(target=inspect_live_files)
        try:
            watcher.start()
            sys.argv = [str(SCRIPT), "http://localhost:9640", str(cookie), str(root)]
            collector.main()
            watcher.join()
            assert observed, "collector buffered its final events until stream shutdown"
        finally:
            release.set()
            watcher.join()
            collector.Capture.pull = original_pull
            sys.argv = original_argv
            signal.signal(signal.SIGTERM, original_term)
            signal.signal(signal.SIGINT, original_int)



def test_authentication_refresh():
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory)
        cookie = root / "cookie"
        login = root / "login.json"
        cookie.write_text("inneros=expired\n")
        login.write_text('{"token":"example"}')
        attempts = []

        def fake_pull(capture, _manager, session, _start):
            attempts.append(session)
            if session == "expired":
                raise collector.AuthExpired("expired")
            yield None
            capture.stop()

        def fake_login(request, timeout):
            assert timeout == 6 and request.data == login.read_bytes()
            headers = Message()
            headers.add_header("Set-Cookie", "inneros=renewed; Path=/")
            return type("Response", (), {"__enter__": lambda self: self,
                                          "__exit__": lambda self, *args: None,
                                          "headers": headers})()

        original_pull, original_urlopen, original_argv = collector.Capture.pull, collector.urlopen, sys.argv
        original_term, original_int = signal.getsignal(signal.SIGTERM), signal.getsignal(signal.SIGINT)
        try:
            collector.Capture.pull = fake_pull
            collector.urlopen = fake_login
            sys.argv = [str(SCRIPT), "http://localhost:9640", str(cookie), str(root), str(login)]
            collector.main()
            assert attempts == ["expired", "renewed"]
            assert cookie.read_text() == "inneros=renewed\n"
        finally:
            collector.Capture.pull = original_pull
            collector.urlopen = original_urlopen
            sys.argv = original_argv
            signal.signal(signal.SIGTERM, original_term)
            signal.signal(signal.SIGINT, original_int)
if __name__ == "__main__":
    test_write_through()
    test_authentication_refresh()
    print("sottr-native-log write-through and re-authentication: PASS")
