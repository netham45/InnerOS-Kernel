/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wine_pad.c - how long does a controller's input take to a Windows game (scripts/core-wine-pad.py)?
 *
 * fixtures/pad_lag_host.c moves both sticks 250 times a second and counts its reports in the left one: LY is the high byte, LX the low one.  Report n was read at START + n * 4 ms, on the time
 * stamp counter, which is the same here.  This program looks at the controller once a millisecond with XInput, as games do once a frame.
 *
 * The A button changes with every 32nd report: how long until the game sees that, and whether it saw every change.  The first two seconds do not count, SDL has the position of a stick from its first
 * change on.
 *
 *   wine_pad.exe START SECONDS     one line each second and WINE_PAD at the end: how old the newest report is that the game can see, and how many came
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <xinput.h>
#include <x86intrin.h>

#define PERIOD_US 4000
#define FLIP_US (32 * PERIOD_US)            /* PAD_LAG_FLIP */
static double age[1 << 20], flip[1 << 10];

static int cmp(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

int main(int argc, char **argv)
{
    DWORD (WINAPI *get)(DWORD, XINPUT_STATE *);
    const uint64_t start = argc == 3 ? strtoull(argv[1], NULL, 10) : 0;
    LARGE_INTEGER freq, a, b;
    XINPUT_STATE s;
    uint64_t tsc, last_us = 0;
    double per_us;
    unsigned n = 0, user = 0, from = 0, packet = 0, flips = 0, down = 2;

    if (argc != 3 || !(get = (void *)GetProcAddress(LoadLibraryA("xinput1_4.dll"), "XInputGetState")))
        return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&a);
    tsc = __rdtsc();
    Sleep(500);
    QueryPerformanceCounter(&b);
    per_us = (double)(__rdtsc() - tsc) / ((double)(b.QuadPart - a.QuadPart) * 1e6 / (double)freq.QuadPart);
    for (unsigned tries = 0; get(user, &s) != ERROR_SUCCESS; user = (user + 1) % 4)
        if (user == 3) {
            if (++tries == 300)
                return printf("WINE_PAD no controller\n"), 1;
            Sleep(100);
        }
    printf("START\n");
    Sleep(2000);
    last_us = (uint64_t)((double)(__rdtsc() - start) / per_us);
    for (const uint64_t end = last_us + strtoull(argv[2], NULL, 10) * 1000000; last_us < end && n < 1 << 20; Sleep(1)) {
        uint64_t us, sent;
        unsigned low, high;

        if (get(user, &s) != ERROR_SUCCESS)
            return printf("WINE_PAD the controller went\n"), 1;
        us = (uint64_t)((double)(__rdtsc() - start) / per_us);
        low = (unsigned)((s.Gamepad.sThumbLX + 32768) * 255.0 / 65535 + 0.5);
        high = (unsigned)((32767 - s.Gamepad.sThumbLY) * 255.0 / 65535 + 0.5);
        sent = us / PERIOD_US;
        sent -= (sent - (high << 8 | low)) & 0xffff;            /* the last report with this number */
        age[n++] = (double)us - (double)sent * PERIOD_US;
        if (down != !!(s.Gamepad.wButtons & XINPUT_GAMEPAD_A)) {
            const uint64_t change = us / FLIP_US;

            if (down != 2 && flips < 1 << 10)
                flip[flips++] = (double)us - (double)(change - ((change & 1) == down)) * FLIP_US;     /* the last change that led to this */
            down = !!(s.Gamepad.wButtons & XINPUT_GAMEPAD_A);
        }
        if (us / 1000000 != last_us / 1000000) {
            qsort(age + from, n - from, sizeof(age[0]), cmp);
            printf("second looks=%u reports=%lu p50_us=%.0f max_us=%.0f\n", n - from, s.dwPacketNumber - packet, age[from + (n - from) / 2], age[n - 1]);
            from = n;
            packet = s.dwPacketNumber;
        }
        last_us = us;
    }
    printf("END\n");
    qsort(age, n, sizeof(age[0]), cmp);
    qsort(flip, flips, sizeof(flip[0]), cmp);
    printf("WINE_PAD looks=%u p50_us=%.0f p90_us=%.0f p99_us=%.0f max_us=%.0f\n", n, age[n / 2], age[(uint64_t)n * 9 / 10], age[(uint64_t)n * 99 / 100], age[n - 1]);
    printf("BUTTON changes=%u p50_us=%.0f p90_us=%.0f max_us=%.0f\n", flips, flips ? flip[flips / 2] : 0, flips ? flip[flips * 9 / 10] : 0, flips ? flip[flips - 1] : 0);
    return 0;
}
