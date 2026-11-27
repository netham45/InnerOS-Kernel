/* d3d11_test.c - Direct3D 11 smoke test (mingw-w64): hardware device (wined3d GL or DXVK Vulkan, whichever the prefix provides), RGBA8 render target:
 * clear to red, draw a full-screen green triangle with shaders compiled at run time by d3dcompiler_47 (SKIP if unavailable), read back through a staging
 * texture and check pixels (frame 0), then FRAMES-1 more frames whose clear colour differs and whose triangle is confined by the viewport to a 128x128 quarter that moves
 * (clear pixel + triangle pixel checked, 64-bit FNV-1a image hashes must all differ).  Prints "D3D11_RESULT PASS|FAIL ... frames=N distinct=N adapter=..." and the adapter
 * description.  Build: x86_64-w64-mingw32-gcc -O2 d3d11_test.c -o d3d11_test.exe
 * -ld3d11 -ldxgi -ldxguid (i686-w64-mingw32-gcc for the 32-bit build). */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>

#define FRAMES 8

static const char *vs_src =
    "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
static const char *ps_src = "float4 main() : SV_Target { return float4(0, 1, 0, 1); }";

typedef HRESULT (WINAPI *pD3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static unsigned long long hash_image(const unsigned char *p, UINT pitch)
{
    unsigned long long h = 0xcbf29ce484222325ULL;
    int y, x;
    for (y = 0; y < 256; y++)
        for (x = 0; x < 256 * 4; x++) { h ^= p[(size_t)y * pitch + x]; h *= 0x100000001b3ULL; }
    return h;
}

int main(void)
{
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl, want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D11_TEXTURE2D_DESC td = {0};
    ID3D11Texture2D *rt = NULL, *stg = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    IDXGIDevice *dxd = NULL; IDXGIAdapter *ad = NULL; DXGI_ADAPTER_DESC adesc;
    HRESULT hr;
    int draw = 0, fail = 0, i, j, distinct = 1;
    unsigned c0, c1;
    unsigned long long hashes[FRAMES];
    char adapter[256] = "unknown";
    ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL;
    float red[4] = { 1, 0, 0, 1 };

    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, want, 3, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("D3D11_RESULT FAIL D3D11CreateDevice hr=0x%08lx\n", (unsigned long)hr); return 1; }
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&dxd)) && SUCCEEDED(IDXGIDevice_GetAdapter(dxd, &ad)) &&
        SUCCEEDED(IDXGIAdapter_GetDesc(ad, &adesc)))
    { printf("D3D11 adapter: %ls feature level 0x%x\n", adesc.Description, (unsigned)fl); snprintf(adapter, sizeof(adapter), "%ls", adesc.Description); for (j = 0; adapter[j]; j++) if (adapter[j] == ' ') adapter[j] = '_'; }
    td.Width = td.Height = 256; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    if (FAILED(hr)) { printf("D3D11_RESULT FAIL CreateTexture2D hr=0x%08lx\n", (unsigned long)hr); return 1; }
    ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, red);
    {
        HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
        pD3DCompile comp = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
        ID3DBlob *vb = NULL, *pb = NULL, *err = NULL;
        D3D11_VIEWPORT vp = { 0, 0, 256, 256, 0, 1 };
        if (comp && SUCCEEDED(comp(vs_src, strlen(vs_src), NULL, NULL, NULL, "main", "vs_4_0", 0, 0, &vb, &err)) &&
            SUCCEEDED(comp(ps_src, strlen(ps_src), NULL, NULL, NULL, "main", "ps_4_0", 0, 0, &pb, &err)) &&
            SUCCEEDED(ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &vs)) &&
            SUCCEEDED(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &ps))) {
            ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
            ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
            ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
            ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
            ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D11DeviceContext_Draw(ctx, 3, 0);
            draw = 1;
        } else {
            puts("D3D11: shader compile/create unavailable: draw step SKIPPED (clear + readback only)");
        }
    }
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg);
    if (FAILED(hr)) { printf("D3D11_RESULT FAIL staging hr=0x%08lx\n", (unsigned long)hr); return 1; }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)rt);
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) { printf("D3D11_RESULT FAIL Map hr=0x%08lx\n", (unsigned long)hr); return 1; }
    c0 = ((unsigned *)m.pData)[0] & 0xffffff;
    c1 = ((unsigned *)((char *)m.pData + 128 * m.RowPitch))[128] & 0xffffff;
    hashes[0] = hash_image((const unsigned char *)m.pData, m.RowPitch);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
    /* RGBA8: little-endian dword = A B G R -> red = 0x0000ff, green = 0x00ff00 */
    if (draw) { if (c0 != 0x00ff00 || c1 != 0x00ff00) fail = 1; }
    else if (c0 != 0x0000ff) fail = 1;
    /* frames 1..FRAMES-1: distinct clear colour, the triangle confined to a moving 128x128 viewport */
    for (i = 1; i < FRAMES; i++) {
        unsigned r = (30 + 31 * i) & 255, g = 220 - 23 * i, b = (10 + 37 * i) & 255, want = (b << 16) | (g << 8) | r, tri = 0, out;
        float clear[4] = { r / 255.0f, g / 255.0f, b / 255.0f, 1.0f };
        D3D11_VIEWPORT vp = { (float)(8 * i), (float)(8 * i), 128, 128, 0, 1 };
        int seen = 0;
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
        if (draw) {
            ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
            ID3D11DeviceContext_Draw(ctx, 3, 0);
        }
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)rt);
        hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr)) { printf("D3D11_RESULT FAIL Map frame %d hr=0x%08lx\n", i, (unsigned long)hr); return 1; }
        out = ((unsigned *)((char *)m.pData + 250 * m.RowPitch))[250] & 0xffffff;
        if (draw) tri = ((unsigned *)((char *)m.pData + (8 * i + 64) * m.RowPitch))[8 * i + 64] & 0xffffff;
        hashes[i] = hash_image((const unsigned char *)m.pData, m.RowPitch);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
        for (j = 0; j < i; j++) if (hashes[j] == hashes[i]) seen = 1;
        if (!seen) distinct++;
        if (out != want || (draw && tri != 0x00ff00)) fail = 1;
        printf("D3D11 frame %d: triangle=%06x clear=%06x(want %06x) hash=%016llx\n", i, tri, out, want, hashes[i]);
    }
    if (distinct != FRAMES) fail = 1;
    printf("D3D11_RESULT %s mode=%s pixel0=%06x pixel128=%06x frames=%d distinct=%d adapter=%s\n", fail ? "FAIL" : "PASS", draw ? "draw" : "clear-only", c0, c1, FRAMES, distinct, adapter);
    return fail;
}
