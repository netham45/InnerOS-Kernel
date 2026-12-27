#!/usr/bin/env python3
"""A game's needs without a game, in a running session of drive.py (game_load.c is the program): a level is loaded while its window is looked at, then
fullscreen, 19 more level changes follow without a pause, the game quits and a bigger program starts at once. games.json has what each part said.

    prepare()   puts the programs into the guest and starts writing the resource files, which takes minutes: call it early
    play()      all of it, 2 to 5 minutes

By itself, as root in the FreeBSD VM (check.py --only game starts it): game.py CONFIG RUN. In CONFIG's "game", for work by hand: "whole" looks at the
Vulkan device and vkcube's windows first, "hold" keeps the desktop until /var/run/tb/release exists. run.py takes "want", and "beside": MiB of GPU memory
that another program takes once the game was told how much there is, and keeps for a minute."""
import json
import os
import re
import signal
import subprocess
import threading
import time
import traceback

import drive
from drive import CONFIG, RUN, SERVER, SSH, Dead, app, guest, lit, picture, step, wait_for
from vulkan_windows import cut, windows

CONTAINER = '~/.local/share/Steam/steamrt64/pv-run.sh -- '
# Shares of the guest's memory, from the console's game: 6.7 GiB of graphics memory, 2 GiB of its own and 1.8 GiB read, with 10 GiB for Linux.
GPU, OWN, READ = 0.65, 0.2, 0.18
LEVELS, BUFFERS = 20, 4400
COLOURS = ((204, 26, 26), (26, 204, 26), (26, 26, 204))
said = {}


def note(name, row):
    said[name] = row
    (RUN / 'games.json').write_text(json.dumps(said, indent=1))
    print(json.dumps({'game': name, **row}), flush=True)


def rows(text):
    return [json.loads(line) for line in (text or '').splitlines() if line.startswith('{') and line.endswith('}')]


def program(name, command, seconds):
    out = (guest(f'cd ~/game; timeout {seconds} {command} 2>/dev/null; echo "exit $?"', seconds + 30) or 'no answer').strip()
    note(name, {'passed': out.endswith('exit 0'), 'said': (rows(out) or [out[-300:]])[-1]})


def wanted():
    if CONFIG['game'].get('want'):                          # by hand: the same amounts on builds that split the memory differently
        return CONFIG['game']['want']
    total = drive.memory()['MemTotal'] >> 10
    return {'gpu': int(total * GPU), 'own': int(total * OWN), 'read': int(total * READ), 'files': -(-int(total * READ) // 256) * 256}


def prepare():
    for tool in ('gpu_pick', 'game_load'):
        with open(f'/root/{tool}', 'rb') as f:
            subprocess.run([*SSH, f'mkdir -p game && cat > game/{tool} && chmod +x game/{tool}'], stdin=f, timeout=60, check=True)
    guest(f'systemd-run --user --quiet --collect --unit=dg-files --working-directory=$HOME/game $HOME/game/game_load files . {wanted()["files"]}')


def running(unit):
    return (guest(f'systemctl --user is-active dg-{unit}; true', 30) or 'no answer').strip() in ('active', 'activating', 'deactivating', 'no answer')


def show(full):
    """The game does it itself, as games do. A script in KWin would first load KWin's script engine from the disk: no window changes for up to a second then."""
    guest(f'pkill -{"USR1" if full else "USR2"} -x game_load; true', 20)


def look(full, seconds=30):
    """The game's picture on the television: whole and in at least two of its three colours. Black in between is a fault."""
    end, seen, black, moved = time.monotonic() + seconds, set(), 0, 0.0
    while time.monotonic() < end and len(seen) < 2:
        if not seen and time.monotonic() - moved > 5:       # the window may not be open yet
            show(full)
            moved = time.monotonic()
        time.sleep(0.35)
        shot = picture()
        if not shot:
            continue
        data = cut(shot, full)[2]
        pixels = [data[i:i + 3] for i in range(0, len(data) // 3 * 3, 21)]
        if seen and sum(max(p) < 16 for p in pixels) > len(pixels) * 0.5:
            black += 1
        for n, colour in enumerate(COLOURS):
            if sum(all(abs(a - b) < 40 for a, b in zip(p, colour)) for p in pixels) > len(pixels) * 0.9:
                if not seen:                                # the next comes half a second later; placing the window may have used up the time
                    end = max(end, time.monotonic() + 5)
                seen.add(n)
    drive.save(f'game-{"full" if full else "window"}')
    return {'passed': len(seen) >= 2 and not black, 'said': {'colours': len(seen), 'black': black}}


def play():
    want = wanted()
    wait_for("the game's files", lambda: not running('files'), 400, 3)
    size = guest('du -sm ~/game/0* | cut -f1 | paste -sd+ | bc') or '0'
    if int(size.strip() or 0) < want['files']:
        raise Dead(f'the game files were not written: {size} of {want["files"]} MiB')
    guest(f'echo {drive.USER} | sudo -S -p "" sh -c "sync; echo 3 > /proc/sys/vm/drop_caches"')
    guest('rm -f ~/game/play.jsonl; systemd-run --user --quiet --collect --unit=dg-game --working-directory=$HOME/game -E WAYLAND_DISPLAY -E DISPLAY '
          f'-E XAUTHORITY sh -c "./game_load play . {want["gpu"]} {want["own"]} {want["read"]} {LEVELS} {BUFFERS} > play.jsonl; echo exit \\$? >> play.jsonl"')
    note("the game's window", look(False))
    note('the game fullscreen', look(True))
    end = time.monotonic() + 400
    while f'"level": {LEVELS - 1},' not in (guest('tail -n 1 ~/game/play.jsonl', 20) or '') and running('game') and time.monotonic() < end:
        time.sleep(1)
    # The game quits and the bigger program starts in the same second: what the game had must be there.
    program('a bigger program right after', f'sh -c "pkill -TERM -x game_load; while pgrep -x game_load >/dev/null; do sleep 0.05; done; '
            f'exec ./game_load big 0 {want["own"]} 5"', 200)
    out = guest('cat ~/game/play.jsonl; systemctl --user stop dg-game; true') or ''
    levels = [row for row in rows(out) if 'level' in row]
    rhythm = next((row for row in rows(out) if 'end' in row), {})
    done = out.strip().endswith('exit 0') and len(levels) == LEVELS
    note('a level', {'passed': done and bool(levels), 'said': levels[0] if levels else out[-300:]})
    if len(levels) > 1:
        rest = levels[1:]
        note('level changes', {'passed': done, 'said': {
            'levels': len(levels), 'seconds': round(max(r['seconds'] for r in rest), 2), 'last_seconds': rest[-1]['seconds'],
            'slowest_buffer_ms': max(r['slowest_buffer_ms'] for r in rest), 'gpu_mib': min(r['gpu_mib'] for r in rest),
            **{key: rhythm.get(key) for key in ('frames', 'late_frames', 'worst_frame_ms', 'freeze_ms')}, 'pswpout': sum(r['pswpout'] for r in rest), 'pswpin': sum(r['pswpin'] for r in rest)}})
    else:
        note('level changes', {'passed': False, 'said': f'{len(levels)} levels'})


def main():
    outcome = {'started': time.time()}
    threading.Thread(target=drive.sampler, daemon=True).start()
    try:
        drive.boot(drive.disks())
        wait_for('guest ssh', lambda: guest('true', 15) is not None, 240, 2)
        wait_for('the Plasma session', lambda: guest('pgrep -u 1000 -x plasmashell && pgrep -u 1000 -x kwin_wayland', 20), 240, 2)
        wait_for('a picture', lambda: (shot := picture()) and lit(shot) > 0.2, 120, 2)
        time.sleep(CONFIG['settle_s'])
        step('desktop at rest', lambda: None, changes=False)
        prepare()
        if CONFIG['game'].get('whole'):
            program('the desktop', './gpu_pick', 60)
            for name, row in windows().items():
                note(name, row)
        step('start Steam', app('steam', 'steam'), changes=False, settle=30)
        if CONFIG['game'].get('whole'):
            guest(f'timeout 280 {CONTAINER} true', 300)             # the first start of the container unpacks it
            program("Steam's container", f'{CONTAINER}~/game/gpu_pick', 120)
        play()
        step('desktop at the end', lambda: None, changes=False)
        while CONFIG['game'].get('hold') and not (SERVER / 'release').exists():
            time.sleep(1)
    except (Dead, KeyboardInterrupt) as error:
        outcome['dead'] = str(error) or 'it took too long'
        drive.save('dead')
        print('DEAD:', error, flush=True)
    except BaseException:
        outcome['broken'] = traceback.format_exc()[-1500:]
        raise
    finally:
        drive.collect()
        drive.stopping.set()
        if drive.sh(['kldstat', '-q', '-m', 'lkl_loader']).returncode == 0:
            outcome['halt'] = drive.halt()
        (SERVER / 'halted').touch()
        for child in drive.children.values():
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGKILL)
        ring = (RUN / 'core-ring.log').read_text(errors='replace') if (RUN / 'core-ring.log').exists() else ''
        outcome['killed'] = re.findall(r'[^\n]*(?:Out of memory: Killed|oom-kill:)[^\n]*', ring)
        outcome['blocked'] = re.findall(r'[^\n]*blocked for more than (?:[3-9]\d|\d{3,}) seconds[^\n]*', ring)[:5]
        outcome['seconds'] = round(time.time() - outcome['started'], 1)
        (RUN / 'outcome.json').write_text(json.dumps(outcome, indent=1))


if __name__ == '__main__':
    main()
