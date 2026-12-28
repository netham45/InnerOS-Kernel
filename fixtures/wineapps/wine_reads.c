/*
 * wine_reads.c - how a Windows game reads its packages: one thread, overlapped reads of 256 KiB, one after another (Borderlands 4's IoService thread under
 * Proton).  Each read is a pread() and a request to wineserver, which queues the completion if the file has a port.
 *
 *   wine_reads.exe FILE plain N    the game's way: no completion port, GetOverlappedResult() after each read
 *   wine_reads.exe FILE port N     the file belongs to a completion port that a second thread empties, up to 8 reads on their way
 *   wine_reads.exe FILE own N      the reading thread takes each completion itself
 *   wine_reads.exe FILE told N     the reading thread tells a second one that the read is done, without asking wineserver: that one looks for the completion and does not wait for it
 *
 * FILE holds its own offsets: the 8 bytes at offset o are o.  Every read is checked, and every completion: its key, OVERLAPPED, size and order.  After every
 * 16th read the reader asks wineserver something whose answer it knows, so an answer that went to the wrong question shows.
 * Prints START and END, each with a second's rest behind it for whoever counts the threads' sleeps, and one WINE_READS line.  Exit status 0: all correct.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PIECE (256u << 10)
#define DEPTH 8
#define KEY 0x77696f00u

static volatile LONG told, looked;
static struct piece { OVERLAPPED o; unsigned char *data; } ring[DEPTH];
static HANDLE port, room;
static unsigned long long size;
static int reads, bad;

static double now_us(void)
{
    LARGE_INTEGER t, f;

    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart * 1e6 / (double)f.QuadPart;
}

static int wrong(const char *what, int n)
{
    if (InterlockedIncrement((LONG *)&bad) < 10)
        printf("WRONG %s, read %d, error %lu\n", what, n, GetLastError());
    return 0;
}

static unsigned long long offset_of(int n)
{
    return (unsigned long long)n * 7919 % (size / PIECE) * PIECE;
}

static void check_data(const struct piece *p, int n)
{
    unsigned long long at = offset_of(n), i;

    for (i = 0; i < PIECE; i += 4096)
        if (*(unsigned long long *)(p->data + i) != at + i || *(unsigned long long *)(p->data + i + 4088) != at + i + 4088) {
            wrong("data", n);
            return;
        }
}

static int take(int n, DWORD wait)
{
    struct piece *p = &ring[n % DEPTH];
    ULONG_PTR key = 0;
    OVERLAPPED *o = NULL;
    DWORD got = 0;

    if (!GetQueuedCompletionStatus(port, &got, &key, &o, wait))
        return wrong("completion", n);
    if (key != KEY || o != &p->o || got != PIECE)
        return wrong("completion's contents", n);
    return 1;
}

static DWORD WINAPI consumer(void *arg)
{
    int n;

    (void)arg;
    for (n = 0; n < reads && take(n, 20000); n++) {
        check_data(&ring[n % DEPTH], n);
        ReleaseSemaphore(room, 1, NULL);
    }
    return 0;
}

static DWORD WINAPI looker(void *arg)
{
    int n;

    (void)arg;
    for (n = 0; n < reads; n++) {
        while (told <= n)
            YieldProcessor();
        if (!take(n, 0) && !take(n, 20000))
            break;
        InterlockedIncrement(&looked);
    }
    looked = reads;
    return 0;
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
    int plain, own, tells, n;
    HANDLE file, thread = NULL;
    LARGE_INTEGER length;
    double *us, sum = 0, start, whole;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 4)
        return 2;
    plain = !strcmp(argv[2], "plain");
    own = !strcmp(argv[2], "own");
    tells = !strcmp(argv[2], "told");
    reads = atoi(argv[3]);
    us = calloc(reads + 1, sizeof(*us));
    file = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &length) || !(size = length.QuadPart))
        return printf("cannot open %s: %lu\n", argv[1], GetLastError()), 2;
    for (n = 0; n < DEPTH; n++) {
        ring[n].data = VirtualAlloc(NULL, PIECE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        memset(ring[n].data, 0xff, PIECE);
    }
    if (!plain && !(port = CreateIoCompletionPort(file, NULL, KEY, 0)))
        return printf("no completion port: %lu\n", GetLastError()), 2;
    if (tells) {
        thread = CreateThread(NULL, 0, looker, NULL, 0, NULL);
    } else if (!plain && !own) {
        room = CreateSemaphoreA(NULL, DEPTH, DEPTH, NULL);
        thread = CreateThread(NULL, 0, consumer, NULL, 0, NULL);
    }
    printf("START\n");
    Sleep(1000);
    start = now_us();
    for (n = 0; n < reads && !bad; n++) {
        struct piece *p = &ring[n % DEPTH];
        unsigned long long at = offset_of(n);
        DWORD got = 0, flags = 0;
        double t;

        if (room)
            WaitForSingleObject(room, INFINITE);
        memset(&p->o, 0, sizeof(p->o));
        p->o.Offset = (DWORD)at;
        p->o.OffsetHigh = (DWORD)(at >> 32);
        t = now_us();
        if (!ReadFile(file, p->data, PIECE, NULL, &p->o) && GetLastError() != ERROR_IO_PENDING)
            wrong("ReadFile", n);
        if (plain && (!GetOverlappedResult(file, &p->o, &got, TRUE) || got != PIECE))
            wrong("GetOverlappedResult", n);
        if (own)
            take(n, 20000);
        if (tells) {
            InterlockedIncrement(&told);
            while (looked <= n)
                YieldProcessor();
        }
        us[n] = now_us() - t;
        sum += us[n];
        if (!room)
            check_data(p, n);
        if (n % 16 == 0 && (!SetHandleInformation(file, HANDLE_FLAG_INHERIT, n / 16 & 1) || !GetHandleInformation(file, &flags) ||
                            (flags & HANDLE_FLAG_INHERIT) != (DWORD)(n / 16 & 1)))
            wrong("another answer", n);
    }
    if (thread)
        WaitForSingleObject(thread, INFINITE);
    whole = now_us() - start;
    printf("END\n");
    Sleep(1000);
    qsort(us, reads, sizeof(*us), compare);
    if (reads)
        printf("WINE_READS mode=%s reads=%d wrong=%d mean_us=%.1f p50_us=%.1f p90_us=%.1f p99_us=%.1f whole_ms=%.1f\n", argv[2], reads, bad, sum / reads,
               us[reads / 2], us[reads * 9 / 10], us[reads * 99 / 100], whole / 1000);
    return bad != 0;
}
