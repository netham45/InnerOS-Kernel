/* What Borderlands 4 and Shadow of the Tomb Raider do with Direct3D 12 when they start, through Proton's own vkd3d-proton: device and swapchain, a heap of a million
 * descriptors that is written and copied into, memory only the GPU writes and memory the CPU writes, a depth buffer the way Tomb Raider asks for it, pipelines
 * built by eight threads, then frames over the whole screen.  The screen's picture is read back every 50 frames and compared.
 *
 * Told that the GPU doesn't share the CPU's memory (UMA 0), it copies what it writes for each frame into the GPU's memory, as Tomb Raider does.  COPIES_FILE is where
 * vm/copy_count.c counts all copies between buffers, vkd3d-proton's own included.
 *
 *   Borderlands4.exe STOP_FILE COPIES_FILE       (vkd3d-proton has settings for the games, by this name)
 *
 * JSON lines: "device", "ready" (the frames begin), "error", "done".  Exit status 0: everything was right. */
#include "common.h"
#include <d3d12.h>
#include <dxgi1_4.h>

#define FRAMES 300u
#define CHECK_EVERY 50u
#define BUFFERS 3u
#define TEXTURE 64u
#define DESCRIPTORS 1000000u
#define POOLS 48u                       /* of 32 MiB: what only the GPU writes */
#define POOL_BYTES (32u << 20)
#define WRITTEN 256u                    /* bytes of a constant buffer */

static ID3D12Device *device;
static ID3D12CommandQueue *queue;
static ID3D12GraphicsCommandList *list;
static ID3D12CommandAllocator *allocators[BUFFERS];
static ID3D12Fence *fence;
static HANDLE fence_event;
static UINT64 fence_value, frame_value[BUFFERS];
static ID3D12RootSignature *layout;
static ID3D12PipelineState *pipelines[CELLS], *hidden, *fill, *enlarge;
static ID3D12DescriptorHeap *visible, *prepared;
static UINT step;
static double slowest_pipeline;

static D3D12_RESOURCE_DESC buffer_of(UINT64 bytes, D3D12_RESOURCE_FLAGS flags)
{
    return (D3D12_RESOURCE_DESC){.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
                                 .SampleDesc = {1, 0}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = flags};
}

static D3D12_RESOURCE_DESC texture_of(unsigned width, unsigned height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
{
    return (D3D12_RESOURCE_DESC){.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height, .DepthOrArraySize = 1, .MipLevels = 1,
                                 .Format = format, .SampleDesc = {1, 0}, .Flags = flags};
}

static ID3D12Resource *made(D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state, const char *what)
{
    const D3D12_HEAP_PROPERTIES heap = {.Type = type};
    ID3D12Resource *resource;

    need(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, desc, state, NULL, &IID_ID3D12Resource, (void **)&resource), what);
    return resource;
}

static void change(ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    const D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                                            .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to}};

    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

static void wait_until(UINT64 value)
{
    if (ID3D12Fence_GetCompletedValue(fence) >= value)
        return;
    need(ID3D12Fence_SetEventOnCompletion(fence, value, fence_event), "SetEventOnCompletion");
    if (WaitForSingleObject(fence_event, 30000) != WAIT_OBJECT_0)
        fail("the GPU did not finish within 30 s", ID3D12Device_GetDeviceRemovedReason(device));
}

static UINT64 submit(void)
{
    need(ID3D12GraphicsCommandList_Close(list), "Close");
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList *const *)&list);
    need(ID3D12CommandQueue_Signal(queue, fence, ++fence_value), "Signal");
    return fence_value;
}

static void begin(unsigned n)
{
    need(ID3D12CommandAllocator_Reset(allocators[n]), "the allocator's Reset");
    need(ID3D12GraphicsCommandList_Reset(list, allocators[n], NULL), "the list's Reset");
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_place(ID3D12DescriptorHeap *heap, UINT n)
{
    D3D12_CPU_DESCRIPTOR_HANDLE at = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);

    at.ptr += (SIZE_T)n * step;
    return at;
}

static D3D12_GPU_DESCRIPTOR_HANDLE gpu_place(UINT n)
{
    D3D12_GPU_DESCRIPTOR_HANDLE at = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(visible);

    at.ptr += (UINT64)n * step;
    return at;
}

static ID3D12DescriptorHeap *descriptors(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, D3D12_DESCRIPTOR_HEAP_FLAGS flags)
{
    const D3D12_DESCRIPTOR_HEAP_DESC desc = {.Type = type, .NumDescriptors = count, .Flags = flags};
    ID3D12DescriptorHeap *heap;

    need(ID3D12Device_CreateDescriptorHeap(device, &desc, &IID_ID3D12DescriptorHeap, (void **)&heap), "a descriptor heap");
    return heap;
}

static ID3D12PipelineState *graphics(const char *source, unsigned number, DXGI_FORMAT depth)
{
    ID3DBlob *vs = compile(vertex_shader, "vs_5_0", 0), *ps = compile(source, "ps_5_0", number);
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {
        .pRootSignature = layout, .VS = {ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs)}, .PS = {ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps)},
        .BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL, .SampleMask = ~0u,
        .RasterizerState = {.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE, .DepthClipEnable = TRUE},
        .DepthStencilState = {.DepthEnable = depth != DXGI_FORMAT_UNKNOWN, .DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL, .DepthFunc = D3D12_COMPARISON_FUNC_LESS},
        .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, .NumRenderTargets = 1, .RTVFormats = {DXGI_FORMAT_R8G8B8A8_UNORM}, .DSVFormat = depth, .SampleDesc = {1, 0}};
    ID3D12PipelineState *pipeline;
    const double start = now();

    need(ID3D12Device_CreateGraphicsPipelineState(device, &desc, &IID_ID3D12PipelineState, (void **)&pipeline), "a pipeline");
    if (now() - start > slowest_pipeline)
        slowest_pipeline = now() - start;
    ID3D10Blob_Release(vs);
    ID3D10Blob_Release(ps);
    return pipeline;
}

static void build(unsigned n)
{
    pipelines[n] = graphics(pixel_shader, n, DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
}

/* The number vm/copy_count.c has so far. */
static UINT64 copies(const char *path)
{
    UINT64 n;
    FILE *f = fopen(path, "rb");

    if (!f || fread(&n, sizeof(n), 1, f) != 1)
        fail("the count of copies", E_FAIL);
    fclose(f);
    return n;
}

/* b0: two root constants, b1: a constant buffer by address, tables for t0-t1 and for u0. */
static void make_layout(void)
{
    const D3D12_DESCRIPTOR_RANGE seen = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, stored = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    const D3D12_ROOT_PARAMETER parameters[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, 2}}, {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, .Descriptor = {1, 0}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &seen}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, &stored}}};
    const D3D12_ROOT_SIGNATURE_DESC desc = {.NumParameters = 4, .pParameters = parameters};
    ID3DBlob *blob, *errors;

    need(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "the root signature's text");
    need(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&layout), "the root signature");
}

int main(int argc, char **argv)
{
    unsigned width, height, frame, wrong = 0, checked = 0;
    UINT64 copied = 0;
    IDXGIFactory4 *factory;
    IDXGIAdapter1 *adapter;
    IDXGISwapChain1 *first;
    IDXGISwapChain3 *swapchain;
    DXGI_ADAPTER_DESC1 card;
    HWND window;

    if (argc != 3)
        return 2;
    stop_file = argv[1];
    began = now();
    need(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory), "CreateDXGIFactory1");
    need(IDXGIFactory4_EnumAdapters1(factory, 0, &adapter), "EnumAdapters1");
    IDXGIAdapter1_GetDesc1(adapter, &card);
    /* the games ask for 12_0, which the software driver under the test bed doesn't have */
    need(D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device), "D3D12CreateDevice");
    D3D12_FEATURE_DATA_ARCHITECTURE memory = {0};
    need(ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_ARCHITECTURE, &memory, sizeof(memory)), "CheckFeatureSupport");
    say("{\"device\": \"%ls\", \"video_mib\": %u, \"uma\": %d, \"coherent\": %d}", card.Description, (unsigned)(card.DedicatedVideoMemory >> 20), memory.UMA, memory.CacheCoherentUMA);

    const D3D12_COMMAND_QUEUE_DESC direct = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    need(ID3D12Device_CreateCommandQueue(device, &direct, &IID_ID3D12CommandQueue, (void **)&queue), "CreateCommandQueue");
    for (unsigned i = 0; i < BUFFERS; i++)
        need(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&allocators[i]), "CreateCommandAllocator");
    need(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0], NULL, &IID_ID3D12GraphicsCommandList, (void **)&list), "CreateCommandList");
    need(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence), "CreateFence");
    fence_event = CreateEventA(NULL, FALSE, FALSE, NULL);

    window = open_window("Direct3D 12", &width, &height);
    const DXGI_SWAP_CHAIN_DESC1 chain = {.Width = width, .Height = height, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                         .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = BUFFERS, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
                                         .Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH};
    need(IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)queue, window, &chain, NULL, NULL, &first), "CreateSwapChainForHwnd");
    need(IDXGISwapChain1_QueryInterface(first, &IID_IDXGISwapChain3, (void **)&swapchain), "IDXGISwapChain3");
    need(IDXGISwapChain3_SetFullscreenState(swapchain, TRUE, NULL), "SetFullscreenState");
    need(IDXGISwapChain3_ResizeBuffers(swapchain, BUFFERS, width, height, chain.Format, chain.Flags), "ResizeBuffers");

    /* the descriptors: made in a heap the GPU does not see, copied from there into the big one */
    step = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    visible = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, DESCRIPTORS, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
    prepared = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, CELLS * 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
    ID3D12DescriptorHeap *targets = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, BUFFERS + 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
    ID3D12DescriptorHeap *depths = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
    const UINT target_step = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE target[BUFFERS + 1], depth_view = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(depths);
    ID3D12Resource *screen[BUFFERS];
    for (unsigned i = 0; i <= BUFFERS; i++) {
        target[i] = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(targets);
        target[i].ptr += (SIZE_T)i * target_step;
        if (i < BUFFERS) {
            need(IDXGISwapChain3_GetBuffer(swapchain, i, &IID_ID3D12Resource, (void **)&screen[i]), "the swapchain's image");
            ID3D12Device_CreateRenderTargetView(device, screen[i], NULL, target[i]);
        }
    }

    /* what only the GPU writes; Tomb Raider's depth buffer lies in memory the CPU can write to if the caches are said to cover it */
    const D3D12_RESOURCE_DESC picture_desc = texture_of(width / 2, height / 2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ID3D12Resource *picture = made(D3D12_HEAP_TYPE_DEFAULT, &picture_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, "the picture");
    ID3D12Device_CreateRenderTargetView(device, picture, NULL, target[BUFFERS]);
    const D3D12_RESOURCE_DESC depth_desc = texture_of(width / 2, height / 2, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const D3D12_HEAP_PROPERTIES depth_memory = memory.CacheCoherentUMA
        ? (D3D12_HEAP_PROPERTIES){.Type = D3D12_HEAP_TYPE_CUSTOM, .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, .MemoryPoolPreference = D3D12_MEMORY_POOL_L0}
        : (D3D12_HEAP_PROPERTIES){.Type = D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_CLEAR_VALUE depth_clear = {.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT, .DepthStencil = {1, 0}};
    ID3D12Resource *depth;
    need(ID3D12Device_CreateCommittedResource(device, &depth_memory, D3D12_HEAP_FLAG_NONE, &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear, &IID_ID3D12Resource,
                                              (void **)&depth), "the depth buffer");
    const D3D12_DEPTH_STENCIL_VIEW_DESC depth_view_desc = {.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT, .ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D};
    ID3D12Device_CreateDepthStencilView(device, depth, &depth_view_desc, depth_view);
    say("{\"depth_buffer\": true}");
    const D3D12_RESOURCE_DESC filled_desc = buffer_of(CELLS * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *filled = made(D3D12_HEAP_TYPE_DEFAULT, &filled_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "the GPU's buffer");
    const D3D12_HEAP_DESC pool_desc = {.SizeInBytes = POOL_BYTES, .Properties = {.Type = D3D12_HEAP_TYPE_DEFAULT}, .Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    const D3D12_RESOURCE_DESC pool_buffer = buffer_of(POOL_BYTES, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource *pool[POOLS];
    for (unsigned i = 0; i < POOLS; i++) {
        ID3D12Heap *heap;
        need(ID3D12Device_CreateHeap(device, &pool_desc, &IID_ID3D12Heap, (void **)&heap), "a heap of 32 MiB");
        need(ID3D12Device_CreatePlacedResource(device, heap, 0, &pool_buffer, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&pool[i]), "a buffer in a heap");
    }

    /* what the CPU writes: the textures' content, and constants for each frame */
    const UINT row = (TEXTURE * 4 + 255) & ~255u, texture_bytes = row * TEXTURE;
    const D3D12_RESOURCE_DESC upload_desc = buffer_of((UINT64)texture_bytes * CELLS, D3D12_RESOURCE_FLAG_NONE), written_desc = buffer_of(WRITTEN * CELLS * BUFFERS, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource *upload = made(D3D12_HEAP_TYPE_UPLOAD, &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ, "the upload buffer");
    ID3D12Resource *written = made(D3D12_HEAP_TYPE_UPLOAD, &written_desc, D3D12_RESOURCE_STATE_GENERIC_READ, "the constants"), *read = written;
    if (!memory.UMA)
        read = made(D3D12_HEAP_TYPE_DEFAULT, &written_desc, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, "the constants' second buffer");
    const UINT64 back_row = ((UINT64)width * 4 + 255) & ~(UINT64)255;
    const D3D12_RESOURCE_DESC back_desc = buffer_of(back_row * height, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource *back = made(D3D12_HEAP_TYPE_READBACK, &back_desc, D3D12_RESOURCE_STATE_COPY_DEST, "the buffer to read back");
    unsigned char *texels, *constants;
    need(ID3D12Resource_Map(upload, 0, NULL, (void **)&texels), "Map");
    need(ID3D12Resource_Map(written, 0, NULL, (void **)&constants), "Map");

    make_layout();
    const double building = now();
    side_by_side(CELLS, build);
    hidden = graphics(pixel_shader, 200, DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
    enlarge = graphics(enlarge_shader, 0, DXGI_FORMAT_UNKNOWN);
    ID3DBlob *cs = compile(compute_shader, "cs_5_0", 0);
    const D3D12_COMPUTE_PIPELINE_STATE_DESC fill_desc = {.pRootSignature = layout, .CS = {ID3D10Blob_GetBufferPointer(cs), ID3D10Blob_GetBufferSize(cs)}};
    need(ID3D12Device_CreateComputePipelineState(device, &fill_desc, &IID_ID3D12PipelineState, (void **)&fill), "the compute pipeline");
    const double built = now() - building;

    /* the copies into the GPU's memory */
    const D3D12_SHADER_RESOURCE_VIEW_DESC raw = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D12_SRV_DIMENSION_BUFFER, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                                 .Buffer = {.NumElements = CELLS, .Flags = D3D12_BUFFER_SRV_FLAG_RAW}};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC stored = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D12_UAV_DIMENSION_BUFFER, .Buffer = {.NumElements = CELLS, .Flags = D3D12_BUFFER_UAV_FLAG_RAW}};
    const D3D12_RESOURCE_DESC texture_desc = texture_of(TEXTURE, TEXTURE, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
    for (unsigned cell = 0; cell < CELLS; cell++) {
        ID3D12Resource *texture = made(D3D12_HEAP_TYPE_DEFAULT, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST, "a texture");
        for (unsigned y = 0; y < TEXTURE; y++)
            for (unsigned x = 0; x < TEXTURE; x++)
                ((uint32_t *)(texels + (size_t)cell * texture_bytes + y * row))[x] = 0xff000000 | TEXEL(cell, 2) << 16 | TEXEL(cell, 1) << 8 | TEXEL(cell, 0);
        const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
            from = {.pResource = upload, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = {(UINT64)cell * texture_bytes, {texture_desc.Format, TEXTURE, TEXTURE, 1, row}}};
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
        change(texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ID3D12Device_CreateShaderResourceView(device, texture, NULL, cpu_place(prepared, cell * 2));
        ID3D12Device_CreateShaderResourceView(device, filled, &raw, cpu_place(prepared, cell * 2 + 1));
    }
    for (unsigned i = 0; i < POOLS; i++)
        for (unsigned at = 0; at < 4; at++)
            ID3D12GraphicsCommandList_CopyBufferRegion(list, pool[i], (UINT64)at * (POOL_BYTES / 4), upload, (UINT64)((i * 4 + at) % CELLS) * texture_bytes, texture_bytes);
    const UINT last = DESCRIPTORS - 1;                      /* u0, and the picture behind it, at the big heap's end */
    ID3D12Device_CreateUnorderedAccessView(device, filled, NULL, &stored, cpu_place(visible, last));
    ID3D12Device_CreateShaderResourceView(device, picture, NULL, cpu_place(visible, last - 2));
    ID3D12Device_CreateShaderResourceView(device, filled, &raw, cpu_place(visible, last - 1));
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &visible);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, layout);
    ID3D12GraphicsCommandList_SetPipelineState(list, fill);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 3, gpu_place(last));
    ID3D12GraphicsCommandList_Dispatch(list, (CELLS + 15) / 16, 1, 1);
    change(filled, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    wait_until(submit());

    say("{\"ready\": %.1f, \"pipelines\": %u, \"built_s\": %.1f, \"slowest_ms\": %.0f, \"width\": %u, \"height\": %u}", now() - began, CELLS + 3, built, slowest_pipeline * 1000, width, height);
    const double shown = now();
    for (frame = 0; goes_on(frame, FRAMES); frame++) {
        const unsigned n = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);
        const UINT here = frame * CELLS * 2 % (DESCRIPTORS - CELLS * 2 - 8);        /* a new place in the big heap for each frame */
        const int look = frame % CHECK_EVERY == CHECK_EVERY - 1;
        const float black[4] = {0, 0, 0, 1};
        const D3D12_VIEWPORT whole = {0, 0, (float)width, (float)height, 0, 1};
        const D3D12_RECT all = {0, 0, (LONG)width, (LONG)height};

        messages();
        wait_until(frame_value[n]);
        begin(n);
        if (frame == 10)                            /* the first uses of everything are over */
            copied = copies(argv[2]);
        for (unsigned cell = 0; cell < CELLS; cell++)
            *(volatile uint32_t *)(constants + (n * CELLS + cell) * WRITTEN) = FROM_CPU(cell, frame);
        if (!memory.UMA) {
            change(read, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
            ID3D12GraphicsCommandList_CopyBufferRegion(list, read, (UINT64)n * CELLS * WRITTEN, written, (UINT64)n * CELLS * WRITTEN, CELLS * WRITTEN);
            change(read, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        }
        ID3D12Device_CopyDescriptorsSimple(device, CELLS, cpu_place(visible, here), cpu_place(prepared, 0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE to[2] = {cpu_place(visible, here + CELLS), cpu_place(visible, here + CELLS + CELLS / 2)};
        const D3D12_CPU_DESCRIPTOR_HANDLE from = cpu_place(prepared, CELLS);
        const UINT halves[2] = {CELLS / 2, CELLS / 2}, one = CELLS;
        ID3D12Device_CopyDescriptors(device, 2, to, halves, 1, &from, &one, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &visible);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, layout);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &target[BUFFERS], FALSE, &depth_view);
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, target[BUFFERS], black, 0, NULL);
        ID3D12GraphicsCommandList_ClearDepthStencilView(list, depth_view, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, NULL);
        for (unsigned cell = 0; cell < CELLS; cell++) {
            const unsigned x = width / 2 / COLUMNS, y = height / 2 / ROWS, at = (n * CELLS + cell) * WRITTEN;
            const D3D12_VIEWPORT view = {(float)(cell % COLUMNS * x), (float)(cell / COLUMNS * y), (float)x, (float)y, 0, 1};
            const D3D12_RECT cut = {(LONG)view.TopLeftX, (LONG)view.TopLeftY, (LONG)(view.TopLeftX + view.Width), (LONG)(view.TopLeftY + view.Height)};

            ID3D12GraphicsCommandList_RSSetViewports(list, 1, &view);
            ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &cut);
            ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(list, 1, ID3D12Resource_GetGPUVirtualAddress(read) + at);
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 2, gpu_place(here + cell * 2));
            for (unsigned behind = 0; behind < 2; behind++) {               /* the second one is hidden by the first */
                const float z = behind ? 0.75f : 0.25f;
                ID3D12GraphicsCommandList_SetPipelineState(list, behind ? hidden : pipelines[cell]);
                ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 1, &cell, 0);
                ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 1, &z, 1);
                ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
            }
        }
        change(picture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        change(screen[n], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &target[n], FALSE, NULL);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &whole);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &all);
        ID3D12GraphicsCommandList_SetPipelineState(list, enlarge);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 2, gpu_place(last - 2));
        ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
        change(picture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (look) {
            const D3D12_TEXTURE_COPY_LOCATION copy = {.pResource = back, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                                      .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, (UINT)back_row}}},
                shows = {.pResource = screen[n], .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            change(screen[n], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &copy, 0, 0, 0, &shows, NULL);
            change(screen[n], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
        } else
            change(screen[n], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        frame_value[n] = submit();
        need(IDXGISwapChain3_Present(swapchain, 1, 0), "Present");
        if (look) {
            const void *seen;
            wait_until(frame_value[n]);
            need(ID3D12Resource_Map(back, 0, NULL, (void **)&seen), "Map");
            wrong += wrong_cells(seen, back_row, width, height, frame);
            ID3D12Resource_Unmap(back, 0, NULL);
            checked++;
        }
    }
    const double seconds = now() - shown;
    copied = copies(argv[2]) - copied;
    wait_until(fence_value);

    /* what lies in the GPU's memory is still what was copied there */
    begin(0);
    for (unsigned i = 0; i < POOLS; i++) {
        change(pool[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (unsigned at = 0; at < 4; at++)
            ID3D12GraphicsCommandList_CopyBufferRegion(list, back, (i * 4 + at) * 4, pool[i], (UINT64)at * (POOL_BYTES / 4) + (TEXTURE - 1) * row, 4);
    }
    wait_until(submit());
    const uint32_t *kept;
    unsigned lost = 0;
    need(ID3D12Resource_Map(back, 0, NULL, (void **)&kept), "Map");
    for (unsigned i = 0; i < POOLS * 4; i++)
        lost += (kept[i] & 0xff) != TEXEL(i % CELLS, 0);
    need(ID3D12Device_GetDeviceRemovedReason(device), "the device was lost");
    say("{\"done\": true, \"frames\": %u, \"seconds\": %.1f, \"checked\": %u, \"wrong\": %u, \"lost\": %u, \"gpu_mib\": %u, \"buffer_copies\": %llu}", frame, seconds, checked, wrong, lost,
        POOLS * (POOL_BYTES >> 20), copied);
    return wrong || lost;
}
