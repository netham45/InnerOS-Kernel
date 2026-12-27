/*
 * What a Windows game's copy protection asks of the system before the game's own code runs (scripts/core-wine-protection.py):
 *   direct   Windows system calls made with its own `syscall` instruction, not through ntdll: Wine gets them through syscall user dispatch
 *   debug    the CPU's debug registers: breakpoints on execution, on writing and on reading, set with SetThreadContext, kept by their thread alone
 *   step     a single step through RFLAGS.TF
 * Prints one line for each and exits with the number that failed.
 */
#include <stdio.h>
#include <windows.h>
#include <winternl.h>

typedef NTSTATUS (NTAPI *query_process)(HANDLE, ULONG, void *, ULONG, ULONG *);
typedef NTSTATUS (NTAPI *close_handle)(HANDLE);

static int failed;

static void report(const char *what, int ok, const char *detail)
{
    printf("PROTECTION %s %s %s\n", what, ok ? "ok" : "FAILED", detail);
    fflush(stdout);
    failed += !ok;
}

/* ntdll's number for a call, in code of our own: mov r10, rcx; mov eax, number; syscall; ret */
static void *own_syscall(const char *name)
{
    static unsigned char *page, code[] = { 0x4c, 0x8b, 0xd1, 0xb8, 0, 0, 0, 0, 0x0f, 0x05, 0xc3 };
    const unsigned char *stub = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), name);
    unsigned char *at;

    if (!page)
        page = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!stub || stub[3] != 0xb8)
        return NULL;
    at = page;
    page += 16;
    memcpy(code + 4, stub + 4, 4);
    memcpy(at, code, sizeof(code));
    return at;
}

static query_process own_query;
static close_handle own_close;

static DWORD WINAPI direct(void *arg)
{
    int i, *good = arg;

    for (i = 0; i < 2000; i++) {
        PROCESS_BASIC_INFORMATION info = { 0 };
        ULONG size = 0;

        if (own_query(GetCurrentProcess(), ProcessBasicInformation, &info, sizeof(info), &size) || info.PebBaseAddress != NtCurrentTeb()->ProcessEnvironmentBlock ||
            info.UniqueProcessId != GetCurrentProcessId() || size != sizeof(info) || own_close((HANDLE)0xdead0) != (NTSTATUS)0xc0000008)
            break;
        *good = i + 1;
    }
    return 0;
}

static volatile LONG hits[4], steps, others;
static volatile int written, *watched_write = &written;
static volatile long long value = 5, *watched_read = &value;
static void *hit_at;

__attribute__((noinline)) static int target(int a)
{
    __asm__ volatile("nop");
    return a + 1;
}

static LONG CALLBACK handler(EXCEPTION_POINTERS *e)
{
    CONTEXT *c = e->ContextRecord;
    int i, known = 0;

    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    for (i = 0; i < 4; i++)
        if (c->Dr6 & (1u << i)) {
            InterlockedIncrement(&hits[i]);
            known = 1;
        }
    if (c->Dr6 & 1) {
        hit_at = e->ExceptionRecord->ExceptionAddress;
        c->EFlags |= 0x10000;           /* run the instruction the breakpoint is on */
    }
    if (!known)
        InterlockedIncrement(&steps);
    return EXCEPTION_CONTINUE_EXECUTION;
}

static BOOL set_debug(CONTEXT *c, DWORD64 dr7)
{
    memset(c, 0, sizeof(*c));
    c->ContextFlags = CONTEXT_DEBUG_REGISTERS;
    c->Dr0 = (DWORD64)(void *)target;
    c->Dr1 = (DWORD64)watched_write;
    c->Dr2 = (DWORD64)watched_read;
    c->Dr7 = dr7;
    return SetThreadContext(GetCurrentThread(), c);
}

static void touch(void)
{
    *watched_write = target(1);
    (void)*watched_read;
}

static DWORD WINAPI other_thread(void *arg)
{
    const LONG before = hits[0] + hits[1] + hits[2];

    (void)arg;
    touch();
    others = hits[0] + hits[1] + hits[2] - before;
    return 0;
}

static volatile LONG stop;
static DWORD WINAPI busy(void *arg)
{
    (void)arg;
    while (!stop)
        ;
    return 0;
}

int main(void)
{
    /* execution of target, a write of 4 bytes, a read or write of 8 bytes */
    const DWORD64 on = 0x15 | (0ull << 16) | (0xdull << 20) | (0xbull << 24);
    SYSTEM_INFO system;
    CONTEXT c;
    char text[256];
    int i, good[2] = { 0, 0 }, rounds = 50, set, same;

    AddVectoredExceptionHandler(1, handler);

    __asm__ volatile("pushfq; orq $0x100, (%%rsp); popfq; nop; pushfq; andq $~0x100, (%%rsp); popfq" : : : "memory", "cc");
    snprintf(text, sizeof(text), "exceptions=%ld", steps);
    report("step", steps > 0, text);

    set = set_debug(&c, on);
    memset(&c, 0, sizeof(c));
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    same = GetThreadContext(GetCurrentThread(), &c) && c.Dr0 == (DWORD64)(void *)target && c.Dr1 == (DWORD64)watched_write &&
           c.Dr2 == (DWORD64)watched_read && (c.Dr7 & 0xffff00ff) == on;
    GetSystemInfo(&system);
    for (i = 0; i < (int)system.dwNumberOfProcessors; i++)
        CloseHandle(CreateThread(NULL, 0, busy, NULL, 0, NULL));
    for (i = 0; i < rounds; i++) {      /* the thread leaves its CPU and comes back between them */
        touch();
        Sleep(1);
    }
    stop = 1;
    WaitForSingleObject(CreateThread(NULL, 0, other_thread, NULL, 0, NULL), INFINITE);
    set_debug(&c, 0);
    i = hits[0] + hits[1] + hits[2];
    touch();
    i = hits[0] + hits[1] + hits[2] - i;
    snprintf(text, sizeof(text), "set=%d read_back=%d execute=%ld write=%ld read=%ld of %d, other_thread=%ld after_clear=%d", set, same, hits[0], hits[1], hits[2], rounds, others, i);
    report("debug", set && same && hits[0] == rounds && hits[1] == rounds && hits[2] == rounds && hit_at == (void *)target && !others && !i && written == 2, text);

    own_query = own_syscall("NtQueryInformationProcess");
    own_close = own_syscall("NtClose");
    if (own_query && own_close) {
        HANDLE t = CreateThread(NULL, 0, direct, &good[1], 0, NULL);

        direct(&good[0]);
        WaitForSingleObject(t, INFINITE);
    }
    snprintf(text, sizeof(text), "good=%d+%d of 2000+2000", good[0], good[1]);
    report("direct", good[0] == 2000 && good[1] == 2000, text);
    return failed;
}
