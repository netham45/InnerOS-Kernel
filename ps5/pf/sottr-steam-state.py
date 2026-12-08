#!/usr/bin/env python3
"""Record SotTR's Steam configuration or the guest's read-only tracefs state."""
import json
from pathlib import Path
import re
import sys

STEAM = Path.home() / ".local/share/Steam"
TOKENS = re.compile(r'//[^\n]*|"(?:\\.|[^"\\])*"|[{}]|[^\s{}"]+')


def pairs(tokens):
    for key in tokens:
        if key == "}":
            return
        value = next(tokens)
        if value == "{":
            value = list(pairs(tokens))
        else:
            value = unquote(value)
        yield unquote(key), value


def unquote(token):
    return re.sub(r'\\([\\"])', r'\1', token[1:-1]) if token.startswith('"') else token


def read_vdf(path):
    def tokens():
        for match in TOKENS.finditer(path.read_text(encoding="utf-8-sig", errors="replace")):
            if not match[0].startswith("//"):
                yield match[0]
    return list(pairs(tokens()))


def find_key(tree, key):
    for name, value in tree:
        if name.lower() == key.lower():
            yield value
        if isinstance(value, list):
            yield from find_key(value, key)


def snapshot():
    profiles = {}
    for path in sorted(STEAM.glob("userdata/*/config/localconfig.vdf")):
        profile = path.parent.parent.name
        try:
            options = []
            for apps in find_key(read_vdf(path), "apps"):
                if not isinstance(apps, list):
                    continue
                for appid, app in apps:
                    if appid == "750920" and isinstance(app, list):
                        options.extend(v for k, v in app if k.lower() == "launchoptions" and isinstance(v, str))
            profiles[profile] = {"launch_options": options or [""]}
        except (OSError, ValueError, RuntimeError) as error:
            profiles[profile] = {"error": type(error).__name__}
    try:
        compat = list(find_key(read_vdf(STEAM / "config/config.vdf"), "CompatToolMapping"))
    except (OSError, ValueError, RuntimeError) as error:
        compat = {"error": type(error).__name__}
    return {"app_id": 750920, "profiles": profiles, "compat_tool_mapping": compat}


def trace_state():
    tracing = Path("/sys/kernel/tracing")
    if not (tracing / "tracing_on").exists():
        tracing = Path("/sys/kernel/debug/tracing")
    values = {}
    for name in ("tracing_on", "events/sched/sched_switch/enable", "events/sched/sched_wakeup/enable"):
        try:
            values[name] = (tracing / name).read_text().strip()
        except OSError as error:
            values[name] = {"error": type(error).__name__}
    readers = []
    for process in Path("/proc").iterdir():
        if not process.name.isdigit():
            continue
        try:
            descriptors = list((process / "fd").iterdir())
        except (FileNotFoundError, ProcessLookupError):
            continue
        for fd in descriptors:
            try:
                target = fd.readlink()
            except (FileNotFoundError, ProcessLookupError, PermissionError):
                continue
            if target.name not in ("trace_pipe", "trace_pipe_raw"):
                continue
            if target.is_relative_to("/sys/kernel/tracing") or target.is_relative_to("/sys/kernel/debug/tracing"):
                readers.append({"pid": int(process.name), "fd": int(fd.name), "path": str(target)})
    return {"tracefs": str(tracing), "values": values, "readers": readers}


if __name__ == "__main__":
    print(json.dumps(trace_state() if sys.argv[1:] == ["--trace-state"] else snapshot(), indent=2))
