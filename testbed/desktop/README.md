# The desktop release check

Runs the real Bazzite desktop (KWin, Plasma, Steam) on our whole stack in a VM on kvmhost, uses it the way a person does, and says PASS or FAIL.

## Run it

    testbed/desktop/check.py --frontend v0.1.67-pf355 --core v0.1.72-pf210 --launcher REV

`--frontend` is a commit or tag of `~/ps5_wayland`, `--core` one of `~/lkl-freebsd`. Uncommitted changes are not in it.
`--launcher`, a commit of `~/inneros/InnerOS-Launcher`, isn't tested: it only goes into the result, and publishing needs it.

- It runs one desktop session (8 to 10 minutes) and then three logins, each in a new VM (about 4 minutes each).
- The first run of a version also builds it, which takes 3 to 10 minutes. Later runs reuse what was built.
- It uses VM slot 2. It needs 11 GiB available and 6 idle CPUs on kvmhost, waits a while for both, and stops without a verdict if it doesn't get them.
- Only once, on a kvmhost that has no Bazzite disk yet: `testbed/desktop/check.py image` (about 35 minutes).

Other uses:

    testbed/desktop/check.py judge testbed/artifacts/desktop/RUN    # judge a saved session again
    testbed/desktop/check.py ... --only-logins --logins 10          # no session, ten logins
    testbed/desktop/check.py ... --only-logins --logins 10 --unforced   # the same without the delayed replies
    testbed/desktop/check.py ... --contexts 5                       # only zoom and tiling while programs make OpenGL contexts
    testbed/desktop/check.py ... --keep                             # leave the VM up afterwards (the guest is off by then)

## Read the result

One line per rule, `ok` or `FAIL`, then PASS or FAIL. The exit status says the same:

| Status | Meaning |
|---|---|
| 0 | PASS |
| 1 | FAIL: at least one rule failed |
| 2 | no result: the check itself didn't work, the software Vulkan driver crashed, or `--only` left a part out |

| Rule | What a failure means |
|---|---|
| no GPU buffer refused | a texture or buffer was refused: windows stay empty or programs crash (pf351) |
| gpud runs every GL command | gpud skipped a command (`Illegal resource`): KWin can wait for its result for ever (pf351 to pf354) |
| no broken framebuffer | a program or KWin couldn't draw into a texture. See the known failure below |
| the GPU command queue keeps moving | requests waited 10 s or longer and none came back |
| freed memory comes back | memory was still held 30 s after it was freed, or at the end (pf352, pf353). 5 to 30 s is only reported as slow |
| the picture follows every step | a step didn't change the picture, or the picture froze |
| the cursor is on the picture | the pointer is missing from what the television shows |
| no black screen | a step ended with a black picture |
| no program crashed | KWin, Plasma or another program crashed |
| memory comes back | the guest has 400 MiB less available than at the start, with everything closed |
| clean halt | the guest didn't power off, or the core couldn't be unloaded |
| the kernel stays quiet | the guest kernel reported a bug, or a task blocked for 30 s or longer |
| the next launch works after a frozen session | see below |
| the desktop comes up | one of the logins had no desktop, froze, skipped a GL command, lost a query result or didn't halt cleanly |

A standstill of the command queue is excused only if its own recording (`standstill-N.txt`) shows the software Vulkan driver compiling a shader
while another thread waits for its lock. The console doesn't have that driver.

## The logins

Up to pf209 the core could send a command stream before the attach of a buffer that the stream names. KWin then froze at login. That needs
microseconds of bad luck: 2 of 6 sessions froze, then 22 logins in a row didn't. So the logins don't wait for luck. `vm/hold_order.c` delays
three of gpud's replies in the order that opens the gap, and `vm/gl_queries.py` does in the guest what KWin does with its query buffers. On pf209
every session in which that program ran showed the error, so three logins are enough for this bug. They say little about other rare ones.

## Launching again after a frozen session

    testbed/desktop/check.py --only relaunch --frontend REV --core REV --launches 5

Every launch but the last is frozen and killed: gpud keeps freed textures "in use" for good, then answers no new texture (`vm/freeze.c`), so the desktop stands still, and the
compositor with gpud in it gets a kill -9. The core must stop within 60 s with everything given back, and the next desktop must come up over the
same core and the same disk. RESET and a new load of the module take turns. The PS5's own loader isn't part of it: FreeBSD's `kldload` stands in.

## Known failure

KWin usually logs `Framebuffer incomplete: 0x8cd6` once at an overview (still so with pf355 and pf210). The guest kernel gives up when it has no
free 2 MiB block left; it was found with a guest of 3.5 GiB, and the check now uses 6. The rule makes no exception for it. `guest-blocks.txt` shows the free blocks: in the `Movable` line the last two numbers
are the free 2 MiB and 4 MiB blocks. A full-screen texture needs about 32 MiB of them. If fewer were free before the overview, it's this one. If
not, it's a new failure.

## The evidence

Each session has a directory in `testbed/artifacts/desktop/`: `verdict.json`, `shots/` (the picture after every step, the pointer included),
`steps.jsonl`, `stats.jsonl`, `core-ring.log`, `gpud.log`, `guest-journal.txt`, and `compositor-backtrace.txt` after a crash.

What stands in for the console, and what the check can't see, is at the top of `check.py`.
# Tests on GitHub

`tools/ci-test.py core/dev/dev_blk.c tests/storage_host.py` runs the kernel's jobs on GitHub with your files on top of the pushed head: no branch, tag or commit.
`--jobs 'core loader uml asan vm'` and `--tests tests/x_host.py` narrow or widen the run; `vm` is `testbed/run.py new` in a FreeBSD VM on the runner.
`--frontend` does the same for InnerOS-Frontend: jobs `compositor gpud asan`, `--tests` names meson tests of gpud.
Inputs are limited to 64 KB (compressed); commit in smaller pieces if yours is bigger. The locks for kvmhost: `flock /root/lanes/{desk,game,small}.lock`.
