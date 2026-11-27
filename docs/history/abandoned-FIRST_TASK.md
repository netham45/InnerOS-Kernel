# Initial implementation request

Read `AGENTS.md` and `IMPLEMENTATION_PLAN.md`. Implement the FreeBSD/QEMU serial-console prototype described there, starting with M0 and progressing through M4. Do not start systemd, Wayland, Venus, or a PS5 port in this assignment.

First inspect the development machine and existing repository. Report the available QEMU/virtualization setup, build tools, and any execution restrictions. Preserve existing work. Create or update the source-lock file using actual resolved revisions and checksums, not invented known-good values.

Implement and test in this order:

1. M0: a reproducible FreeBSD/amd64 VM with serial login and captured serial output. Verify Linuxulator is inactive. Record the environment and real command exit statuses.
2. M1: build the pinned upstream LKL, run its boot test, then a native VFS smoke test that creates and reads a fresh token in a file existing only inside LKL. Route LKL logging to the serial transcript.
3. M2 (historical): record why native syscall-entry substitution was rejected; maintained execution uses the translated control-page transport.
4. M3: load a libc-free Linux x86-64 ELF in a native FreeBSD worker, intercept its unchanged raw syscall instructions, print to the console, and report its real exit status.
5. M4: connect that worker to the one persistent LKL instance. Demonstrate reading the LKL-only token and writing a file that the supervisor independently verifies through LKL. Test invalid pointers, descriptors, paths, and unsupported syscalls.

Keep each milestone separately runnable. Use the invariant and acceptance tests in the plan, not just a demonstration transcript. No Linuxulator fallback, host-file fallback, fake syscalls, or second Linux runtime is permitted.

After each milestone, summarize files changed, exact tests run, actual outcomes, and the next unresolved risk. If blocked, save a minimal reproducer and precise blocker instead of broadening the design. Leave a clean rerun command and documented artifacts. M5, two simultaneous workers sharing LKL with independent address spaces and descriptor views, is the next assignment and the release gate.

The expected result of this assignment is a working, tested narrow prototype or an honest, reproducible technical blocker—not a claim that full Linux userspace is complete.
