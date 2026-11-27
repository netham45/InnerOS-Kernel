#!/usr/bin/env python3
"""Select the frozen host-suite tasks a commit's changed paths require (tests/gate_task_inputs.json).

Usage: gate-select.py [--base REV] [--paths P ...] [--format names|json|only-args]
Default paths: `git diff --cached --name-only <base>` (base HEAD).  Prints the task names (one per line), `ALL`, or `NONE`.
An unmatched path selects ALL (fail-safe); the first matching rule wins, in file order."""
import argparse, fnmatch, json, os, subprocess, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load():
    cfg = json.load(open(os.path.join(ROOT, "tests", "gate_task_inputs.json")))
    suite = json.load(open(os.path.join(ROOT, "tests", "core_host_suite.json")))
    return cfg, suite["tasks"]


def matches(path, globs):
    for g in globs:
        if g.endswith("/**"):
            if path.startswith(g[:-2]):
                return True
        elif fnmatch.fnmatch(path, g) or fnmatch.fnmatch(os.path.basename(path), g):
            return True
    return False


def stem_tasks(path, tasks):
    if not path.startswith("tests/"):
        return None
    stem = os.path.splitext(os.path.basename(path))[0]
    scripts = {}
    for t in tasks:
        for arg in t["command"]:
            if arg.startswith("tests/") and arg.endswith(".py"):
                scripts.setdefault(os.path.splitext(os.path.basename(arg))[0], set()).add(t["name"])
    for cut in range(len(stem), 0, -1):
        if stem[:cut] in scripts and (cut == len(stem) or stem[cut] in "_."):
            return sorted(scripts[stem[:cut]])
    return None


def select(paths):
    cfg, tasks = load()
    names = [t["name"] for t in tasks]
    chosen, everything = set(), False
    for path in paths:
        if path.startswith("tests/ps5_") or path.startswith("tests/fixtures/"):
            continue
        hit = None
        for rule in cfg["rules"]:
            if matches(path, rule["match"]):
                hit = rule["tasks"]
                break
        if hit is None:
            hit = stem_tasks(path, tasks) or "ALL"
        if hit == "ALL":
            everything = True
        elif hit == "NONE":
            continue
        elif hit == "DRIVER":
            chosen.update(cfg["groups"]["DRIVER"])
        else:
            chosen.update(hit)
    if everything:
        return "ALL", names
    unknown = chosen - set(names)
    if unknown:
        raise SystemExit("gate-select: mapping names unknown tasks: " + ", ".join(sorted(unknown)))
    return ("NONE" if not chosen else "SOME"), [n for n in names if n in chosen]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--base", default="HEAD")
    p.add_argument("--paths", nargs="*")
    p.add_argument("--format", choices=["names", "json", "only-args"], default="names")
    a = p.parse_args()
    paths = a.paths if a.paths is not None else subprocess.check_output(["git", "diff", "--cached", "--name-only", a.base], cwd=ROOT, text=True).split()
    kind, names = select(paths)
    if a.format == "json":
        print(json.dumps({"selection": kind, "tasks": names, "paths": len(paths)}))
    elif a.format == "only-args":
        print("" if kind == "ALL" else " ".join("--only " + n for n in names))
    else:
        print(kind)
        if kind != "ALL":
            print("\n".join(names))


if __name__ == "__main__":
    main()
