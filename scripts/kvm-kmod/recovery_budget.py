"""One timeout source for the local drivers and the remote VM harness."""
from math import ceil

TIMEOUTS = {
    "qmp": 10,
    "guest_observation": 10,
    "ssh_probe": 8,
    "ssh_retry": 1,
    "serial_settle": 0.3,
    "reboot": 300,
    "reset": 180,
    "savecore": 180,
    "ssh_command_grace": 15,
    "host_connect": 10,
    "stop_lock": 1,
    "stop_quit": 5,
    "stop_term": 5,
    "stop_kill": 5,
    "stop_transport_grace": 5,
}

# QMP's absolute command budget includes its handshake. Shutdown never waits
# indefinitely for a lifecycle lock held by an abandoned run.
STOP_BUDGET_SECONDS = ceil(
    TIMEOUTS["host_connect"] + TIMEOUTS["stop_lock"] + TIMEOUTS["qmp"]
    + TIMEOUTS["stop_quit"] + TIMEOUTS["stop_term"] + TIMEOUTS["stop_kill"]
    + TIMEOUTS["stop_transport_grace"]
)

# Four guest observations, monitor plus reset QMP exchanges, two readiness
# probes which can cross their deadline, and savecore/service/list/copy.
RUN_RECOVERY_BUDGET_SECONDS = ceil(
    TIMEOUTS["ssh_command_grace"]
    + 4 * TIMEOUTS["guest_observation"]
    + 3 * TIMEOUTS["qmp"]
    + TIMEOUTS["reboot"] + TIMEOUTS["reset"]
    + 2 * (TIMEOUTS["ssh_probe"] + TIMEOUTS["ssh_retry"])
    + 3 * TIMEOUTS["savecore"]
    + TIMEOUTS["serial_settle"]
    + TIMEOUTS["host_connect"]
)
