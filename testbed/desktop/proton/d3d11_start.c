/* A Direct3D 11 game's start and first frames, through Proton's own DXVK: swapchain, textures, a depth buffer, a buffer the GPU fills, constants written anew for every draw,
 * shaders built by eight threads, then frames over the whole screen, compared every 50.  The picture is d3d12_start.c's.
 *
 *   d3d11_start.exe STOP_FILE */
#include "common.h"
#include <d3d11.h>
#include <dxgi1_4.h>

#define FRAMES 200u
#define CHECK_EVERY 50u
#define TEXTURE 64u

static ID3D11Device *device;
static ID3D11PixelShader *shaders[CELLS];

static ID3D11PixelShader *pixels(const char *source, unsigned number)
{
    ID3DBlob *code = compile(source, "ps_5_0", number);
    ID3D11PixelShader *shader;

    need(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), NULL, &shader), "a pixel shader");
    ID3D10Blob_Release(code);
    return shader;
}

static void build(unsigned n) { shaders[n] = pixels(pixel_shader, n); }

static ID3D11Buffer *constants_of(unsigned bytes)
{
    const D3D11_BUFFER_DESC desc = {.ByteWidth = bytes, .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE};
    ID3D11Buffer *buffer;

    need(ID3D11Device_CreateBuffer(device, &desc, NULL, &buffer), "constants");
    return buffer;
}

static void put(ID3D11DeviceContext *context, ID3D11Buffer *buffer, uint32_t first, float second)
{
    D3D11_MAPPED_SUBRESOURCE at;

    need(ID3D11DeviceContext_Map(context, (ID3D11Resource *)buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &at), "Map");
    ((uint32_t *)at.pData)[0] = first;
    ((float *)at.pData)[1] = second;
    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)buffer, 0);
}

/* The GPU has done everything so far. The seconds that took. */
static double finish(ID3D11DeviceContext *context, ID3D11Query *event)
{
    const double from = now();
    HRESULT hr;

    ID3D11DeviceContext_End(context, (ID3D11Asynchronous *)event);
    while ((hr = ID3D11DeviceContext_GetData(context, (ID3D11Asynchronous *)event, NULL, 0, 0)) == S_FALSE)
        Sleep(1);
    need(hr, "GetData");
    return now() - from;
}

int main(int argc, char **argv)
{
    unsigned width, height, frame, wrong = 0, checked = 0;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    ID3D11DeviceContext *context;
    IDXGIFactory2 *factory;
    IDXGIAdapter1 *adapter;
    IDXGISwapChain1 *swapchain;
    DXGI_ADAPTER_DESC1 card;

    if (argc != 2)
        return 2;
    stop_file = argv[1];
    began = now();
    need(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory), "CreateDXGIFactory1");
    need(IDXGIFactory2_EnumAdapters1(factory, 0, &adapter), "EnumAdapters1");
    IDXGIAdapter1_GetDesc1(adapter, &card);
    need(D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, &level, 1, D3D11_SDK_VERSION, &device, NULL, &context), "D3D11CreateDevice");
    say("{\"device\": \"%ls\", \"video_mib\": %u}", card.Description, (unsigned)(card.DedicatedVideoMemory >> 20));

    HWND window = open_window("Direct3D 11", &width, &height);
    const DXGI_SWAP_CHAIN_DESC1 chain = {.Width = width, .Height = height, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                         .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 3, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
                                         .Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH};
    need(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)device, window, &chain, NULL, NULL, &swapchain), "CreateSwapChainForHwnd");
    need(IDXGISwapChain1_SetFullscreenState(swapchain, TRUE, NULL), "SetFullscreenState");
    need(IDXGISwapChain1_ResizeBuffers(swapchain, chain.BufferCount, width, height, chain.Format, chain.Flags), "ResizeBuffers");
    ID3D11Texture2D *screen, *picture, *depth, *back;
    ID3D11RenderTargetView *screen_view, *picture_target;
    ID3D11ShaderResourceView *picture_view, *views[CELLS], *filled_view;
    ID3D11DepthStencilView *depth_view;
    need(IDXGISwapChain1_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D, (void **)&screen), "the swapchain's image");
    need(ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)screen, NULL, &screen_view), "its view");
    D3D11_TEXTURE2D_DESC desc = {.Width = width / 2, .Height = height / 2, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                 .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
    need(ID3D11Device_CreateTexture2D(device, &desc, NULL, &picture), "the picture");
    need(ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)picture, NULL, &picture_target), "its view");
    need(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)picture, NULL, &picture_view), "its view");
    desc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    need(ID3D11Device_CreateTexture2D(device, &desc, NULL, &depth), "the depth buffer");
    need(ID3D11Device_CreateDepthStencilView(device, (ID3D11Resource *)depth, NULL, &depth_view), "its view");
    desc = (D3D11_TEXTURE2D_DESC){.Width = width, .Height = height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                  .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ};
    need(ID3D11Device_CreateTexture2D(device, &desc, NULL, &back), "the texture to read back");
    desc = (D3D11_TEXTURE2D_DESC){.Width = TEXTURE, .Height = TEXTURE, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                  .BindFlags = D3D11_BIND_SHADER_RESOURCE};
    for (unsigned cell = 0; cell < CELLS; cell++) {
        static uint32_t texels[TEXTURE * TEXTURE];
        const D3D11_SUBRESOURCE_DATA data = {texels, TEXTURE * 4, 0};
        ID3D11Texture2D *texture;

        for (unsigned i = 0; i < TEXTURE * TEXTURE; i++)
            texels[i] = 0xff000000 | TEXEL(cell, 2) << 16 | TEXEL(cell, 1) << 8 | TEXEL(cell, 0);
        desc.Usage = cell & 1 ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
        need(ID3D11Device_CreateTexture2D(device, &desc, cell & 1 ? &data : NULL, &texture), "a texture");
        if (!(cell & 1))
            ID3D11DeviceContext_UpdateSubresource(context, (ID3D11Resource *)texture, 0, NULL, texels, TEXTURE * 4, 0);
        need(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)texture, NULL, &views[cell]), "its view");
        ID3D11Texture2D_Release(texture);
    }

    /* the buffer the GPU fills */
    const D3D11_BUFFER_DESC raw = {.ByteWidth = CELLS * 4, .BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS};
    const D3D11_UNORDERED_ACCESS_VIEW_DESC stored = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER, .Buffer = {0, CELLS, D3D11_BUFFER_UAV_FLAG_RAW}};
    const D3D11_SHADER_RESOURCE_VIEW_DESC seen_desc = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX, .BufferEx = {0, CELLS, D3D11_BUFFEREX_SRV_FLAG_RAW}};
    ID3D11Buffer *filled;
    ID3D11UnorderedAccessView *filled_store, *none = NULL;
    ID3D11ComputeShader *fill;
    ID3DBlob *cs = compile(compute_shader, "cs_5_0", 0), *vs = compile(vertex_shader, "vs_5_0", 0);
    ID3D11VertexShader *corners;
    need(ID3D11Device_CreateBuffer(device, &raw, NULL, &filled), "the GPU's buffer");
    need(ID3D11Device_CreateUnorderedAccessView(device, (ID3D11Resource *)filled, &stored, &filled_store), "its view");
    need(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)filled, &seen_desc, &filled_view), "its view");
    need(ID3D11Device_CreateComputeShader(device, ID3D10Blob_GetBufferPointer(cs), ID3D10Blob_GetBufferSize(cs), NULL, &fill), "the compute shader");
    need(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, &corners), "the vertex shader");
    ID3D11DeviceContext_CSSetShader(context, fill, NULL, 0);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(context, 0, 1, &filled_store, NULL);
    ID3D11DeviceContext_Dispatch(context, (CELLS + 15) / 16, 1, 1);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(context, 0, 1, &none, NULL);

    const double building = now();
    side_by_side(CELLS, build);
    ID3D11PixelShader *hidden = pixels(pixel_shader, 200), *enlarge = pixels(enlarge_shader, 0);
    const double built = now() - building;
    ID3D11Buffer *buffers[2] = {constants_of(16), constants_of(16)};
    const D3D11_RASTERIZER_DESC sides = {.FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE};
    ID3D11RasterizerState *both;
    need(ID3D11Device_CreateRasterizerState(device, &sides, &both), "a rasterizer state");
    ID3D11DeviceContext_RSSetState(context, both);
    const D3D11_QUERY_DESC done = {.Query = D3D11_QUERY_EVENT};
    ID3D11Query *event;
    double longest = 0;
    need(ID3D11Device_CreateQuery(device, &done, &event), "an event");
    ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(context, corners, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(context, 0, 1, buffers);
    ID3D11DeviceContext_PSSetConstantBuffers(context, 0, 2, buffers);

    say("{\"ready\": %.1f, \"shaders\": %u, \"built_s\": %.1f, \"width\": %u, \"height\": %u}", now() - began, CELLS + 4, built, width, height);
    const double shown = now();
    for (frame = 0; goes_on(frame, FRAMES); frame++) {
        const D3D11_VIEWPORT whole = {0, 0, (float)width, (float)height, 0, 1};
        const float black[4] = {0, 0, 0, 1};
        ID3D11ShaderResourceView *nothing[2] = {NULL, NULL};

        messages();
        ID3D11DeviceContext_PSSetShaderResources(context, 0, 2, nothing);
        ID3D11DeviceContext_OMSetRenderTargets(context, 1, &picture_target, depth_view);
        ID3D11DeviceContext_ClearRenderTargetView(context, picture_target, black);
        ID3D11DeviceContext_ClearDepthStencilView(context, depth_view, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
        for (unsigned cell = 0; cell < CELLS; cell++) {
            const unsigned x = width / 2 / COLUMNS, y = height / 2 / ROWS;
            const D3D11_VIEWPORT view = {(float)(cell % COLUMNS * x), (float)(cell / COLUMNS * y), (float)x, (float)y, 0, 1};
            ID3D11ShaderResourceView *seen[2] = {views[cell], filled_view};

            put(context, buffers[1], FROM_CPU(cell, frame), 0);
            ID3D11DeviceContext_RSSetViewports(context, 1, &view);
            ID3D11DeviceContext_PSSetShaderResources(context, 0, 2, seen);
            for (unsigned behind = 0; behind < 2; behind++) {               /* the second one is hidden by the first */
                put(context, buffers[0], cell, behind ? 0.75f : 0.25f);
                ID3D11DeviceContext_PSSetShader(context, behind ? hidden : shaders[cell], NULL, 0);
                ID3D11DeviceContext_Draw(context, 3, 0);
            }
            /* The bed's GPU is the CPU: it compiles all shaders in the first frame, 3 to 5.5 s in one submission, and DXVK takes 5 s for a lost GPU. */
            if (frame == 0 && cell % 8 == 7) {
                const double took = finish(context, event);
                longest = took > longest ? took : longest;
            }
        }
        ID3D11DeviceContext_OMSetRenderTargets(context, 1, &screen_view, NULL);
        ID3D11DeviceContext_RSSetViewports(context, 1, &whole);
        ID3D11DeviceContext_PSSetShaderResources(context, 0, 1, &picture_view);
        ID3D11DeviceContext_PSSetShader(context, enlarge, NULL, 0);
        ID3D11DeviceContext_Draw(context, 3, 0);
        if (frame % CHECK_EVERY == CHECK_EVERY - 1) {
            D3D11_MAPPED_SUBRESOURCE seen;
            ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)back, (ID3D11Resource *)screen);
            need(ID3D11DeviceContext_Map(context, (ID3D11Resource *)back, 0, D3D11_MAP_READ, 0, &seen), "Map");
            wrong += wrong_cells(seen.pData, seen.RowPitch, width, height, frame);
            ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)back, 0);
            checked++;
        }
        need(IDXGISwapChain1_Present(swapchain, 1, 0), "Present");
    }
    need(ID3D11Device_GetDeviceRemovedReason(device), "the device was lost");
    say("{\"done\": true, \"frames\": %u, \"seconds\": %.1f, \"longest_start_s\": %.2f, \"checked\": %u, \"wrong\": %u}", frame, now() - shown, longest, checked, wrong);
    return wrong != 0;
}
