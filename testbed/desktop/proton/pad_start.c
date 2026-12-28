/* A controller as a Windows game reads it: XInput once a millisecond.  The check (vm/proton.py) presses A PRESSES times and puts the left stick somewhere else with each
 * press; the game must see every press with its stick, and turns the motor as strongly as the press's number says, which the check sees at the controller.
 *
 *   pad_start.exe PRESSES */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <xinput.h>

int main(int argc, char **argv)
{
    DWORD (WINAPI *get)(DWORD, XINPUT_STATE *) = NULL;
    DWORD (WINAPI *set)(DWORD, XINPUT_VIBRATION *) = NULL;
    const HMODULE library = LoadLibraryA("xinput1_4.dll");
    const int presses = argc == 2 ? atoi(argv[1]) : 0;
    const ULONGLONG start = GetTickCount64();
    int seen = 0, down = 0, wrong = 0;
    DWORD user = 0;
    XINPUT_STATE s;
    XINPUT_VIBRATION motors = {0, 0};

    if (library) {
        get = (void *)GetProcAddress(library, "XInputGetState");
        set = (void *)GetProcAddress(library, "XInputSetState");
    }
    if (!presses || !get || !set)
        return 2;
    for (; get(user, &s) != ERROR_SUCCESS; user = (user + 1) % 4) {
        if (GetTickCount64() - start > 20000)
            return printf("{\"error\": \"no controller within 20 s\"}\n"), 1;
        Sleep(20);
    }
    motors.wLeftMotorSpeed = 0xffff;                    /* the check may begin */
    set(user, &motors);
    printf("{\"controller\": %lu}\n", user);
    fflush(stdout);
    for (const ULONGLONG from = GetTickCount64(); seen < presses && GetTickCount64() - from < 20000; Sleep(1)) {
        if (get(user, &s) != ERROR_SUCCESS)
            return printf("{\"error\": \"the controller went after %d presses\"}\n", seen), 1;
        if (!!(s.Gamepad.wButtons & XINPUT_GAMEPAD_A) == down)
            continue;
        if ((down = !down)) {
            const int stick = (int)((s.Gamepad.sThumbLX + 32768) * 255.0 / 65535 + 0.5);

            wrong += abs(stick - (seen * 8 + 4)) > 1;
            motors.wLeftMotorSpeed = (WORD)(++seen * 0x0800);
            set(user, &motors);
        }
    }
    Sleep(300);
    motors.wLeftMotorSpeed = 0;
    set(user, &motors);
    printf("{\"done\": true, \"seen\": %d, \"wrong_stick\": %d}\n", seen, wrong);
    return seen != presses || wrong;
}
