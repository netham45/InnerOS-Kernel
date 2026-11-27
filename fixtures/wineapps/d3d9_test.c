/* d3d9_test.c - Direct3D 9 smoke test (mingw-w64): create a windowed HAL device on a hidden window, clear to red, draw a pre-transformed green
 * triangle (fixed function, no shaders), read the render target back and check three pixels.  Prints "D3D9_RESULT PASS|FAIL ..." + the adapter string
 * (wined3d reports the GL renderer, e.g. llvmpipe).  Frame 0 is the single-frame test above; frames 1..FRAMES-1 repeat it with a different clear colour and the triangle
 * shifted 4 px per frame (clear + inside + outside pixels checked, 64-bit FNV-1a image hashes must all differ); the result line ends with "frames=N distinct=N adapter=...".  Build: x86_64-w64-mingw32-gcc -O2 d3d9_test.c -o d3d9_test.exe -ld3d9 [-m32 style: i686-w64-mingw32-gcc]. */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>

#define FRAMES 8

struct vtx { float x, y, z, rhw; DWORD color; };
#define FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)

static unsigned long long hash_image(const unsigned char *p, int pitch)
{
    unsigned long long h = 0xcbf29ce484222325ULL;
    int y, x;
    for (y = 0; y < 256; y++)
        for (x = 0; x < 256 * 4; x++) { h ^= p[(size_t)y * pitch + x]; h *= 0x100000001b3ULL; }
    return h;
}

int main(void)
{
    HWND hwnd = CreateWindowA("STATIC", "d3d9", WS_OVERLAPPEDWINDOW, 0, 0, 256, 256, NULL, NULL, NULL, NULL);
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    IDirect3DDevice9 *dev = NULL;
    IDirect3DSurface9 *rt = NULL, *sys = NULL;
    D3DPRESENT_PARAMETERS pp = {0};
    D3DADAPTER_IDENTIFIER9 id;
    D3DLOCKED_RECT lr;
    HRESULT hr;
    int fail = 0;
    DWORD c_corner = 0, c_center = 0, c_off = 0;
    unsigned long long hashes[FRAMES];
    char adapter[256] = "unknown";
    int i, j, distinct = 1;

    if (!d3d) { puts("D3D9_RESULT FAIL Direct3DCreate9"); return 1; }
    if (SUCCEEDED(IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id)))
    { printf("D3D9 adapter: %s / %s\n", id.Description, id.Driver); snprintf(adapter, sizeof(adapter), "%s", id.Description); for (j = 0; adapter[j]; j++) if (adapter[j] == ' ') adapter[j] = '_'; }
    pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.BackBufferWidth = 256; pp.BackBufferHeight = 256; pp.hDeviceWindow = hwnd;
    hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) { printf("D3D9_RESULT FAIL CreateDevice hr=0x%08lx\n", (unsigned long)hr); return 1; }
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(255, 0, 0), 1.0f, 0);
    {
        struct vtx tri[3] = { { 20.f, 230.f, 0.5f, 1.f, 0xff00ff00 }, { 128.f, 20.f, 0.5f, 1.f, 0xff00ff00 }, { 236.f, 230.f, 0.5f, 1.f, 0xff00ff00 } };
        IDirect3DDevice9_BeginScene(dev);
        IDirect3DDevice9_SetFVF(dev, FVF);
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, sizeof(struct vtx));
        IDirect3DDevice9_EndScene(dev);
        if (FAILED(hr)) { printf("D3D9_RESULT FAIL DrawPrimitiveUP hr=0x%08lx\n", (unsigned long)hr); return 1; }
    }
    IDirect3DDevice9_GetRenderTarget(dev, 0, &rt);
    IDirect3DDevice9_CreateOffscreenPlainSurface(dev, 256, 256, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL);
    hr = IDirect3DDevice9_GetRenderTargetData(dev, rt, sys);
    if (FAILED(hr)) { printf("D3D9_RESULT FAIL GetRenderTargetData hr=0x%08lx\n", (unsigned long)hr); return 1; }
    hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY);
    if (FAILED(hr)) { printf("D3D9_RESULT FAIL LockRect hr=0x%08lx\n", (unsigned long)hr); return 1; }
    c_corner = ((DWORD *)lr.pBits)[2 * (lr.Pitch / 4) + 2] & 0xffffff;
    c_center = ((DWORD *)((char *)lr.pBits + 180 * lr.Pitch))[128] & 0xffffff;
    c_off = ((DWORD *)((char *)lr.pBits + 100 * lr.Pitch))[10] & 0xffffff;
    hashes[0] = hash_image((const unsigned char *)lr.pBits, lr.Pitch);
    IDirect3DSurface9_UnlockRect(sys);
    if (c_corner != 0xff0000) fail |= 1;
    if (c_center != 0x00ff00) fail |= 2;
    if (c_off != 0xff0000) fail |= 4;
    for (i = 1; i < FRAMES; i++) {
        DWORD r = (30 + 31 * i) & 255, g = 220 - 23 * i, b = (10 + 37 * i) & 255, want = (r << 16) | (g << 8) | b, in, out, corner;
        float dx = 4.f * i;
        struct vtx tri[3] = { { 20.f + dx, 230.f, 0.5f, 1.f, 0xff00ff00 }, { 128.f + dx, 20.f, 0.5f, 1.f, 0xff00ff00 }, { 236.f + dx, 230.f, 0.5f, 1.f, 0xff00ff00 } };
        int seen = 0;
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(r, g, b), 1.0f, 0);
        IDirect3DDevice9_BeginScene(dev);
        IDirect3DDevice9_SetFVF(dev, FVF);
        hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, tri, sizeof(struct vtx));
        IDirect3DDevice9_EndScene(dev);
        if (FAILED(hr)) { printf("D3D9_RESULT FAIL DrawPrimitiveUP frame %d hr=0x%08lx\n", i, (unsigned long)hr); return 1; }
        hr = IDirect3DDevice9_GetRenderTargetData(dev, rt, sys);
        if (FAILED(hr)) { printf("D3D9_RESULT FAIL GetRenderTargetData frame %d hr=0x%08lx\n", i, (unsigned long)hr); return 1; }
        hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY);
        if (FAILED(hr)) { printf("D3D9_RESULT FAIL LockRect frame %d hr=0x%08lx\n", i, (unsigned long)hr); return 1; }
        corner = ((DWORD *)((char *)lr.pBits + 2 * lr.Pitch))[2] & 0xffffff;
        in = ((DWORD *)((char *)lr.pBits + 180 * lr.Pitch))[128 + 4 * i] & 0xffffff;
        out = ((DWORD *)((char *)lr.pBits + 100 * lr.Pitch))[10] & 0xffffff;
        hashes[i] = hash_image((const unsigned char *)lr.pBits, lr.Pitch);
        IDirect3DSurface9_UnlockRect(sys);
        for (j = 0; j < i; j++) if (hashes[j] == hashes[i]) seen = 1;
        if (!seen) distinct++;
        if (corner != want || out != want || in != 0x00ff00) fail |= 8;
        printf("D3D9 frame %d: corner=%06lx inside=%06lx outside=%06lx(want clear %06lx) hash=%016llx\n", i, (unsigned long)corner, (unsigned long)in, (unsigned long)out, (unsigned long)want, hashes[i]);
    }
    if (distinct != FRAMES) fail |= 16;
    printf("D3D9_RESULT %s corner=%06lx(want ff0000) inside=%06lx(want 00ff00) outside=%06lx(want ff0000) frames=%d distinct=%d adapter=%s\n", fail ? "FAIL" : "PASS",
           (unsigned long)c_corner, (unsigned long)c_center, (unsigned long)c_off, FRAMES, distinct, adapter);
    return fail ? 1 : 0;
}
