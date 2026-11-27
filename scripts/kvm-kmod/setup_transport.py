"""Bounded retries for setup SSH connection failures, never guest command failures."""
import base64
import datetime
from pathlib import Path
import re
import subprocess
import time

SETUP_TRANSPORT_ATTEMPTS = 3
_BANNER_TIMEOUT = re.compile(
    r"^(?:Connection timed out during banner exchange|"
    r"(?:banner exchange: )?Connection to [^\r\n]+ port \d+(?:: Connection)? timed out|"
    r"kex_exchange_identification: (?:read: )?(?:Connection|Operation) timed out)\r?$",
    re.IGNORECASE | re.MULTILINE,
)
_CONNECT_TIMEOUT = re.compile(
    r"^ssh: connect to host [^\r\n]+ port \d+: (?:Connection|Operation) timed out\r?$",
    re.IGNORECASE | re.MULTILINE,
)


def setup_timeout_reason(command, result):
    """Recognize only OpenSSH's connect/banner diagnostics and transport statuses."""
    program = Path(command[0]).name
    statuses = (255,) if program == "ssh" else (12, 255) if program == "rsync" else ()
    if result.returncode not in statuses:
        return None
    stderr = result.stderr or ""
    if isinstance(stderr, bytes):
        stderr = stderr.decode("utf-8", errors="replace")
    if _CONNECT_TIMEOUT.search(stderr):
        return "ssh-connect-timeout"
    if _BANNER_TIMEOUT.search(stderr):
        return "ssh-banner-timeout"
    return None


def _setup_output(stdout, stderr):
    output = {}
    for name, value in (("stdout", stdout), ("stderr", stderr)):
        if isinstance(value, bytes):
            try:
                value = value.decode("utf-8")
            except UnicodeDecodeError:
                output[name + "_base64"] = base64.b64encode(value).decode("ascii")
                value = value.decode("utf-8", errors="replace")
        output[name] = value or ""
    return output


def run_setup_transport(command, *, attempts, **options):
    """Run once, or at most three times for a pre-command SSH timeout.

    Every attempt is appended before returning or propagating an exception.
    Command deadlines, authentication failures, refused/reset connections,
    rsync data failures and remote program statuses are not retried.
    """
    for number in range(1, SETUP_TRANSPORT_ATTEMPTS + 1):
        started = time.monotonic()
        attempt = {"attempt": number,
                   "started_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
                   "exit_status": None, "timed_out": False, "retry_scheduled": False}
        try:
            result = subprocess.run(command, **options)
        except (OSError, subprocess.TimeoutExpired) as error:
            attempt.update(duration_seconds=time.monotonic() - started,
                           timed_out=isinstance(error, subprocess.TimeoutExpired),
                           error=str(error),
                           **_setup_output(getattr(error, "stdout", None),
                                           getattr(error, "stderr", None)))
            attempts.append(attempt)
            raise
        reason = setup_timeout_reason(command, result)
        attempt.update(exit_status=result.returncode,
                       duration_seconds=time.monotonic() - started,
                       retry_reason=reason,
                       retry_scheduled=reason is not None and number < SETUP_TRANSPORT_ATTEMPTS,
                       **_setup_output(result.stdout, result.stderr))
        attempts.append(attempt)
        if not attempt["retry_scheduled"]:
            return result
