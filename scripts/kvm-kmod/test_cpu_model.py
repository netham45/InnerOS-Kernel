#!/usr/bin/env python3
"""Host-only CPU and user-network tests; no real SSH, QEMU, or guest is used."""
import ast
import contextlib
import datetime
import importlib.util
import io
import json
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest
from unittest import mock


HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("kvm_kmod_frontend", HERE.parent / "kvm-kmod.py")
frontend = importlib.util.module_from_spec(spec)
spec.loader.exec_module(frontend)

# Extract functions only: importing remote.py would create real slot state.
source_path = HERE / "remote.py"
source = ast.parse(source_path.read_text())
FUNCTIONS = {"validate_cpu_model", "configured_cpu_model", "validate_smp", "configured_smp",
             "validate_mem_mib", "configured_mem_mib", "available_memory_mib",
             "unfaulted_vm_memory_mib", "require_memory", "read_file", "cgroup_memory_mib", "total_memory_mib", "other_vms", "require_vm_budget", "start", "main"}
CONSTANTS = {"DEFAULT_SMP", "DEFAULT_MEM_MIB", "MAX_MEM_MIB", "MEM_HEADROOM_MIB", "VM_RESERVE_MIB", "BIG_VM_MIB"}
functions = ast.Module(body=[node for node in source.body
                             if (isinstance(node, ast.FunctionDef) and node.name in FUNCTIONS) or
                             (isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id in CONSTANTS for t in node.targets))],
                       type_ignores=[])
REMOTE_CODE = compile(functions, str(source_path), "exec")


class CpuModelTests(unittest.TestCase):
    def test_frontend_default_and_explicit_cpu_requests(self):
        for options, expected in (([], "host"), (["--cpu-model", "EPYC-Rome"], "EPYC-Rome"),
                                  (["--cpu-model", "host,pku=off"], "host,pku=off")):
            with self.subTest(model=expected), mock.patch.object(
                frontend.sys, "argv", ["kvm-kmod.py", "up", "--slot", "3", "--tier", "14"] + options
            ), mock.patch.object(frontend.subprocess, "run", return_value=subprocess.CompletedProcess([], 0)) as ssh:
                self.assertEqual(frontend.main(), 0)
                ssh.assert_called_once()
                command = ssh.call_args.args[0]
                self.assertEqual(command[:4], ["ssh", "-o", "ConnectTimeout=" +
                                              str(frontend.TIMEOUTS["host_connect"]), "kvmhost"])
                remote = shlex.split(command[4])
                self.assertEqual(remote[:2], ["python3", "-"])
                self.assertEqual(len(remote), 3)
                request = json.loads(remote[2])
                self.assertEqual(request["cpu_model"], expected)
                self.assertEqual(request["tier"], "14")
                self.assertEqual(request["forwards"], [])
                self.assertTrue(ssh.call_args.kwargs["text"])

    def test_frontend_rejects_empty_or_unsafe_cpu_tokens_before_transport(self):
        for value in ("", " ", "host -smp 8", "host\n", "host\0", "host;id", "$(id)", "-host", "höst"):
            with self.subTest(value=value), mock.patch.object(
                frontend.sys, "argv", ["kvm-kmod.py", "up", "--slot", "3", "--tier", "14",
                                       "--cpu-model=" + value]
            ), mock.patch.object(frontend.subprocess, "run") as ssh, contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    frontend.main()
                self.assertEqual(error.exception.code, 2)
                ssh.assert_not_called()

    def remote(self, request=None, state=None):
        base = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="kvm-cpu-test-")))
        directory = base / "slot3"
        directory.mkdir()
        images = base / "images"
        images.mkdir()
        prepared = images / "freebsd-14-ssh2200.qcow2"
        prepared.touch()
        (images / "SHA256.json").write_text(json.dumps({"14": {
            "management_port": 2200, "prepared_image": str(prepared)}}))
        state_path = directory / "state.json"
        if state is not None:
            state_path.write_text(json.dumps(state) + "\n")

        def acquire_slot_lock(lock, action):
            # No competing process exists; close the local test handle immediately.
            lock.close()
            return True

        namespace = {
            "datetime": datetime, "json": json, "re": re, "os": __import__("os"),
            "BASE": base, "DIRECTORY": directory, "STATE": state_path, "Path": Path,
            "SERIAL": directory / "serial.log", "SLOT": 3, "PORT": 2330,
            "REQUEST": {"action": "up", "slot": 3, "tier": "14", **(request or {})},
            "running": mock.Mock(return_value=state is not None),
            "invoke": mock.Mock(return_value=subprocess.CompletedProcess([], 0, "", "")),
            "wait_ssh": mock.Mock(), "acquire_slot_lock": acquire_slot_lock,
            "serial": mock.Mock(return_value=""),
            "analyze_debug_serial": mock.Mock(return_value={"witness_observed": False,
                                                             "assertion_detected": False}),
        }
        exec(REMOTE_CODE, namespace)
        namespace["other_vms"] = mock.Mock(return_value=[])                 # the real ones read this machine's /proc; tests that need them override these
        namespace["total_memory_mib"] = mock.Mock(return_value=28672)       # kvmhost: 28 GiB
        return namespace

    def up(self, namespace):
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(namespace["main"](), 0)
        return json.loads(stdout.getvalue())

    def assert_new_cpu(self, namespace, expected, smp=2):
        record = self.up(namespace)
        calls = namespace["invoke"].call_args_list
        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[0].args[0][0], "qemu-img")
        self.assertIn(str(namespace["BASE"] / "images/freebsd-14-ssh2200.qcow2"), calls[0].args[0])
        command = calls[1].args[0]
        self.assertIsInstance(command, list)
        self.assertEqual(command[0], "qemu-system-x86_64")
        self.assertEqual(command.count("-cpu"), 1)
        self.assertEqual(command[command.index("-cpu") + 1], expected)
        self.assertEqual(command.count(expected), 1)
        self.assertEqual(command[command.index("-smp") + 1], str(smp))
        self.assertEqual(command[command.index("-m") + 1], "4096")
        self.assertEqual(command[command.index("-netdev") + 1],
                         "user,id=n0,ipv6=off,hostfwd=tcp:127.0.0.1:2330-:2200")
        state = json.loads(namespace["STATE"].read_text())
        self.assertEqual(state["cpu_model"], expected)
        self.assertEqual(state["smp"], smp)
        self.assertEqual(state["command"], command)
        self.assertEqual(record["cpu_model"], expected)
        self.assertEqual(record["smp"], smp)
        self.assertEqual(record["forwards"], [])
        self.assertEqual(record["tier"], "14")
        namespace["wait_ssh"].assert_called_once_with(300)

    def test_remote_legacy_request_defaults_to_host_and_records_it(self):
        self.assert_new_cpu(self.remote(), "host")

    def test_remote_explicit_models_remain_one_argv_element_and_are_recorded(self):
        for model in ("EPYC-Rome", "host,pku=off"):
            with self.subTest(model=model):
                self.assert_new_cpu(self.remote({"cpu_model": model}), model)

    def frontend_request(self, options):
        with mock.patch.object(frontend.sys, "argv", ["kvm-kmod.py", "up", "--slot", "3", "--tier", "14"] + options), \
                mock.patch.object(frontend.subprocess, "run", return_value=subprocess.CompletedProcess([], 0)) as ssh:
            self.assertEqual(frontend.main(), 0)
            return json.loads(shlex.split(ssh.call_args.args[0][4])[2])

    def test_frontend_smp_default_and_explicit(self):
        self.assertEqual(self.frontend_request([])["smp"], 2)
        for value in (1, 4, 8):
            self.assertEqual(self.frontend_request(["--smp", str(value)])["smp"], value)

    def test_frontend_rejects_bad_smp_before_transport(self):
        for value in ("0", "-1", "13", "2.5", "x", ""):
            with self.subTest(value=value), mock.patch.object(
                frontend.sys, "argv", ["kvm-kmod.py", "up", "--slot", "3", "--tier", "14", "--smp=" + value]
            ), mock.patch.object(frontend.subprocess, "run") as ssh, contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    frontend.main()
                self.assertEqual(error.exception.code, 2)
                ssh.assert_not_called()

    def test_remote_starts_with_explicit_smp_and_records_it(self):
        for count in (1, 4, 8):
            with self.subTest(smp=count):
                self.assert_new_cpu(self.remote({"smp": count}), "host", smp=count)

    def test_remote_rejects_bad_smp_before_vm_actions(self):
        for value in (0, -1, 13, "4", 2.5, None, True):
            with self.subTest(value=value):
                namespace = self.remote({"smp": value})
                with self.assertRaisesRegex(ValueError, "smp must be an integer between 1 and 12"):
                    namespace["main"]()
                namespace["running"].assert_not_called()
                namespace["invoke"].assert_not_called()
                namespace["wait_ssh"].assert_not_called()

    def test_running_smp_mismatch_requires_reset_without_changing_state(self):
        for fields, request in (({"smp": 4}, {}), ({"smp": 2}, {"smp": 4}),
                                ({"command": ["qemu-system-x86_64", "-smp", "2"]}, {"smp": 4}),
                                ({}, {"smp": 4})):
            with self.subTest(fields=fields, request=request):
                namespace = self.remote(request, {"tier": "14", **fields})
                before = namespace["STATE"].read_text()
                with self.assertRaisesRegex(RuntimeError, "vCPUs.*reset it first"):
                    namespace["main"]()
                self.assertEqual(namespace["STATE"].read_text(), before)
                namespace["wait_ssh"].assert_not_called()
                namespace["invoke"].assert_not_called()

    def test_matching_running_explicit_smp_is_reused(self):
        state = {"tier": "14", "smp": 4, "cpu_model": "host"}
        namespace = self.remote({"smp": 4}, state)
        self.assertEqual(self.up(namespace)["smp"], 4)
        self.assertEqual(json.loads(namespace["STATE"].read_text()), state)
        namespace["invoke"].assert_not_called()
        namespace["wait_ssh"].assert_called_once_with(300)

    # ---- per-run guest RAM (--mem-mib): default 4096, bigger VMs are refused cleanly when kvmhost cannot hold them --------------------------------------------------
    def test_frontend_mem_default_and_explicit(self):
        self.assertEqual(self.frontend_request([])["mem_mib"], 4096)
        self.assertEqual(self.frontend_request(["--mem-mib", "8192"])["mem_mib"], 8192)

    def test_frontend_rejects_bad_mem_before_transport(self):
        for value in ("0", "512", "1000", "4097", "16640", "-4096", "x", "", "8192.5"):
            with self.subTest(value=value), mock.patch.object(
                frontend.sys, "argv", ["kvm-kmod.py", "up", "--slot", "3", "--tier", "14", "--mem-mib=" + value]
            ), mock.patch.object(frontend.subprocess, "run") as ssh, contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    frontend.main()
                self.assertEqual(error.exception.code, 2)
                ssh.assert_not_called()

    def test_remote_default_is_4096_and_never_checks_memory(self):
        namespace = self.remote()
        namespace["available_memory_mib"] = mock.Mock(side_effect=AssertionError("the default VM must not consult free memory"))
        record = self.up(namespace)
        command = namespace["invoke"].call_args_list[1].args[0]
        self.assertEqual(command[command.index("-m") + 1], "4096")
        self.assertEqual(record["mem_mib"], 4096)
        self.assertEqual(json.loads(namespace["STATE"].read_text())["mem_mib"], 4096)

    def test_remote_large_vm_starts_when_it_fits(self):
        namespace = self.remote({"mem_mib": 8192})
        namespace["available_memory_mib"] = mock.Mock(return_value=8192 + 2048 + 100)
        namespace["unfaulted_vm_memory_mib"] = mock.Mock(return_value=0)
        record = self.up(namespace)
        command = namespace["invoke"].call_args_list[1].args[0]
        self.assertEqual(command[command.index("-m") + 1], "8192")
        self.assertEqual(record["mem_mib"], 8192)
        self.assertEqual(json.loads(namespace["STATE"].read_text())["mem_mib"], 8192)

    def test_remote_large_vm_refused_when_it_does_not_fit_and_nothing_is_created(self):
        for available, pending in ((8192 + 2048 - 1, 0), (20000, 12000)):
            with self.subTest(available=available, pending=pending):
                namespace = self.remote({"mem_mib": 8192})
                namespace["available_memory_mib"] = mock.Mock(return_value=available)
                namespace["unfaulted_vm_memory_mib"] = mock.Mock(return_value=pending)
                with self.assertRaises(RuntimeError) as error, contextlib.redirect_stdout(io.StringIO()):
                    namespace["main"]()
                self.assertIn("insufficient free memory for a 8192 MiB VM", str(error.exception))
                namespace["invoke"].assert_not_called()                  # no overlay, no qemu
                self.assertFalse(namespace["STATE"].exists())
                self.assertFalse((namespace["DIRECTORY"] / "disk.qcow2").exists())

    def test_remote_invalid_mem_is_rejected(self):
        for value in (0, 512, 1000, 4097, 99999, "8192", None, True):
            with self.subTest(value=value):
                namespace = self.remote({"mem_mib": value})
                with self.assertRaises(ValueError), contextlib.redirect_stdout(io.StringIO()):
                    namespace["main"]()
                namespace["invoke"].assert_not_called()

    def test_remote_running_slot_with_different_memory_needs_reset(self):
        state = {"tier": "14", "forwards": [], "cpu_model": "host", "mem_mib": 4096}
        namespace = self.remote({"mem_mib": 8192}, state=state)
        with self.assertRaises(RuntimeError) as error, contextlib.redirect_stdout(io.StringIO()):
            namespace["main"]()
        self.assertIn("slot already running with 4096 MiB, not 8192 MiB", str(error.exception))
        legacy = {"tier": "14", "forwards": [], "command": ["qemu-system-x86_64", "-m", "4096"]}      # state written before this option existed
        namespace = self.remote({}, state=legacy)
        self.assertEqual(namespace["configured_mem_mib"](legacy), 4096)

    # ---- the memory cgroup, not just MemAvailable, bounds a new VM (a qemu was OOM-killed by the container limit while MemAvailable looked fine) ----------------------------
    def cgroup_files(self, files):
        namespace = self.remote()
        namespace["read_file"] = lambda path: files.get(path)
        return namespace

    MIB = 1048576

    def v2(self, limit, current, inactive, path="/lxc.payload.500"):
        directory = "/sys/fs/cgroup" + path
        return {"/proc/self/cgroup": f"0::{path}\n", directory + "/memory.max": f"{limit}\n", directory + "/memory.current": f"{current}\n",
                directory + "/memory.stat": f"anon 1\ninactive_file {inactive}\nactive_file 5\n"}

    def test_cgroup_v2_headroom_excludes_inactive_file_cache(self):
        namespace = self.cgroup_files(self.v2(16384 * self.MIB, 12288 * self.MIB, 2048 * self.MIB))
        self.assertEqual(namespace["cgroup_memory_mib"](), (16384, 10240, "/sys/fs/cgroup/lxc.payload.500"))
        files = {**self.v2(16384 * self.MIB, 12288 * self.MIB, 2048 * self.MIB), "/proc/meminfo": "MemTotal: 1 kB\nMemAvailable: %d kB\n" % (30000 * 1024)}
        namespace = self.cgroup_files(files)
        self.assertEqual(namespace["available_memory_mib"](), 16384 - 10240)             # the cgroup is the tighter bound

    def test_cgroup_limit_found_on_an_ancestor_and_tightest_wins(self):
        child = "/lxc.payload.500/sub"
        files = {"/proc/self/cgroup": f"0::{child}\n",
                 "/sys/fs/cgroup/lxc.payload.500/sub/memory.max": "max\n",                    # unlimited child ...
                 "/sys/fs/cgroup/lxc.payload.500/memory.max": f"{8192 * self.MIB}\n",        # ... limited parent
                 "/sys/fs/cgroup/lxc.payload.500/memory.current": f"{3072 * self.MIB}\n",
                 "/sys/fs/cgroup/memory.max": f"{4096 * self.MIB}\n", "/sys/fs/cgroup/memory.current": f"{1024 * self.MIB}\n"}      # root: 3072 headroom < 5120
        namespace = self.cgroup_files(files)
        self.assertEqual(namespace["cgroup_memory_mib"]()[:2], (4096, 1024))

    def test_cgroup_v1_fallback_and_unlimited_means_none(self):
        v1 = {"/proc/self/cgroup": "4:memory:/lxc/500\n", "/sys/fs/cgroup/memory/lxc/500/memory.limit_in_bytes": f"{8192 * self.MIB}\n",
              "/sys/fs/cgroup/memory/lxc/500/memory.usage_in_bytes": f"{5000 * self.MIB}\n",
              "/sys/fs/cgroup/memory/lxc/500/memory.stat": f"total_inactive_file {1000 * self.MIB}\n"}
        self.assertEqual(self.cgroup_files(v1)["cgroup_memory_mib"]()[:2], (8192, 4000))
        unlimited = {"/proc/self/cgroup": "0::/x\n", "/sys/fs/cgroup/x/memory.max": "max\n", "/sys/fs/cgroup/memory.max": "max\n"}
        self.assertIsNone(self.cgroup_files(unlimited)["cgroup_memory_mib"]())
        v1_unlimited = {**v1, "/sys/fs/cgroup/memory/lxc/500/memory.limit_in_bytes": "9223372036854771712\n"}
        self.assertIsNone(self.cgroup_files(v1_unlimited)["cgroup_memory_mib"]())
        self.assertIsNone(self.cgroup_files({})["cgroup_memory_mib"]())                # no cgroup files at all (dev host): falls back to MemAvailable only

    def test_large_vm_refused_by_cgroup_even_when_memavailable_is_large(self):
        files = {**self.v2(32768 * self.MIB, 30000 * self.MIB, 0), "/proc/meminfo": "MemAvailable: %d kB\n" % (20000 * 1024)}
        namespace = self.cgroup_files(files)
        namespace["unfaulted_vm_memory_mib"] = mock.Mock(return_value=0)
        with self.assertRaises(RuntimeError) as error:
            namespace["require_memory"](8192)
        self.assertIn("insufficient free memory for a 8192 MiB VM", str(error.exception))
        self.assertIn("limit 32768 MiB, used 30000 MiB", str(error.exception))
        # enough cgroup headroom and MemAvailable: allowed
        files = {**self.v2(32768 * self.MIB, 10000 * self.MIB, 0), "/proc/meminfo": "MemAvailable: %d kB\n" % (20000 * 1024)}
        namespace = self.cgroup_files(files)
        namespace["unfaulted_vm_memory_mib"] = mock.Mock(return_value=0)
        namespace["require_memory"](8192)

    # ---- total VM-RAM budget: sum of all guests' -m (this one included) <= MemTotal - 4 GiB, one big (> 6 GiB) VM at a time -------------------------------------------
    def budget(self, others, new, total=28672):
        namespace = self.remote()
        namespace["other_vms"] = mock.Mock(return_value=others)
        namespace["total_memory_mib"] = mock.Mock(return_value=total)
        return namespace["require_vm_budget"], new

    def test_budget_allows_up_to_memtotal_minus_4gib(self):
        check, new = self.budget([("klkl-slot%d" % n, 4096) for n in (1, 2, 4, 5, 6)], 4096)       # 5 x 4 GiB + 4 GiB = 24 GiB = 28 GiB - 4 GiB
        check(new)
        check, new = self.budget([("klkl-slot1", 8192), ("klkl-slot2", 4096), ("klkl-slot4", 4096)], 6144)   # 8 + 4 + 4 + 6 = 22 GiB; 6 GiB is not "big"
        check(new)

    def test_budget_refuses_overcommit_every_size_with_a_listing(self):
        for new in (4096, 6144, 8192):
            check, _ = self.budget([("klkl-slot1", 8192), ("klkl-slot2", 6144), ("klkl-slot4", 4096), ("steamos-t", 4096)], new)
            with self.subTest(new=new), self.assertRaises(RuntimeError) as error:
                check(new)
            text = str(error.exception)
            self.assertTrue("budget exceeded" in text or "another big VM" in text, text)
        check, _ = self.budget([("klkl-slot%d" % n, 4096) for n in (1, 2, 4, 5, 6)], 4097)            # one MiB past 24 GiB
        with self.assertRaises(RuntimeError) as error:
            check(4097)
        self.assertIn("20480 MiB committed by other VMs", str(error.exception))
        self.assertIn("> 24576 MiB", str(error.exception))

    def test_only_one_big_vm_at_a_time(self):
        check, _ = self.budget([("klkl-slot1", 8192)], 8192)
        with self.assertRaises(RuntimeError) as error:
            check(8192)
        self.assertIn("another big VM", str(error.exception))
        self.assertIn("klkl-slot1 8192 MiB", str(error.exception))
        check, _ = self.budget([("klkl-slot1", 6144), ("klkl-slot2", 4096)], 8192)                    # 6 GiB is the largest non-big size
        check(8192)

    def test_remote_start_refused_by_the_budget_creates_nothing(self):
        namespace = self.remote({"mem_mib": 4096})
        namespace["other_vms"] = mock.Mock(return_value=[("klkl-slot%d" % n, 5000) for n in range(1, 5)] + [("klkl-slot5", 4600)])
        with self.assertRaises(RuntimeError) as error, contextlib.redirect_stdout(io.StringIO()):
            namespace["main"]()
        self.assertIn("VM RAM budget exceeded", str(error.exception))
        namespace["invoke"].assert_not_called()
        self.assertFalse(namespace["STATE"].exists())

    def test_other_vms_lists_every_other_qemu_including_strays(self):
        namespace = self.remote()
        os_module = __import__("os")
        cmdlines = {"201": b"qemu-system-x86_64\0-name\0klkl-slot2\0-m\0" + b"4096\0",
                    "202": b"qemu-system-x86_64\0-name\0klkl-slot3\0-m\0" + b"4096\0",             # this slot (SLOT=3): excluded
                    "203": b"qemu-system-x86_64\0-name\0steamos-t,process=x\0-m\0" + b"6144\0",      # stray VM: counted
                    "204": b"/usr/bin/python3\0-m\0pip\0",                                       # not qemu
                    "205": b"qemu-system-x86_64\0-machine\0pc\0-m\0" + b"2048\0"}                     # unnamed qemu: counted
        real_open = open
        def fake_open(path, mode="r", *args, **kwargs):
            parts = str(path).split("/")
            if len(parts) == 4 and parts[1] == "proc" and parts[2] in cmdlines and parts[3] == "cmdline":
                import io as _io
                return _io.BytesIO(cmdlines[parts[2]])
            return real_open(path, mode, *args, **kwargs)
        exec(REMOTE_CODE, namespace)                                          # the real other_vms (remote() replaced it with a mock)
        namespace["os"] = mock.Mock(listdir=lambda path: ["self", "201", "202", "203", "204", "205", "206"])
        namespace["open"] = fake_open
        self.assertEqual(sorted(namespace["other_vms"]()), sorted([("klkl-slot2", 4096), ("steamos-t", 6144), ("qemu-205", 2048)]))

    def test_unfaulted_memory_counts_other_vms_only(self):
        namespace = self.remote()
        real_listdir, real_open = __import__("os").listdir, open
        cmdlines = {"101": b"qemu-system-x86_64\0-name\0klkl-slot2\0-m\0" + b"4096\0",       # other slot, 1024 MiB resident
                    "102": b"qemu-system-x86_64\0-name\0klkl-slot3\0-m\0" + b"4096\0",       # this slot (3): ignored
                    "103": b"qemu-system-x86_64\0-name\0steamos-t\0-m\0" + b"4096\0",        # not a slot VM: ignored
                    "104": b"qemu-system-x86_64\0-name\0klkl-slot5\0-m\0" + b"2048\0"}       # over-resident: contributes 0
        page = __import__("os").sysconf("SC_PAGE_SIZE")
        statm = {"101": str(1024 * 1048576 // page), "104": str(4096 * 1048576 // page)}
        def fake_open(path, mode="r", *args, **kwargs):
            parts = str(path).split("/")
            if len(parts) == 4 and parts[1] == "proc" and parts[2] in cmdlines:
                import io as _io
                if parts[3] == "cmdline":
                    return _io.BytesIO(cmdlines[parts[2]])
                if parts[3] == "statm":
                    return _io.StringIO("0 " + statm.get(parts[2], "0") + " 0\n")
            return real_open(path, mode, *args, **kwargs)
        namespace["os"] = mock.Mock(listdir=lambda path: ["self", "101", "102", "103", "104"], sysconf=__import__("os").sysconf)
        namespace["open"] = fake_open
        self.assertEqual(namespace["unfaulted_vm_memory_mib"](), 4096 - 1024)

    def test_remote_ipv4_user_network_preserves_extra_forwards(self):
        forwards = [[2332, 22], [2333, 5900]]
        namespace = self.remote({"forwards": forwards})
        record = self.up(namespace)
        command = namespace["invoke"].call_args_list[1].args[0]
        self.assertEqual(command[command.index("-netdev") + 1],
                         "user,id=n0,ipv6=off,hostfwd=tcp:127.0.0.1:2330-:2200,"
                         "hostfwd=tcp:127.0.0.1:2332-:22,"
                         "hostfwd=tcp:127.0.0.1:2333-:5900")
        self.assertEqual(record["forwards"], forwards)
        self.assertEqual(json.loads(namespace["STATE"].read_text())["forwards"], forwards)

    def test_remote_rejects_invalid_models_before_any_vm_action(self):
        for model in ("", None, [], 7, "host -smp 8", "host\0", "host;id"):
            with self.subTest(model=model):
                namespace = self.remote({"cpu_model": model})
                with self.assertRaisesRegex(ValueError, "CPU model"):
                    namespace["main"]()
                namespace["running"].assert_not_called()
                namespace["invoke"].assert_not_called()
                namespace["wait_ssh"].assert_not_called()
                self.assertFalse(namespace["STATE"].exists())

    def test_running_cpu_mismatch_requires_reset_without_changing_state(self):
        for fields, request in (({"cpu_model": "host"}, {"cpu_model": "EPYC-Rome"}),
                                ({"cpu_model": "EPYC-Rome"}, {}),
                                ({"command": ["qemu-system-x86_64", "-cpu", "EPYC-Rome"]}, {}),
                                ({"command": ["qemu-system-x86_64", "-cpu", "host"]},
                                 {"cpu_model": "EPYC-Rome"}),
                                ({}, {"cpu_model": "EPYC-Rome"})):
            with self.subTest(fields=fields, request=request):
                namespace = self.remote(request, {"tier": "14", "forwards": [], **fields})
                before = namespace["STATE"].read_text()
                with self.assertRaisesRegex(RuntimeError, "CPU model.*reset it first"):
                    namespace["main"]()
                self.assertEqual(namespace["STATE"].read_text(), before)
                namespace["invoke"].assert_not_called()
                namespace["wait_ssh"].assert_not_called()

    def test_matching_running_models_reuse_and_migrate_legacy_state(self):
        for fields, request, expected in (
            ({"cpu_model": "host"}, {}, "host"),
            ({"cpu_model": "EPYC-Rome"}, {"cpu_model": "EPYC-Rome"}, "EPYC-Rome"),
            ({"command": ["qemu-system-x86_64", "-cpu", "EPYC-Rome", "-smp", "2"]},
             {"cpu_model": "EPYC-Rome"}, "EPYC-Rome"),
            ({"command": ["qemu-system-x86_64", "-cpu", "host,pku=off"]},
             {"cpu_model": "host,pku=off"}, "host,pku=off"),
            ({"command": ["qemu-system-x86_64", "-smp", "2"]}, {}, "host"),
            ({}, {}, "host"),
        ):
            with self.subTest(fields=fields, expected=expected):
                original = {"tier": "14", "forwards": [], "observation": {"retained": True}, **fields}
                namespace = self.remote(request, original)
                record = self.up(namespace)
                self.assertEqual(record["cpu_model"], expected)
                self.assertEqual(record["smp"], 2)
                state = json.loads(namespace["STATE"].read_text())
                self.assertEqual(state, {**original, "cpu_model": expected, "smp": 2})
                namespace["invoke"].assert_not_called()
                namespace["wait_ssh"].assert_called_once_with(300)

    def test_running_tier_and_forward_mismatches_still_require_reset(self):
        for fields, message in (({"tier": "11"}, "another tier"),
                                ({"forwards": [[2332, 22]]}, "different forwards")):
            with self.subTest(fields=fields):
                namespace = self.remote(state={"tier": "14", "forwards": [],
                                               "cpu_model": "host", **fields})
                with self.assertRaisesRegex(RuntimeError, message + "; reset it first"):
                    namespace["main"]()
                namespace["invoke"].assert_not_called()
                namespace["wait_ssh"].assert_not_called()


if __name__ == "__main__":
    unittest.main()
