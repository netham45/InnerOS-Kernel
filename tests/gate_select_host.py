#!/usr/bin/env python3
"""scripts/gate-select.py + tests/gate_task_inputs.json: the reviewed input->task mapping must only name registered tasks, must select
ALL for anything it does not recognise or for code paths, NONE for docs/evidence-only changes, and the stem rule must pick a unit's own tasks."""
import importlib.util, json, os, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location("gate_select", os.path.join(ROOT, "scripts", "gate-select.py"))
gs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gs)


def main():
    cfg, tasks = gs.load()
    names = {t["name"] for t in tasks}
    for group, members in cfg["groups"].items():
        missing = set(members) - names
        assert not missing, (group, sorted(missing))
    kind, sel = gs.select(["docs/PS5_PORT_PLAN.md", "artifacts/a/b.jsonl", "ps5/console.py", "README.md"])
    assert kind == "NONE" and sel == [], (kind, sel)
    kind, sel = gs.select(["core/entry/boot.c"])
    assert kind == "ALL" and len(sel) == len(names)
    kind, sel = gs.select(["kernel/arch/lkl/kernel/ext_user/ldt.c"])
    assert kind == "ALL"
    kind, sel = gs.select(["tests/never_heard_of_this.c"])
    assert kind == "ALL", "unknown test file must select everything"
    kind, sel = gs.select(["tests/core_gpu_host_tests.inc"])
    assert kind == "SOME" and set(sel) == {n for n in names if n.startswith("core_gpu_host")} and len(sel) == 4, sel
    kind, sel = gs.select(["scripts/core-b9.py"])
    assert kind == "SOME" and "core_b9_host" in sel and "core_gpu_host" not in sel
    kind, sel = gs.select(["tests/ps5_loader_deploy_host.py", "tools/lkl-ifacetest/ps5_run1_catalog.py"])
    assert kind == "ALL" or kind == "NONE"
    kind, sel = gs.select(["tests/core_host_suite.json"])
    assert kind == "ALL"
    print(json.dumps({"test": "gate_select_host", "ok": True}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
