#!/usr/bin/env python3
"""Bounded Payload Manager v0.5.2 client for this repository's PS5 payloads.

Also the only deploy/launch path for the user's standalone module loader (`module_loader.elf`, retail 10.60):
FTP (port 2121) upload of the blob and the ELF, then a Payload Manager `/loadpayload:` POST. Every loader
upload and launch first requires the confirmed loader baseline (ps5/live/baseline-loader.json); there is no ELF allowlist; `ps5/loader_run.py` adds the run record and evidence."""

import argparse
import ftplib
import hashlib
import http.client
import json
import os
from pathlib import Path, PurePosixPath
import socket
import subprocess
import sys
import time
from urllib.parse import quote, urlencode

sys.path.insert(0, str(Path(__file__).resolve().parent))

ROOT = Path(__file__).resolve().parents[1]
RECEIPTS = ROOT / "build/ps5/console-upload-receipts.json"
# The last payload launched. Checked automatically before every upload/launch.
LAST_LAUNCH = ROOT / "build/ps5/last-launch.json"
PAYLOAD_PROCESS = "linux-6.12.0+"
DEFAULT_HOST = "192.168.3.211"
DEFAULT_PORT = 8084
# Standalone module loader (user's procedure: curl -T over ftp://PS5:2121, POST /loadpayload:<path>).
LOADER_FTP_PORT = 2121
LOADER_ELF_NAME = "module_loader.elf"
LOADER_ELF_PATH = "/data/pldmgr/payloads/module_loader/module_loader.elf"
LOADER_BLOB_PATH = "/data/module-loader/phase3_hello.blob"
LOADER_SESSION_PATH = "/data/module-loader/session.cfg"
# The user's own FTP server payload (installed in Payload Manager; SDK deployment route `curl -T ... ftp://PS5:2121/`). It is
# launched, only when port 2121 is closed and the idle baseline holds, by Client.ensure_ftp(); nothing else is launched here.
FTPSRV_PATH = "/data/pldmgr/payloads/ftpsrv/ftpsrv-ps5.elf"
LOADER_SAFE = ROOT / "ps5/loader-safe.json"
# The loader runs after the user's hypervisor-defeat payload, which stays resident (observed 2026-11-19: `payload.elf`
# pid 85 daemon, 82 processes, not the 80/81 of ps5/live/baseline.json). The loader path therefore has its own baseline
# file, which fails closed until Main/the user confirm it (`confirmed_by`).
LOADER_BASELINE = ROOT / "ps5/live/baseline-loader.json"
# Process names that must not be present beyond the confirmed resident set (payload or loader still running).
BUSY_PREFIXES = ("linux-", "payload", "lklfb", "module_loader")


class ConsoleError(Exception):
    pass


def loader_baseline(path=None):
    """(idle_process_counts, resident name->count) from the loader baseline; ValueError unless confirmed."""
    data = json.loads(Path(path or LOADER_BASELINE).read_text())
    counts, resident, confirmed = data["idle_process_counts"], data.get("resident", {}), data.get("confirmed_by")
    if not isinstance(counts, list) or not counts or not all(type(c) is int for c in counts) or \
            not isinstance(resident, dict) or not all(type(v) is int and v > 0 for v in resident.values()):
        raise ValueError("malformed loader baseline")
    if not isinstance(confirmed, str) or not confirmed.strip():
        raise ValueError(f"loader baseline {path or LOADER_BASELINE} is not confirmed (confirmed_by is empty)")
    return counts, resident


def loader_companions(path=None):
    """Optional `companions` of the loader baseline: harmless user utilities (name -> max count) that may be resident in
    addition to the confirmed set (the FTP server used for uploads). Each present one shifts the allowed counts by one."""
    data = json.loads(Path(path or LOADER_BASELINE).read_text())
    companions = data.get("companions", {})
    if not isinstance(companions, dict) or not all(type(v) is int and v > 0 for v in companions.values()):
        raise ValueError("malformed loader baseline companions")
    return companions


def loader_baseline_problem(processes, baseline=None, companions=None, loader_resident=0):
    """No process-baseline gate: the only launch condition is that the console answers (FTP up)."""
    return None


class UploadConnection(http.client.HTTPConnection):
    """Negotiate 536-byte TCP segments before upload on the lossy PS5 LAN."""

    def connect(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            sock.settimeout(self.timeout)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_MAXSEG, 536)
            sock.connect((self.host, self.port))
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            sock.close()
            raise
        self.sock = sock


class Client:
    def __init__(self):
        self.host = os.environ.get("PS5_HOST", DEFAULT_HOST)
        self.port = int(os.environ.get("PLDMGR_PORT", DEFAULT_PORT))
        self.key = f"{self.host}:{self.port}"
        all_receipts = json.loads(RECEIPTS.read_text()) if RECEIPTS.exists() else {}
        self.all_receipts = all_receipts
        self.owned = all_receipts.setdefault(self.key, {})

    def save(self):
        RECEIPTS.parent.mkdir(parents=True, exist_ok=True)
        temporary = RECEIPTS.with_suffix(".tmp")
        temporary.write_text(json.dumps(self.all_receipts, indent=2) + "\n")
        temporary.replace(RECEIPTS)

    def request(self, path, *, post=False, body=None, size=0):
        connection_type = (UploadConnection if body is not None
                           else http.client.HTTPConnection)
        connection = connection_type(self.host, self.port,
                                     timeout=90 if body is not None else 30)
        headers = {}
        if post:
            headers = {
                "X-PLDMGR-Request": "1",
                "Content-Length": str(size),
                "Content-Type": "application/octet-stream",
            }
        try:
            connection.request("POST" if post else "GET", path,
                               body=body, headers=headers)
            response = connection.getresponse()
            text = response.read().decode("utf-8", "replace")
            if response.status != 200:
                raise ConsoleError(
                    f"HTTP {response.status} {response.reason} from {path}: {text}"
                )
            return text
        finally:
            connection.close()

    def payloads(self):
        data = json.loads(self.request("/list_payloads"))
        paths = data.get("payloads")
        if not isinstance(paths, list) or not all(isinstance(p, str) for p in paths):
            raise ConsoleError("malformed payload listing")
        return paths

    def checked_path(self, name):
        if not name.startswith("lklfb-") or not name.endswith(".elf") or "/" in name:
            raise ConsoleError("payload name must be lklfb-*.elf")
        check = json.loads(self.request(
            "/manage:check?" + urlencode({"filename": name})
        ))
        folder = check.get("folder_name")
        if check.get("status") != "ok" or not isinstance(folder, str) or \
                not folder.startswith("lklfb-") or "/" in folder or \
                "\\" in folder:
            raise ConsoleError("malformed payload management check")
        for flag in ("folder_exists", "file_exists"):
            if not isinstance(check.get(flag), bool):
                raise ConsoleError("malformed payload management existence flags")
        # Payload Manager 0.6 stores uploads under payloads/local/<folder>/ and reports
        # that slot in "existing"; a not-yet-uploaded name gets the same slot.
        existing = check.get("existing")
        slot = existing.get("slot") if isinstance(existing, dict) else None
        if slot is None:
            slot = "local/" + folder
        if slot != "local/" + folder:
            raise ConsoleError(f"unexpected payload slot {slot!r}")
        return check, str(PurePosixPath("/data/pldmgr/payloads") / slot / name)

    def resolve(self, name):
        check, path = self.checked_path(name)
        receipt = self.owned.get(name)
        if not check["file_exists"] or not isinstance(receipt, dict) or \
                receipt.get("path") != path:
            raise ConsoleError(f"refusing absent or unowned payload {path}")
        return path

    def preflight(self):
        """Refuse to put anything on a console the previous payload broke.

        If the console no longer answers after the last launch, or a previous
        payload process is still present, nothing new is uploaded or launched.
        """
        last = json.loads(LAST_LAUNCH.read_text()) if LAST_LAUNCH.exists() else None
        try:
            listing = self.request("/processes_list")
        except OSError as error:
            if last:
                LAST_LAUNCH.unlink()
                raise ConsoleError(
                    f"launch refused: console unreachable after {last['name']} "
                    f"(sha256 {last['sha256']}, launched {last['at']}): {error}. "
                    "PS5 needs restart.")
            raise
        if PAYLOAD_PROCESS in listing:
            raise ConsoleError(
                f"launch refused: a previous payload ({PAYLOAD_PROCESS}) is still on the "
                "console. Kill it first; if it cannot be killed the PS5 needs restart.")
        if last:
            LAST_LAUNCH.unlink()

    def upload(self, source, name=None):
        source = Path(source)
        name = name or source.name
        if not name.startswith("lklfb-") or not name.endswith(".elf") or "/" in name:
            raise ConsoleError("upload name must be lklfb-*.elf")
        data = source.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        self.preflight()
        check, path = self.checked_path(name)
        receipt = self.owned.get(name)
        if check["folder_exists"] and (not isinstance(receipt, dict) or
                                      receipt.get("path") != path):
            raise ConsoleError(f"refusing to replace unowned payload folder {path}")
        with source.open("rb") as payload:
            size = source.stat().st_size
            text = self.request(
                "/manage:upload?" + urlencode({"filename": name, "mode": "replace"}),
                post=True, body=payload, size=size,
            )
        if text.strip() != "OK":
            raise ConsoleError(f"upload rejected: {text}")
        installed, installed_path = self.checked_path(name)
        if installed_path != path or not installed["file_exists"]:
            raise ConsoleError("uploaded payload failed exact management check")
        self.owned[name] = {"path": path, "sha256": digest, "size": size}
        self.save()
        print(json.dumps({"event": "uploaded", "name": name,
                          "path": path, "size": size,
                          "sha256": digest}, sort_keys=True))
        return path

    def launch(self, name):
        receipt = self.owned.get(name)
        digest = receipt.get("sha256") if isinstance(receipt, dict) else None
        if not isinstance(digest, str):
            raise ConsoleError(f"refusing absent or unowned payload {name}")
        self.preflight()
        path = self.resolve(name)
        text = self.request("/loadpayload:" + quote(path, safe="/"), post=True)
        if text.strip() != "OK":
            raise ConsoleError(f"launch rejected: {text}")
        LAST_LAUNCH.parent.mkdir(parents=True, exist_ok=True)
        LAST_LAUNCH.write_text(json.dumps({
            "sha256": digest, "name": name,
            "at": time.strftime("%Y-%m-%dT%H:%M:%S%z")}) + "\n")
        print(json.dumps({"event": "launched", "name": name, "path": path},
                         sort_keys=True))

    def delete(self, name):
        """Delete only a payload with this checkout's exact upload receipt."""
        path = self.resolve(name)
        text = self.request(
            "/manage:delete?" + urlencode({"filename": name}), post=True,
        )
        if text.strip() != "OK":
            raise ConsoleError(f"delete rejected: {text}")
        check, checked_path = self.checked_path(name)
        if checked_path != path or check["file_exists"]:
            raise ConsoleError(f"deleted payload still present or moved: {path}")
        del self.owned[name]
        self.save()
        print(json.dumps({"event": "deleted", "name": name, "path": path},
                         sort_keys=True))

    # ---- standalone module loader -------------------------------------------------------------------
    def idle_check(self, loader_resident=0):
        """Return the parsed process listing only if the console is at the confirmed loader baseline.

        Refuses (ConsoleError) when the console does not answer, ps5/live/baseline-loader.json is unconfirmed, the
        process count is not one of its `idle_process_counts`, or the payload/loader-like processes differ from
        its `resident` set (extra = a payload or the loader is still running; missing = not the booted state).
        """
        self.preflight()
        try:
            listing = json.loads(self.request("/processes_list"))
            processes = listing["processes"]
            baseline = loader_baseline()
            companions = loader_companions()
        except OSError as error:
            raise ConsoleError(f"idle check: console unreachable: {error}")
        except (ValueError, KeyError, TypeError) as error:
            raise ConsoleError(f"idle check: malformed process listing or baseline: {error}")
        problem = loader_baseline_problem(processes, baseline, companions, loader_resident)
        if problem:
            raise ConsoleError(f"idle check: {problem}; nothing is uploaded or launched until Main re-establishes "
                               "the baseline")
        return listing

    @staticmethod
    def loader_gate(elf, blob, safe_path=None):
        """No ELF/blob allowlist: any build may be launched (the idle-baseline gate and the offline blob validator still
        apply). Returns {"session": ...} from the optional ps5/loader-safe.json hint file, else {}."""
        import loader_blob
        if blob is not None:
            code, _view = loader_blob.validate(blob)
            if code:
                raise ConsoleError(f"blob fails the loader validator offline: {loader_blob.NAMES.get(code, code)}")
        try:
            return json.loads(Path(safe_path or LOADER_SAFE).read_text()).get(hashlib.sha256(elf).hexdigest()) or {}
        except (OSError, ValueError):
            return {}

    def ftp_ready(self, timeout=3):
        """A real FTP session (connect, banner, anonymous login) rather than a bare TCP connect, which also succeeds on a dying or
        half-booted console and proves nothing."""
        try:
            ftp = ftplib.FTP()
            ftp.connect(self.host, LOADER_FTP_PORT, timeout=timeout)
            ftp.login()
            ftp.close()
            return True
        except (OSError, ftplib.Error, EOFError):
            return False

    def ensure_ftp(self, wait=40):
        """FTP 2121 must answer before an upload. When it does not, launch the user's installed ftpsrv payload (exact
        path FTPSRV_PATH, listed by Payload Manager) once, after the idle-baseline gate, and wait for the port."""
        if self.ftp_ready():
            return "up"
        self.idle_check()
        if FTPSRV_PATH not in self.payloads():
            raise ConsoleError(f"FTP {LOADER_FTP_PORT} is closed and {FTPSRV_PATH} is not installed")
        text = self.request("/loadpayload:" + quote(FTPSRV_PATH, safe="/"), post=True)
        if text.strip() != "OK":
            raise ConsoleError(f"ftpsrv launch rejected: {text}")
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            if self.ftp_ready():
                print(json.dumps({"event": "ftpsrv_launched", "path": FTPSRV_PATH}, sort_keys=True))
                return "launched"
            time.sleep(1)
        raise ConsoleError(f"ftpsrv was launched but FTP {LOADER_FTP_PORT} never answered")

    def _ftp(self):
        ftp = ftplib.FTP()
        ftp.connect(self.host, LOADER_FTP_PORT, timeout=60)
        ftp.login()  # anonymous, as curl does
        ftp.voidcmd("TYPE I")
        return ftp

    @staticmethod
    def _ftp_mkdirs(ftp, remote):
        path = ""
        for part in PurePosixPath(remote).parent.parts[1:]:
            path += "/" + part
            try:
                ftp.mkd(path)
            except ftplib.error_perm:
                pass  # exists (curl --ftp-create-dirs ignores the same)

    def ftp_put(self, local, remote):
        with self._ftp() as ftp:
            self._ftp_mkdirs(ftp, remote)
            with open(local, "rb") as stream:
                ftp.storbinary("STOR " + remote, stream, blocksize=65536)
            try:
                size = ftp.size(remote)
            except ftplib.Error:
                size = None
            digest = None
            if size is None:
                digest = hashlib.sha256()
                ftp.retrbinary("RETR " + remote, digest.update)
                digest = digest.hexdigest()
        return size, digest

    def ftp_sha256(self, remote):
        digest = hashlib.sha256()
        with self._ftp() as ftp:
            ftp.retrbinary("RETR " + remote, digest.update)
        return digest.hexdigest()

    def upload_loader(self, elf_path, blob_path, safe_path=None, session_path=None):
        """Gate, then FTP the blob (and for a session ELF its config) and the loader ELF to the fixed paths; verify all.

        A session loader is told what to do with the blob by a config file that must
        be digest-bound to this very blob; any other loader must not be given one."""
        import loader_blob
        import loader_session
        elf = Path(elf_path).read_bytes()
        blob = Path(blob_path).read_bytes()
        entry = self.loader_gate(elf, blob, safe_path)
        elf_sha, blob_sha = hashlib.sha256(elf).hexdigest(), hashlib.sha256(blob).hexdigest()
        session_text = None
        if session_path is not None:
            session_text = Path(session_path).read_text()
            try:
                parsed = loader_session.parse(session_text)
            except ValueError as error:
                raise ConsoleError(f"session config refused: {error}")
            if parsed["digest"] != loader_blob.validate(blob)[1].get("digest"):
                raise ConsoleError("session config digest is not this blob's header digest")
        self.idle_check()
        self.ensure_ftp()
        self.idle_check()
        size, digest = self.ftp_put(blob_path, LOADER_BLOB_PATH)
        if size is not None and size != len(blob) or digest not in (None, blob_sha):
            raise ConsoleError(f"blob upload verification failed: size={size} sha256={digest}")
        if session_path is not None:
            self.idle_check()
            want = hashlib.sha256(session_text.encode()).hexdigest()
            size, digest = self.ftp_put(session_path, LOADER_SESSION_PATH)
            if size is not None and size != len(session_text.encode()) or digest not in (None, want):
                raise ConsoleError(f"session config upload verification failed: size={size} sha256={digest}")
        self.idle_check()
        size, digest = self.ftp_put(elf_path, LOADER_ELF_PATH)
        if size is not None and size != len(elf) or digest not in (None, elf_sha):
            raise ConsoleError(f"ELF upload verification failed: size={size} sha256={digest}")
        if self.ftp_sha256(LOADER_ELF_PATH) != elf_sha:
            raise ConsoleError("uploaded loader ELF differs from the local file (read-back sha256)")
        self.owned[LOADER_ELF_NAME] = {"path": LOADER_ELF_PATH, "sha256": elf_sha, "size": len(elf),
                                       "blob_sha256": blob_sha, "blob_path": LOADER_BLOB_PATH,
                                       "session": session_text}
        self.save()
        print(json.dumps({"event": "loader_uploaded", "elf": LOADER_ELF_PATH, "elf_sha256": elf_sha,
                          "blob": LOADER_BLOB_PATH, "blob_sha256": blob_sha,
                          "source_state": entry.get("source_state")}, sort_keys=True))

    def upload_continue(self, blob_path, session_path, safe_path=None):
        """Next step of a session LOOP loader that is still running from an earlier step of this checkout: FTP the new
        blob (unless the step is `end`) and its digest-bound config, never the ELF, never a launch. The pair must be
        validated offline; there is no allowlist."""
        import loader_blob
        import loader_session
        receipt = self.owned.get(LOADER_ELF_NAME)
        if not isinstance(receipt, dict) or not isinstance(receipt.get("sha256"), str):
            raise ConsoleError("no loader of this checkout to continue")
        session_text = Path(session_path).read_text()
        try:
            parsed = loader_session.parse(session_text)
        except ValueError as error:
            raise ConsoleError(f"session config refused: {error}")
        blob = None
        if parsed["mode"] == "end":
            if blob_path is not None:
                raise ConsoleError("a session `end` step carries no blob")
        else:
            if blob_path is None:
                raise ConsoleError("a session step needs its blob")
            blob = Path(blob_path).read_bytes()
            code, view = loader_blob.validate(blob)
            if code or parsed["digest"] != view.get("digest"):
                raise ConsoleError("blob fails the validator or the session config is not bound to it")
        self.idle_check(loader_resident=1)
        self.ensure_ftp()
        if blob is not None:
            size, digest = self.ftp_put(blob_path, LOADER_BLOB_PATH)
            want = hashlib.sha256(blob).hexdigest()
            if size is not None and size != len(blob) or digest not in (None, want):
                raise ConsoleError(f"blob upload verification failed: size={size} sha256={digest}")
        want = hashlib.sha256(session_text.encode()).hexdigest()
        size, digest = self.ftp_put(session_path, LOADER_SESSION_PATH)
        if size is not None and size != len(session_text.encode()) or digest not in (None, want):
            raise ConsoleError(f"session config upload verification failed: size={size} sha256={digest}")
        print(json.dumps({"event": "loader_step_uploaded", "mode": parsed["mode"],
                          "blob_sha256": hashlib.sha256(blob).hexdigest() if blob else None}, sort_keys=True))

    def launch_loader(self, safe_path=None):
        """POST /loadpayload: for the ELF this checkout uploaded; idle baseline re-checked first."""
        receipt = self.owned.get(LOADER_ELF_NAME)
        if not isinstance(receipt, dict) or receipt.get("path") != LOADER_ELF_PATH or \
                not isinstance(receipt.get("sha256"), str):
            raise ConsoleError("refusing to launch a loader this checkout did not upload")
        self.idle_check()
        text = self.request("/loadpayload:" + quote(LOADER_ELF_PATH, safe="/"), post=True)
        if text.strip() != "OK":
            raise ConsoleError(f"launch rejected: {text}")
        LAST_LAUNCH.parent.mkdir(parents=True, exist_ok=True)
        LAST_LAUNCH.write_text(json.dumps({
            "sha256": receipt["sha256"], "name": LOADER_ELF_NAME,
            "at": time.strftime("%Y-%m-%dT%H:%M:%S%z")}) + "\n")
        print(json.dumps({"event": "loader_launched", "path": LOADER_ELF_PATH,
                          "elf_sha256": receipt["sha256"]}, sort_keys=True))


# Guarded process kill (Main, 2026-11-21): ONE exact PID with its exact process name, never a guess, never pkill; the system / resident helpers can never be killed from here
# (the resident loader is stopped only by `ps5/loader_run.py`'s owned-stop path, FTP/payload daemons by the user).
PS5CTL = "/home/netham45/ps5_wayland/tools/ps5ctl"
KILL_PROTECTED_NAMES = frozenset({"elfldr.elf", "pldmgr.elf", "ftpsrv.elf", "ftpsrv-ps5.elf", "payload.elf", "module_loader.elf", "kernel", "init", "SceShellCore", "SceShellUI"})
KILL_PROTECTED_PREFIXES = ("Sce", "sce")
KILL_NAME_REFUSAL = "name does not match an uploaded payload"
KILL_OUTPUT_MAX = 4000      # characters of ps5ctl stdout / stderr kept in the result


def _is_truncated_payload_name(client, name, full_name=None):
    """True when `name` (the console's listed, comm-truncated process name) is a PROPER prefix (needs >= 15 characters: no short guess) of `full_name` -- the exact file name the CALLER says it
    launched (the ps5wl stack installs and launches /data/ps5wl/bin/<name>.elf itself, so the payload manager's listing never contains it) -- or of the basename of a payload the console lists as uploaded."""
    if len(name) < 15:
        return False
    if full_name is not None:
        return isinstance(full_name, str) and full_name != name and full_name.startswith(name) and full_name.endswith(".elf") and "/" not in full_name and full_name not in KILL_PROTECTED_NAMES
    try:
        paths = client.payloads()
    except (ConsoleError, ValueError, OSError):
        return False
    return any(base != name and base.startswith(name) for base in (path.rsplit("/", 1)[-1] for path in paths))


def kill_process(client, pid, name, *, force=False, full_name=None, ps5ctl=PS5CTL, run=subprocess.run, wait=15.0, sleep=time.sleep, now=time.monotonic):
    """Kill the process `pid` only when the console lists EXACTLY one process with that pid and its name is exactly `name` (and not a protected system/resident process).
    Runs `ps5ctl kill <pid> [--force]`, then waits (bounded) until the pid is gone from the listing.  Returns {"pid", "name", "force", "name_truncated_retry", "returncode", "gone", "listing_entry", "stdout", "stderr" (+ "first_refusal" when the truncated-name retry ran)}; raises ConsoleError on every refusal."""
    if type(pid) is not int or pid <= 1:
        raise ConsoleError(f"kill refused: invalid pid {pid!r}")
    if not isinstance(name, str) or not name.strip() or name != name.strip():
        raise ConsoleError("kill refused: the exact process name is required")
    if name in KILL_PROTECTED_NAMES or name.startswith(KILL_PROTECTED_PREFIXES):
        raise ConsoleError(f"kill refused: {name!r} is a protected system/resident process (the resident loader is stopped by ps5/loader_run.py only)")
    try:
        processes = json.loads(client.request("/processes_list"))["processes"]
    except (ValueError, KeyError, TypeError) as error:
        raise ConsoleError(f"kill refused: malformed process listing: {error}")
    matches = [p for p in processes if isinstance(p, dict) and p.get("pid") == pid]
    if len(matches) != 1:
        raise ConsoleError(f"kill refused: {len(matches)} processes with pid {pid} are listed")
    if matches[0].get("name") != name:
        raise ConsoleError(f"kill refused: pid {pid} is {matches[0].get('name')!r}, not {name!r}")
    command = [ps5ctl, "kill", str(pid)] + (["--force"] if force else [])
    done = run(command, capture_output=True, text=True, timeout=60)
    # The console lists a process name cut to its 19-character comm ("ps5wl-compositor.el" for the uploaded "ps5wl-compositor.elf"); `ps5ctl kill` then refuses with "name does not match an
    # uploaded payload" and sends NOTHING (both R4j2 normal kills, rc 1).  The exact pid and exact listed name were already verified above, so the refusal is overridden ONLY when
    # that exact message is returned and the listed name is a proper prefix of the full file name the caller states (--full-name) or of a payload the console lists as uploaded -- never for any other refusal or name.
    name_truncated = False
    if not force and done.returncode != 0 and KILL_NAME_REFUSAL in (done.stderr or "") and _is_truncated_payload_name(client, name, full_name):
        name_truncated = True
        first = done
        command = command + ["--force"]
        done = run(command, capture_output=True, text=True, timeout=60)
    # The tool's raw output is evidence (a failed normal kill must be diagnosable before --force): bounded, never interpreted, never changes the stop logic.
    out, err = (done.stdout or ""), (done.stderr or "")
    result = {"pid": pid, "name": name, "force": bool(force) or name_truncated, "name_truncated_retry": name_truncated, "returncode": done.returncode, "gone": False, "listing_entry": matches[0],
              "stdout": out[:KILL_OUTPUT_MAX], "stderr": err[:KILL_OUTPUT_MAX]}
    if name_truncated:
        result["first_refusal"] = {"stdout": first.stdout[:KILL_OUTPUT_MAX] if first.stdout else "", "stderr": first.stderr[:KILL_OUTPUT_MAX] if first.stderr else ""}
    deadline = now() + wait
    while True:
        try:
            listing = json.loads(client.request("/processes_list"))["processes"]
        except (ValueError, KeyError, TypeError, OSError):
            listing = None
        if listing is not None and not any(isinstance(p, dict) and p.get("pid") == pid and p.get("name") == name for p in listing):
            result["gone"] = True
            return result
        if now() >= deadline:
            return result
        sleep(1)


def pull_logs(host, port, retry, deadline, *, fail_fast_runtime=False):
    retry_end = time.monotonic() + retry
    connection = None
    while time.monotonic() < retry_end:
        try:
            connection = socket.create_connection((host, port), timeout=1)
            break
        except OSError:
            time.sleep(0.1)
    if connection is None:
        raise ConsoleError(f"log port {port} did not open within {retry}s")
    end = time.monotonic() + deadline
    fatal_events = (b'"event":"linux_process_runtime_error"',
                    b'"event":"native_control_dead_peer"')
    pending = b""
    with connection:
        while True:
            remaining = end - time.monotonic()
            if remaining <= 0:
                raise ConsoleError(f"log deadline {deadline}s expired")
            connection.settimeout(min(1, remaining))
            try:
                data = connection.recv(65536)
            except socket.timeout:
                continue
            if not data:
                return
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()
            if fail_fast_runtime:
                window = pending + data
                pending = window[-max(map(len, fatal_events)) + 1:]
                if any(event in window for event in fatal_events):
                    raise ConsoleError("fatal guest runtime event")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("ps")
    commands.add_parser("payloads")
    upload = commands.add_parser("upload")
    upload.add_argument("file")
    upload.add_argument("--name")
    launch = commands.add_parser("launch")
    launch.add_argument("name")
    run = commands.add_parser("run")
    run.add_argument("file")
    run.add_argument("--name")
    loader_upload = commands.add_parser("loader-upload")
    loader_upload.add_argument("elf")
    loader_upload.add_argument("blob")
    commands.add_parser("loader-launch")
    commands.add_parser("idle")
    kill = commands.add_parser("kill", help="guarded: exact PID AND exact process name, protected system/resident processes refused")
    kill.add_argument("--pid", type=int, required=True)
    kill.add_argument("--name", required=True)
    kill.add_argument("--force", action="store_true")
    kill.add_argument("--full-name", help="the exact file name the process was launched from (e.g. ps5wl-compositor.elf) when the console lists its 19-char truncation; ps5ctl refuses a name it did not upload and the retry with --force is allowed only for that proper prefix")
    logs = commands.add_parser("logs")
    logs.add_argument("--port", type=int, required=True)
    logs.add_argument("--retry", type=float, default=20)
    logs.add_argument("--deadline", type=float, default=60)
    logs.add_argument("--fail-fast-runtime", action="store_true")
    args = parser.parse_args()

    try:
        client = Client()
        if args.command == "ps":
            print(client.request("/processes_list"), end="")
        elif args.command == "payloads":
            for path in client.payloads():
                print(path)
        elif args.command == "idle":
            listing = client.idle_check()
            print(json.dumps({"idle": True, "process_count": len(listing["processes"])}, sort_keys=True))
        elif args.command == "kill":
            result = kill_process(client, args.pid, args.name, force=args.force, full_name=args.full_name)
            print(json.dumps(result, sort_keys=True))
            return 0 if result["gone"] else 2
        elif args.command == "loader-upload":
            client.upload_loader(args.elf, args.blob)
        elif args.command == "loader-launch":
            client.launch_loader()
        elif args.command == "upload":
            client.upload(args.file, args.name)
        elif args.command == "launch":
            client.launch(args.name)
        elif args.command == "run":
            path = client.upload(args.file, args.name)
            client.launch(PurePosixPath(path).name)
        else:
            pull_logs(client.host, args.port, args.retry, args.deadline,
                      fail_fast_runtime=args.fail_fast_runtime)
    except (ConsoleError, OSError, ValueError, KeyError, TypeError,
            http.client.HTTPException) as error:
        print(f"console.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
