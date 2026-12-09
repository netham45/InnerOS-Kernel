/* d3d12_test.c - Direct3D 12 smoke test (mingw-w64): default HARDWARE adapter (vkd3d-proton on Vulkan under Wine), feature level 11_0, direct queue + allocator + list + fence,
 * a 256x256 RGBA8 render-target texture (committed, DEFAULT heap, RTV from a descriptor heap), an empty root signature and a graphics PSO whose SV_VertexID full-screen triangle
 * (no vertex buffer; shaders compiled at run time with d3dcompiler_47) is confined by viewport+scissor to a 128x128 quarter that moves every frame.  Eight frames: frame i clears to
 * a distinct colour, draws the green triangle at (8i,8i), copies the target into a READBACK buffer (CopyTextureRegion), waits on the fence, maps it and checks the triangle pixel
 * (green) and a pixel outside the quarter (the frame's clear colour); a 64-bit FNV-1a hash of the whole image is kept per frame and every frame must differ.
 * Prints "D3D12 adapter: <DXGI description> ..." and "D3D12_RESULT PASS frames=8 distinct=8 adapter=<name>" or "D3D12_RESULT FAIL <why>".
 * Build: x86_64-w64-mingw32-gcc -O2 d3d12_test.c -o d3d12_test.exe -ld3d12 -ldxgi -ldxguid */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>

#define FRAMES 8
#define W 256
#define H 256
#define QUARTER 128

static const char *vs_src =
    "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
static const char *ps_src = "float4 main() : SV_Target { return float4(0, 1, 0, 1); }";

typedef HRESULT (WINAPI *pD3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

#define DIE(...) do { printf("D3D12_RESULT FAIL "); printf(__VA_ARGS__); printf("\n"); fflush(stdout); return 1; } while (0)
#define CHECK(call, what) do { HRESULT hr_ = (call); if (FAILED(hr_)) DIE("%s hr=0x%08lx", what, (unsigned long)hr_); } while (0)

static UINT64 fnv1a(const unsigned char *p, size_t n, UINT64 h)
{
    while (n--) { h ^= *p++; h *= 0x100000001b3ULL; }
    return h;
}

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

static void print_caps(ID3D12Device *dev)
{
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1, (D3D_FEATURE_LEVEL)0xc200
    };
    static const char *names[] = {"11_0", "11_1", "12_0", "12_1", "12_2"};
    D3D12_FEATURE_DATA_FEATURE_LEVELS fl;
    D3D12_FEATURE_DATA_SHADER_MODEL sm;
    D3D12_FEATURE_DATA_D3D12_OPTIONS opt;
    HRESULT hr;
    unsigned i, j;
    /* No public vkd3d-proton version query is available through D3D12. */
    printf("D3D12 vkd3d-proton version: unavailable (no public query)\n");
    for (i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
        ID3D12Device *probe = NULL;
        hr = D3D12CreateDevice(NULL, levels[i], &IID_ID3D12Device, (void **)&probe);
        printf("D3D12CreateDevice feature_level=%s hr=0x%08lx\n", names[i], (unsigned long)hr);
        if (probe) ID3D12Device_Release(probe);
    }
    if (!dev) {
        puts("D3D12 caps unavailable: D3D12CreateDevice(11_0) failed");
        fflush(stdout);
        return;
    }
    fl.NumFeatureLevels = sizeof(levels) / sizeof(levels[0]);
    fl.pFeatureLevelsRequested = levels;
    hr = ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl));
    printf("D3D12 max_feature_level=0x%04x hr=0x%08lx\n",
           SUCCEEDED(hr) ? fl.MaxSupportedFeatureLevel : 0, (unsigned long)hr);
    for (i = 0x68; i >= 0x50; i--) {
        sm.HighestShaderModel = (D3D_SHADER_MODEL)i;
        hr = ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
        if (SUCCEEDED(hr)) break;
    }
    printf("D3D12 highest_shader_model=0x%02x hr=0x%08lx\n",
           SUCCEEDED(hr) ? sm.HighestShaderModel : 0, (unsigned long)hr);
    memset(&opt, 0, sizeof(opt));
    hr = ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS, &opt, sizeof(opt));
    printf("D3D12 tiled_resources_tier=%u resource_binding_tier=%u options_hr=0x%08lx\n",
           SUCCEEDED(hr) ? opt.TiledResourcesTier : 0,
           SUCCEEDED(hr) ? opt.ResourceBindingTier : 0, (unsigned long)hr);
    for (i = 0; i <= 5; i++) {
        /* This MinGW SDK defines OPTIONS structures through OPTIONS5. Print all
         * fields as numbered 32-bit words to retain the remaining caps. */
        static const D3D12_FEATURE feature[] = {
            D3D12_FEATURE_D3D12_OPTIONS, D3D12_FEATURE_D3D12_OPTIONS1,
            D3D12_FEATURE_D3D12_OPTIONS2, D3D12_FEATURE_D3D12_OPTIONS3,
            D3D12_FEATURE_D3D12_OPTIONS4, D3D12_FEATURE_D3D12_OPTIONS5
        };
        static const unsigned sizes[] = {
            sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS), sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS1),
            sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS2), sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS3),
            sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS4), sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS5)
        };
        UINT words[sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS) / sizeof(UINT)] = {0};
        hr = ID3D12Device_CheckFeatureSupport(dev, feature[i], words, sizes[i]);
        printf("D3D12_OPTIONS%u hr=0x%08lx", i, (unsigned long)hr);
        if (SUCCEEDED(hr))
            for (j = 0; j < sizes[i] / sizeof(UINT); j++) printf(" field%u=0x%08x", j, words[j]);
        putchar('\n');
    }
    fflush(stdout);
}

int main(void)
{
    ID3D12Device *dev = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *alloc = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12Fence *fence = NULL;
    ID3D12Resource *rt = NULL, *rb = NULL;
    ID3D12DescriptorHeap *rtvheap = NULL;
    ID3D12RootSignature *rs = NULL;
    ID3D12PipelineState *pso = NULL;
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;
    DXGI_ADAPTER_DESC1 adesc;
    char adapter[256] = "unknown";
    D3D12_COMMAND_QUEUE_DESC qd;
    D3D12_HEAP_PROPERTIES hp;
    D3D12_RESOURCE_DESC rd, bd;
    D3D12_ROOT_SIGNATURE_DESC rsd;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    ID3DBlob *vb = NULL, *pb = NULL, *rsb = NULL, *rse = NULL;
    HMODULE dc;
    pD3DCompile comp;
    HANDLE ev;
    UINT rows;
    UINT64 rowsize, total, fv = 0, hashes[FRAMES];
    int i, j, distinct = 0, fail = 0;
    LUID dluid;
    int luid_match = -1;

    if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac)) && SUCCEEDED(IDXGIFactory1_EnumAdapters1(fac, 0, &ad)) && SUCCEEDED(IDXGIAdapter1_GetDesc1(ad, &adesc))) {
        snprintf(adapter, sizeof(adapter), "%ls", adesc.Description);
        for (j = 0; adapter[j]; j++) if (adapter[j] == ' ') adapter[j] = '_';
        printf("D3D12 adapter: %ls vendor=0x%04x device=0x%04x flags=0x%x\n", adesc.Description, adesc.VendorId, adesc.DeviceId, (unsigned)adesc.Flags);
    } else
        puts("D3D12 adapter: (DXGI enumeration failed)");
    {
        HRESULT create_hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev);
        print_caps(dev);
        if (FAILED(create_hr)) DIE("D3D12CreateDevice hr=0x%08lx", (unsigned long)create_hr);
    }
    if (ad) { dluid = ID3D12Device_GetAdapterLuid(dev); luid_match = dluid.LowPart == adesc.AdapterLuid.LowPart && dluid.HighPart == adesc.AdapterLuid.HighPart; }
    printf("D3D12 device created, device luid matches DXGI adapter 0: %d\n", luid_match);
    fflush(stdout);

    memset(&qd, 0, sizeof(qd)); qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&queue), "CreateCommandQueue");
    CHECK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc), "CreateCommandAllocator");
    CHECK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&list), "CreateCommandList");
    ID3D12GraphicsCommandList_Close(list);
    CHECK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence), "CreateFence");
    ev = CreateEventA(NULL, FALSE, FALSE, NULL);

    memset(&hp, 0, sizeof(hp)); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    memset(&rd, 0, sizeof(rd));
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = W; rd.Height = H; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&rt), "CreateCommittedResource(rt)");
    memset(&hd, 0, sizeof(hd)); hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    CHECK(ID3D12Device_CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtvheap), "CreateDescriptorHeap");
    rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtvheap);
    ID3D12Device_CreateRenderTargetView(dev, rt, NULL, rtv);

    ID3D12Device_GetCopyableFootprints(dev, &rd, 0, 1, 0, &fp, &rows, &rowsize, &total);
    if (fp.Footprint.RowPitch % 256 || fp.Footprint.RowPitch < W * 4) DIE("unexpected readback row pitch %u", (unsigned)fp.Footprint.RowPitch);
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    memset(&bd, 0, sizeof(bd));
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&rb), "CreateCommittedResource(readback)");

    memset(&rsd, 0, sizeof(rsd));
    CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &rse), "D3D12SerializeRootSignature");
    CHECK(ID3D12Device_CreateRootSignature(dev, 0, ID3D10Blob_GetBufferPointer(rsb), ID3D10Blob_GetBufferSize(rsb), &IID_ID3D12RootSignature, (void **)&rs), "CreateRootSignature");

    dc = LoadLibraryA("d3dcompiler_47.dll");
    comp = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!comp) DIE("d3dcompiler_47.dll D3DCompile unavailable");
    if (!compile(comp, vs_src, "vs_5_0", &vb) || !compile(comp, ps_src, "ps_5_0", &pb)) DIE("shader compile");
    memset(&pd, 0, sizeof(pd));
    pd.pRootSignature = rs;
    pd.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vb); pd.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vb);
    pd.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(pb); pd.PS.BytecodeLength = ID3D10Blob_GetBufferSize(pb);
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xffffffffu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.SampleDesc.Count = 1;
    CHECK(ID3D12Device_CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&pso), "CreateGraphicsPipelineState");

    for (i = 0; i < FRAMES; i++) {
        unsigned r = (30 + 31 * i) & 255, g = 220 - 23 * i, b = (10 + 37 * i) & 255;
        float clear[4] = { r / 255.0f, g / 255.0f, b / 255.0f, 1.0f };
        unsigned want_clear = (b << 16) | (g << 8) | r, x0 = 8 * i, y0 = 8 * i, tri, out;
        D3D12_VIEWPORT vp = { (float)x0, (float)y0, QUARTER, QUARTER, 0.0f, 1.0f };
        D3D12_RECT sc = { (LONG)x0, (LONG)y0, (LONG)(x0 + QUARTER), (LONG)(y0 + QUARTER) };
        D3D12_TEXTURE_COPY_LOCATION dst, src;
        D3D12_RESOURCE_BARRIER bar;
        ID3D12CommandList *lists[1];
        D3D12_RANGE rr = { 0, (SIZE_T)total }, wr = { 0, 0 };
        unsigned char *map = NULL;
        UINT64 h = 0xcbf29ce484222325ULL;
        int y, seen = 0;

        CHECK(ID3D12CommandAllocator_Reset(alloc), "allocator Reset");
        CHECK(ID3D12GraphicsCommandList_Reset(list, alloc, pso), "list Reset");
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, rs);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, clear, 0, NULL);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
        bar = transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &bar);
        memset(&dst, 0, sizeof(dst)); memset(&src, 0, sizeof(src));
        dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
        src.pResource = rt; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
        bar = transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &bar);
        CHECK(ID3D12GraphicsCommandList_Close(list), "list Close");
        lists[0] = (ID3D12CommandList *)list;
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
        fv++;
        CHECK(ID3D12CommandQueue_Signal(queue, fence, fv), "Signal");
        if (ID3D12Fence_GetCompletedValue(fence) < fv) {
            CHECK(ID3D12Fence_SetEventOnCompletion(fence, fv, ev), "SetEventOnCompletion");
            if (WaitForSingleObject(ev, 60000) != WAIT_OBJECT_0) DIE("frame %d fence wait timed out", i);
        }
        CHECK(ID3D12Resource_Map(rb, 0, &rr, (void **)&map), "Map readback");
        tri = *(unsigned *)(map + (y0 + QUARTER / 2) * fp.Footprint.RowPitch + (x0 + QUARTER / 2) * 4) & 0xffffff;
        out = *(unsigned *)(map + 250 * fp.Footprint.RowPitch + 250 * 4) & 0xffffff;
        for (y = 0; y < H; y++) h = fnv1a(map + (size_t)y * fp.Footprint.RowPitch, W * 4, h);
        ID3D12Resource_Unmap(rb, 0, &wr);
        hashes[i] = h;
        for (j = 0; j < i; j++) if (hashes[j] == h) seen = 1;
        if (!seen) distinct++;
        if (tri != 0x00ff00 || out != want_clear) fail = 1;
        printf("D3D12 frame %d: triangle=%06x(want 00ff00) clear=%06x(want %06x) hash=%016llx\n", i, tri, out, want_clear, (unsigned long long)h);
        fflush(stdout);
    }
    if (distinct != FRAMES) fail = 1;
    printf("D3D12_RESULT %s frames=%d distinct=%d adapter=%s luid_match=%d\n", fail ? "FAIL" : "PASS", FRAMES, distinct, adapter, luid_match);
    fflush(stdout);
    return fail ? 1 : 0;
}
