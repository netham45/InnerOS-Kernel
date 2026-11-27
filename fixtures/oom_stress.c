/* oom_stress: drive the guest into the kernel OOM killer and require that the GUEST SURVIVES (the child is OOM-killed, the parent reports).
 *
 * Found by the Windows Steam run (2026-11-15): at 2 GiB core RAM the Linux OOM killer's dump_stack() -> show_stack() (arch/lkl/kernel/stacktrace.c, upstream
 * frame-pointer walk bounded only by "frames <= THREAD_SIZE") dereferenced a bogus frame pointer past the end of the core's private stack and the FreeBSD kernel
 * PANICKED ("vm_fault_lookup: fault on nofault entry, addr: 0xfffffe0100000000": a kernel-map NOFAULT entry, so pcb_onfault cannot catch it).
 * Any dump_stack() (OOM report, WARN_ON, BUG) was a host panic.  Expected after the fix: the child dies of SIGKILL, dmesg shows "Out of memory: Killed process",
 * the guest keeps running and this program exits 0.
 *
 * Usage: oom_stress [-m CHUNK_MIB=32] [-t SECONDS=240]      Build: gcc -O2 -static oom_stress.c -o oom_stress
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    size_t chunk = 32;
    int secs = 240;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-m")) chunk = (size_t)atol(argv[i + 1]);
        else if (!strcmp(argv[i], "-t")) secs = atoi(argv[i + 1]);
        else { fprintf(stderr, "bad arg %s\n", argv[i]); return 2; }
    }
    pid_t p = fork();
    if (p < 0) { perror("fork"); return 2; }
    if (p == 0) {
        size_t n = 0, sz = chunk << 20;
        time_t end = time(NULL) + secs;
        while (time(NULL) < end) {
            char *a = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (a == MAP_FAILED) { dprintf(2, "child: mmap failed after %zu MiB\n", n * chunk); _exit(3); }
            memset(a, 0x5a, sz);
            n++;
            if ((n & 15) == 0) dprintf(2, "child: touched %zu MiB\n", n * chunk);
        }
        _exit(4);
    }
    int st = 0;
    if (waitpid(p, &st, 0) != p) { perror("waitpid"); return 2; }
    if (WIFSIGNALED(st)) {
        printf("oom_stress: child killed by signal %d (OOM killer) - guest survived\nOK\n", WTERMSIG(st));
        return 0;
    }
    printf("oom_stress: child exited %d without being killed (no OOM reached)\nINCONCLUSIVE\n", WEXITSTATUS(st));
    return 1;
}
