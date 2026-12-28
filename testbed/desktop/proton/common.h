/* What the Windows programs of the release check's Proton part share (vm/proton.py): one JSON line for each thing seen, a window over the whole screen, shaders
 * compiled at run time.  Built with mingw-w64. */
#pragma once
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3dcompiler.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COLUMNS 16u
#define ROWS 9u
#define CELLS (COLUMNS * ROWS)
#define MOST_SECONDS 60

static const char *stop_file;
static double began;

static double now(void)
{
    LARGE_INTEGER t, f;

    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart / (double)f.QuadPart;
}

static void say(const char *format, ...)
{
    va_list list;

    va_start(list, format);
    vprintf(format, list);
    va_end(list);
    putchar('\n');
    fflush(stdout);
}

static __attribute__((noreturn)) void fail(const char *what, HRESULT hr)
{
    say("{\"error\": \"%s\", \"hr\": \"0x%08lx\", \"at_s\": %.1f}", what, (unsigned long)hr, now() - began);
    ExitProcess(1);
}

static void need(HRESULT hr, const char *what)
{
    if (FAILED(hr))
        fail(what, hr);
}

static LRESULT CALLBACK answers(HWND window, UINT message, WPARAM w, LPARAM l)
{
    return message == WM_SETCURSOR ? (SetCursor(NULL), TRUE) : DefWindowProcA(window, message, w, l);
}

/* A borderless window over the screen, as games open theirs. */
static HWND open_window(const char *title, unsigned *width, unsigned *height)
{
    const WNDCLASSA kind = {.lpfnWndProc = answers, .hInstance = GetModuleHandleA(NULL), .lpszClassName = "start"};
    HWND window;

    SetProcessDPIAware();
    *width = (unsigned)GetSystemMetrics(SM_CXSCREEN);
    *height = (unsigned)GetSystemMetrics(SM_CYSCREEN);
    RegisterClassA(&kind);
    window = CreateWindowExA(WS_EX_APPWINDOW, "start", title, WS_POPUP | WS_VISIBLE, 0, 0, (int)*width, (int)*height, NULL, NULL, kind.hInstance, NULL);
    if (!window)
        fail("CreateWindow", HRESULT_FROM_WIN32(GetLastError()));
    SetForegroundWindow(window);
    return window;
}

static void messages(void)
{
    MSG m;

    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
}

/* Frames are shown until the check has looked at them: it makes the file then. */
static int goes_on(unsigned frame, unsigned least)
{
    if (now() - began > MOST_SECONDS)
        fail("nobody stopped it", E_FAIL);
    return frame < least || GetFileAttributesA(stop_file) == INVALID_FILE_ATTRIBUTES;
}

static ID3DBlob *compile(const char *source, const char *target, unsigned number)
{
    typedef HRESULT (WINAPI *compiler)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
    static compiler run;
    char text[16];
    const D3D_SHADER_MACRO macros[] = {{"NUMBER", text}, {NULL, NULL}};
    ID3DBlob *code = NULL, *errors = NULL;
    HRESULT hr;

    if (!run && !(run = (compiler)(void *)GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile")))
        fail("d3dcompiler_47.dll", E_FAIL);
    snprintf(text, sizeof(text), "%u", number);
    hr = run(source, strlen(source), NULL, macros, NULL, "main", target, 0, 0, &code, &errors);
    if (FAILED(hr)) {
        fprintf(stderr, "%s: %s\n", target, errors ? (const char *)ID3D10Blob_GetBufferPointer(errors) : "");
        fail("a shader", hr);
    }
    return code;
}

/* WORKERS threads share the numbers below `count`. */
#define WORKERS 8
static LONG next_job;
static unsigned jobs;
static void (*job)(unsigned);
static DWORD WINAPI worker(void *arg)
{
    unsigned n;

    (void)arg;
    while ((n = (unsigned)InterlockedIncrement(&next_job) - 1) < jobs)
        job(n);
    return 0;
}

static __attribute__((unused)) void side_by_side(unsigned count, void (*what)(unsigned))
{
    HANDLE threads[WORKERS];

    next_job = 0;
    jobs = count;
    job = what;
    for (int i = 0; i < WORKERS; i++)
        threads[i] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    WaitForMultipleObjects(WORKERS, threads, TRUE, INFINITE);
    for (int i = 0; i < WORKERS; i++)
        CloseHandle(threads[i]);
}

/* What each cell must show: its texture's colour, plus what the CPU wrote for this frame, plus what the GPU wrote at the start, plus its pipeline's number. */
#define TEXEL(cell, channel) ((unsigned)((cell) * 37 + (channel) * 91 + 5) & 255)
#define FROM_CPU(cell, frame) (((cell) * 3 + (frame)) & 255)
#define FROM_GPU(cell) (((cell) * 5 + 11) & 255)
static uint32_t wanted(unsigned cell, unsigned frame)
{
    uint32_t colour = 0;

    for (unsigned channel = 0; channel < 3; channel++)
        colour |= ((TEXEL(cell, channel) + FROM_CPU(cell, frame) + FROM_GPU(cell) + cell) & 255) << (8 * channel);
    return colour;
}

/* Every cell's middle in a picture of the whole screen (RGBA, `pitch` bytes a row). */
static unsigned wrong_cells(const void *picture, size_t pitch, unsigned width, unsigned height, unsigned frame)
{
    unsigned wrong = 0;

    for (unsigned cell = 0; cell < CELLS; cell++) {
        const unsigned x = (cell % COLUMNS * 2 + 1) * width / (COLUMNS * 2), y = (cell / COLUMNS * 2 + 1) * height / (ROWS * 2);
        const uint32_t seen = *(const uint32_t *)((const char *)picture + y * pitch + x * 4) & 0xffffff;

        if (seen != wanted(cell, frame) && !wrong++)
            say("{\"wrong\": %u, \"frame\": %u, \"seen\": \"%06x\", \"wanted\": \"%06x\"}", cell, frame, seen, wanted(cell, frame));
    }
    return wrong;
}

static const char vertex_shader[] =
    "cbuffer place : register(b0) { uint cell; float depth; };\n"
    "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), depth, 1); }";
static const char pixel_shader[] =
    "cbuffer place : register(b0) { uint cell; float depth; };\n"
    "cbuffer written : register(b1) { uint cpu; };\n"
    "Texture2D<float4> picture : register(t0);\n"
    "ByteAddressBuffer gpu : register(t1);\n"
    "float4 main(float4 at : SV_Position) : SV_Target {\n"
    "  uint3 c = (uint3)(picture.Load(int3((uint2)at.xy & 63, 0)).rgb * 255.0 + 0.5);\n"
    "  return float4(((c + cpu + gpu.Load(cell * 4) + NUMBER) & 255) / 255.0, 1);\n"
    "}";
/* What the GPU writes at the start: a buffer the CPU never sees. */
static const char compute_shader[] =
    "RWByteAddressBuffer gpu : register(u0);\n"
    "[numthreads(16, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { gpu.Store(id.x * 4, (id.x * 5 + 11) & 255); }";
/* The picture, half as wide and high as the screen, onto the screen. */
static const char enlarge_shader[] =
    "Texture2D<float4> picture : register(t0);\n"
    "float4 main(float4 at : SV_Position) : SV_Target { return picture.Load(int3((uint2)at.xy >> 1, 0)); }";
