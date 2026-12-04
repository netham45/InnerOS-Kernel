/*
 * wine32_syscalls.c - a 32-bit Windows program (i686-w64-mingw32-gcc -O2) that times NT syscalls under WoW64 Wine (scripts/core-segemu-wine.py).
 * Each call below is one NT syscall from 32-bit code: 32 -> 64-bit thunk, wow64, ntdll's unix dispatcher, back to 32-bit code (the transitions of
 * docs/KERNEL_LKL_SEGMENT_ABI.md section 14), plus whatever the call itself does on the unix side (Linux syscalls, a wineserver request for thread times).
 *   WINE32_SYSCALLS <name> calls=N us_per_call=X       per call
 *   WINE32_SYSCALLS_DONE                              all ran
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static double now_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;

    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e6 / (double)f.QuadPart;
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 100000, i;
    MEMORY_BASIC_INFORMATION mbi;
    DWORD_PTR bad = 0;
    FILETIME a, b, c;
    double t0, t1;

    for (i = 0; i < 1000; i++)
        (void)VirtualQuery(&n, &mbi, sizeof(mbi));
    t0 = now_us();
    for (i = 0; i < n; i++)                                       /* NtQueryVirtualMemory */
        if (VirtualQuery(&n, &mbi, sizeof(mbi)) != sizeof(mbi))
            bad++;
    t1 = now_us();
    printf("WINE32_SYSCALLS virtualquery calls=%d us_per_call=%.3f\n", n, (t1 - t0) / n);
    t0 = now_us();
    for (i = 0; i < n; i++)                                       /* NtQueryInformationThread(ThreadTimes) */
        if (!GetThreadTimes(GetCurrentThread(), &a, &b, &c, &c))
            bad++;
    t1 = now_us();
    printf("WINE32_SYSCALLS threadtimes calls=%d us_per_call=%.3f\n", n, (t1 - t0) / n);
    t0 = now_us();
    for (i = 0; i < n; i++)                                       /* NtYieldExecution */
        SwitchToThread();
    t1 = now_us();
    printf("WINE32_SYSCALLS yield calls=%d us_per_call=%.3f\n", n, (t1 - t0) / n);
    if (bad) {
        printf("WINE32_SYSCALLS_FAILED bad=%lu\n", (unsigned long)bad);
        return 1;
    }
    printf("WINE32_SYSCALLS_DONE\n");
    fflush(stdout);
    return 0;
}
