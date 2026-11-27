/* d3d12_bench.c - windowed Direct3D 12 presentation benchmark (mingw-w64): default HARDWARE adapter (vkd3d-proton on Vulkan under Wine), a 1280x720 window, a flip-model DXGI swap chain
 * (2 buffers, Present(0, 0)), a full-screen-triangle pixel shader that iterates a Mandelbrot zoom (shaders compiled at run time with d3dcompiler_47) driven by a root constant (the frame
 * number), one frame in flight (fence wait per frame).  Runs SECONDS seconds (argv[1], default 20) and prints
 *   "D3D12 adapter: <DXGI description>"  and  "D3D12_BENCH frames=<n> seconds=<s> fps=<f> adapter=<name>"  or  "D3D12_BENCH FAIL <why>".
 * Build: x86_64-w64-mingw32-gcc -O2 d3d12_bench.c -o d3d12_bench.exe -ld3d12 -ldxgi -ldxguid -luser32 */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 1280
#define H 720
#define NB 2

static const char *vs_src =
    "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
static const char *ps_src =
    "cbuffer c : register(b0) { uint frame; };\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "  float t = frame * 0.02; float zoom = 1.5 + 1.2 * sin(t * 0.3);\n"
    "  float2 c = float2(-0.745, 0.113) + (pos.xy / float2(1280, 720) - 0.5) * float2(1.78, 1.0) / (zoom * zoom);\n"
    "  float2 z = float2(0, 0); int i = 0;\n"
    "  for (; i < 64; i++) { z = float2(z.x * z.x - z.y * z.y, 2 * z.x * z.y) + c; if (dot(z, z) > 4) break; }\n"
    "  float v = i / 64.0; return float4(v, v * v, sqrt(v), 1); }";

typedef HRESULT (WINAPI *pD3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

#define DIE(...) do { printf("D3D12_BENCH FAIL "); printf(__VA_ARGS__); printf("\n"); fflush(stdout); return 1; } while (0)
#define CHECK(call, what) do { HRESULT hr_ = (call); if (FAILED(hr_)) DIE("%s hr=0x%08lx", what, (unsigned long)hr_); } while (0)

static int compile(pD3DCompile comp, const char *src, const char *target, ID3DBlob **out)
{
    ID3DBlob *err = NULL;
    HRESULT hr = comp(src, strlen(src), NULL, NULL, NULL, "main", target, 0, 0, out, &err);
    if (FAILED(hr)) {
        printf("D3D12: D3DCompile(%s) hr=0x%08lx %s\n", target, (unsigned long)hr, err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        return 0;
    }
    return 1;
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b;
    memset(&b, 0, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    HMODULE d3dc = LoadLibraryA("d3dcompiler_47.dll");
    pD3DCompile comp = d3dc ? (pD3DCompile)GetProcAddress(d3dc, "D3DCompile") : NULL;
    ID3DBlob *vs = NULL, *ps = NULL, *sig = NULL, *sigerr = NULL;
    IDXGIFactory4 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    ID3D12Device *dev = NULL;
    ID3D12CommandQueue *queue = NULL;
    IDXGISwapChain3 *swap = NULL;
    ID3D12DescriptorHeap *rtvheap = NULL;
    ID3D12Resource *bb[NB];
    ID3D12CommandAllocator *alloc = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12RootSignature *root = NULL;
    ID3D12PipelineState *pso = NULL;
    ID3D12Fence *fence = NULL;
    HANDLE ev;
    UINT64 fv = 0;
    UINT rtv_size, frames = 0, i;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    char name[128] = "?";
    DXGI_ADAPTER_DESC1 ad;
    HWND hwnd;
    MSG msg;
    DWORD t0, now;

    if (!comp || !compile(comp, vs_src, "vs_5_0", &vs) || !compile(comp, ps_src, "ps_5_0", &ps))
        DIE("shader compile");
    hwnd = CreateWindowA("static", "d3d12 bench", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, W, H, NULL, NULL, NULL, NULL);
    if (!hwnd)
        DIE("CreateWindow");
    CHECK(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory), "CreateDXGIFactory1");
    CHECK(IDXGIFactory4_EnumAdapters1(factory, 0, &adapter), "EnumAdapters1");
    IDXGIAdapter1_GetDesc1(adapter, &ad);
    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), NULL, NULL);
    printf("D3D12 adapter: %s\n", name);
    CHECK(D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev), "D3D12CreateDevice");
    {
        D3D12_COMMAND_QUEUE_DESC qd;
        memset(&qd, 0, sizeof(qd));
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue), "CreateCommandQueue");
    }
    {
        DXGI_SWAP_CHAIN_DESC1 sd;
        IDXGISwapChain1 *sc1 = NULL;
        memset(&sd, 0, sizeof(sd));
        sd.Width = W;
        sd.Height = H;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = NB;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        CHECK(IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)queue, hwnd, &sd, NULL, NULL, &sc1), "CreateSwapChainForHwnd");
        CHECK(IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&swap), "QueryInterface(SwapChain3)");
    }
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd;
        memset(&hd, 0, sizeof(hd));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = NB;
        CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtvheap), "CreateDescriptorHeap");
    }
    rtv_size = ID3D12Device_GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtvheap);
    for (i = 0; i < NB; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtv;
        h.ptr += (SIZE_T)i * rtv_size;
        CHECK(IDXGISwapChain3_GetBuffer(swap, i, &IID_ID3D12Resource, (void **)&bb[i]), "GetBuffer");
        ID3D12Device_CreateRenderTargetView(dev, bb[i], NULL, h);
    }
    {
        D3D12_ROOT_PARAMETER rp;
        D3D12_ROOT_SIGNATURE_DESC rd;
        memset(&rp, 0, sizeof(rp));
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp.Constants.Num32BitValues = 1;
        rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        memset(&rd, 0, sizeof(rd));
        rd.NumParameters = 1;
        rd.pParameters = &rp;
        CHECK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &sigerr), "SerializeRootSignature");
        CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(sig), ID3D10Blob_GetBufferSize(sig), &IID_ID3D12RootSignature, (void **)&root), "CreateRootSignature");
    }
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
        memset(&pd, 0, sizeof(pd));
        pd.pRootSignature = root;
        pd.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
        pd.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
        pd.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
        pd.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        CHECK(ID3D12Device_CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&pso), "CreateGraphicsPipelineState");
    }
    CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc), "CreateCommandAllocator");
    CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list), "CreateCommandList");
    ID3D12GraphicsCommandList_Close(list);
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence), "CreateFence");
    ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    t0 = GetTickCount();
    for (;;) {
        UINT idx;
        D3D12_VIEWPORT vp = { 0, 0, W, H, 0, 1 };
        D3D12_RECT sc = { 0, 0, W, H };
        D3D12_RESOURCE_BARRIER b;
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtv;
        ID3D12CommandList *lists[1];

        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageA(&msg);
        now = GetTickCount();
        if ((int)(now - t0) >= seconds * 1000)
            break;
        idx = IDXGISwapChain3_GetCurrentBackBufferIndex(swap);
        h.ptr += (SIZE_T)idx * rtv_size;
        CHECK(ID3D12CommandAllocator_Reset(alloc), "allocator reset");
        CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, pso), "list reset");
        b = transition(bb[idx], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, root);
        ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstant(list, 0, frames, 0);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &h, FALSE, NULL);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
        b = transition(bb[idx], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
        CHECK(ID3D12GraphicsCommandList_Close(list), "list close");
        lists[0] = (ID3D12CommandList *)list;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
        CHECK(IDXGISwapChain3_Present(swap, 0, 0), "Present");
        CHECK(ID3D12CommandQueue_Signal(queue, fence, ++fv), "Signal");
        if (ID3D12Fence_GetCompletedValue(fence) < fv) {
            ID3D12Fence_SetEventOnCompletion(fence, fv, ev);
            WaitForSingleObject(ev, 60000);
        }
        frames++;
    }
    printf("D3D12_BENCH frames=%u seconds=%.1f fps=%.2f adapter=%s\n", frames, (now - t0) / 1000.0, frames * 1000.0 / (now - t0), name);
    fflush(stdout);
    return 0;
}
