# The desktop release check

One short run of the real Bazzite desktop (KWin, Plasma, Steam) on our whole stack in a VM on kvmhost, and PASS or FAIL.

## Run it

    testbed/desktop/check.py --frontend REV --core REV --usbipd REV --launcher REV

Each REV is a commit or tag of `~/ps5_wayland`, `~/lkl-freebsd`, `~/inneros/inneros-usbipd` and `~/inneros/InnerOS-Launcher`; without one it's that
repo's HEAD. Uncommitted changes are not in it. The launcher isn't tested: its commit only goes into the result, and publishing needs it.
The check itself is taken from one commit as well: `--testbed REV`, without it lkl-freebsd's HEAD. To try a change of the check, `--testbed working` runs the
files as they are; that gives no release result.

- The run takes about 12 minutes (v0.1.371: 9 min 20 s, and the start of the VM), building a new version before it 3 to 10 more. What was built is used again.
- It builds the core in one of kvmhost's three build places (`build-place.sh`: 2 GiB and 4 CPUs each, once 6 GiB are free), everything else in one build VM (4 GiB, once 8 are free, `build-vm.lock`), and holds `desk.lock` only for the run, which needs 20 GiB there.
- It waits for the memory first, without a lock, and then takes the locks it needs together or none of them (`take` in `check.py`). While one is busy the others stay free for short jobs. After ten minutes of that it keeps what it gets, for ten minutes at most.
- From the session's start until the desktop's programs are back it has kvmhost to itself: builds stand still (they go on by themselves), and it holds
  `build-vm.lock`, `game.lock` and `small.lock`. `host.json` says how many CPUs others used all the same: `others_cpus` on kvmhost, `outside_cpus` on the machine around
  it. `host-waits.jsonl` has, four times a second, how long the VM's threads were ready and had no CPU; the result says it beside each rule that measures a time.
- Any other build on kvmhost goes through the same places: `ssh kvmhost /root/lanes/build make -j4 ...`. Core builds use ccache there (`ccache -M 10G` on kvmhost).
- Any other test with a VM: `ssh kvmhost /root/lanes/vm game SLOT MIB COMMAND...` (`vm-place.sh`; or `small`). It waits for memory without holding the lock, and shuts the VM down before it lets go of the lock.
- At the end it writes `testbed/artifacts/desktop/release-check-LABEL.json`, or the file `--result` names.
- Only once, on a kvmhost that has no Bazzite disk yet: `testbed/desktop/check.py image` (about 35 minutes).
- Only once, and to take a newer one: `testbed/desktop/check.py proton` makes the disk with Proton Experimental and its container.

A release has two launchers of the same commits, with and without profiling ([docs/BUILD_PROFILES.md](../../docs/BUILD_PROFILES.md)). The check runs on the
profiled one. `--profile release` runs it on the other: the core, its Linux kernel and the frontend built without profiling. Its result says so (`profile`) and
opens the publish lock just as well. Run it, too, after a change to what a profile leaves out.

Only the parts a change touches (no release result, exit status 2):

    testbed/desktop/check.py --only windows                         # relaunch, steam, windows, killed, frames, proton, game, desktop, devices, close, poweroff
    testbed/desktop/check.py --only game --only desktop
    TB_GUEST_MIB=3584 testbed/desktop/check.py --only windows       # a smaller guest
    TB_GAME='{"want": {"gpu": 3800, "own": 500, "read": 1815, "files": 2048}}' testbed/desktop/check.py --only game      # a smaller game: what is late without a memory shortage?
    testbed/desktop/check.py judge testbed/artifacts/desktop/RUN    # judge a saved run again

## What happens in the run

1. The first session is frozen as the user's were: freed textures stay in use for good and the GPU queue stops (`vm/freeze.c`). It's killed, the core
   stops, and the next session starts over the same core and disk.
2. Steam installs its update, starts itself again and opens, with nothing else going on: its update window has 250 ms to close, or Steam says it is already
   running and quits (`vm/steam_window.py` measures it). Then it downloads a free server program, a container is fetched, and vkcube shows its picture as X11
   and Wayland program (`vm/run.py`).
3. Programs are killed while their GPU work waits for them (`vm/gpu_killed.c`). Windows whose every frame carries its number are shown every way a picture gets to the
   television (`vm/frames.py`): the display must never show a number below one it showed before. Twelve programs build a game's shaders anew (`vm/shader_rebuild.c`). Windows programs
   run under Proton Experimental as Steam starts a game (`vm/proton.py`, `proton/`): copy protection, file reads, a controller, a Direct3D 11 and a Direct3D 12 game's start.
4. The game's load starts (`vm/game_load.c`): its window is looked at, windowed and fullscreen, while a USB stick is copied and a tone plays. It goes on with
   20 level changes while the desktop around it is used: menu, resolutions, zoom, 120 Hz, overview.
5. The game quits. A bigger program takes everything, the menu is opened beside it (it has to be on the picture within 2 s), then the desktop's programs come back.
6. Files are written, and the session is closed in the middle of it. Every file a program was told is saved is compared, and the file system is checked.
7. The next session is powered off with the command of Linux's own menu. The core has to stop beside the compositor, which isn't killed.

## Read the result

One line per rule, `ok` or `FAIL`, with what was seen. The rules and their ids are in `RULES` in `check.py`. A rule whose part doesn't exist yet fails; there
are no exceptions. In `release-check.json`, `result` is `pass` only if every rule passed, and `none` if one couldn't be judged. A rule marked `not run` isn't ready yet and counts for neither.

| Exit status | Meaning |
|---|---|
| 0 | PASS |
| 1 | FAIL: at least one rule failed |
| 2 | no result: a part was left out, the check itself didn't work, or the software Vulkan driver crashed |

A standstill of the command queue is excused only if its own recording (`standstill-N.txt`) shows the software Vulkan driver compiling a shader while another
thread waits for its lock. The console doesn't have that driver.

What stands in for the console, and what the check can't see, is at the top of `check.py`. How fast is fast enough for the game's rules is in
`game-baseline.json`.

## The evidence

Each run has a directory in `testbed/artifacts/desktop/`: `verdict.json`, `rows.json`, `shots/` (the picture after every step, the pointer included),
`steps.jsonl`, `stats.jsonl`, `core-ring.log`, `gpud.log`, `guest-journal.txt`, `launch-1/` (the session that was killed), `power-off/` (the one that was powered off), and `compositor-backtrace.txt`
after a crash.

# Tests on GitHub

Only TreeKeeper pushes and starts runs, in batches for everyone (too many runs were started). A lane's own short test runs on kvmhost under its lock.

`tools/ci-test.py core/dev/dev_blk.c tests/storage_host.py` runs the kernel's jobs on GitHub with your files on top of the pushed head: no branch, tag or commit.
`--jobs 'core loader uml asan vm'` and `--tests tests/x_host.py` narrow or widen the run; `vm` is `testbed/run.py new` in a FreeBSD VM on the runner.
`--frontend` does the same for InnerOS-Frontend: jobs `compositor gpud asan`, `--tests` names meson tests of gpud.
Inputs are limited to 64 KB (compressed); commit in smaller pieces if yours is bigger. The locks for kvmhost: `flock /root/lanes/{desk,game,small,build}.lock`.
