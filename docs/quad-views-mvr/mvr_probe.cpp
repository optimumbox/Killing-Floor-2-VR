// Standalone proof that NVIDIA Multi-View Rendering (MVR) works on this card
// and driver under Direct3D 11: one Draw, four views, four viewports.
// No NVIDIA SDK needed. Build (x64 Native Tools prompt):
//     cl /nologo /std:c++17 /EHsc mvr_probe.cpp
// Exit code 0: every check passed. 2: the card has no MVR. 1: failure.
//
// SAFETY: a draw in multi-view mode with a vertex shader that lacks exactly
// these outputs HANGS THE GPU (device removed, driver reset). Do not try
// variations of the recipe in a loop, and never inside a game first.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#pragma comment(lib,"d3d11")
#pragma comment(lib,"dxgi")
#pragma comment(lib,"d3dcompiler")
using Microsoft::WRL::ComPtr;

// Layouts from NVIDIA's public nvapi.h (github.com/NVIDIA/nvapi).
struct NvSemantic { uint32_t version; int type; char name[256]; BOOL registerSpecified; uint32_t reg, mask, reserved; };
struct NvVertexShaderEx { uint32_t version, count; NvSemantic* semantics; BOOL useWithFastGS, useSpecificShaderExt; };
struct NvMultiViewSupport { uint32_t version, bits; };      // bit 0: MVR, 1: SPS (X only), 2: SPS (XYZW)
struct NvMultiViewMode { uint32_t version, views, renderTargetOffset[4]; uint8_t independentViewportMasks; };
static_assert(sizeof(NvSemantic)==280 && sizeof(NvVertexShaderEx)==24 && sizeof(NvMultiViewMode)==28, "NVAPI shapes");
template<class T> constexpr uint32_t Ver(uint32_t v) { return v<<16 | uint32_t(sizeof(T)); }

const char kShaders[]=R"(
cbuffer Views : register(b0) { float4 offset[4]; uint4 maskA; uint4 maskB; };
struct Out {
    float4 p0 : SV_Position;                    // view 0
    float4 p1 : NV_POSITION_VIEW_1_SEMANTIC;
    float4 p2 : NV_POSITION_VIEW_2_SEMANTIC;
    float4 p3 : NV_POSITION_VIEW_3_SEMANTIC;
    uint4 maskA : NV_VIEWPORT_MASK;             // view 0's viewports | view 1's << 16
    uint4 maskB : NV_VIEWPORT_MASK_2_SEMANTIC;  // view 2's viewports | view 3's << 16
};
Out VS(uint id : SV_VertexID) {
    // A quad over one quarter of the viewport; each view puts it elsewhere.
    const float4 p = float4(float2(id & 1, id >> 1), 0.5, 1);
    Out o;
    o.p0 = p + offset[0]; o.p1 = p + offset[1]; o.p2 = p + offset[2]; o.p3 = p + offset[3];
    o.maskA = maskA; o.maskB = maskB;
    return o;
}
float4 PS() : SV_Target { return 1; }
)";
struct alignas(16) Constants { float offset[4][4]; uint32_t maskA[4], maskB[4]; };

int main() {
    // The card itself: a software (WARP) device never reports support.
    ComPtr<IDXGIFactory1> factory; CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> card, found;
    for (UINT i=0; factory && factory->EnumAdapters1(i,card.ReleaseAndGetAddressOf())==S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{}; card->GetDesc1(&d);
        if (d.VendorId==0x10de) { found=card; break; }
    }
    if (!found) { puts("no NVIDIA card"); return 2; }
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(found.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context))) return 1;

    // nvapi64.dll ships with the driver; functions come by id (nvapi_interface.h).
    const HMODULE dll=LoadLibraryExW(L"nvapi64.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto query=dll ? reinterpret_cast<void*(*)(unsigned)>(GetProcAddress(dll,"nvapi_QueryInterface")) : nullptr;
    if (!query) { puts("no NVAPI"); return 2; }
    const auto initialise=reinterpret_cast<int(*)()>(query(0x0150e828));
    const auto support=reinterpret_cast<int(*)(IUnknown*,NvMultiViewSupport*)>(query(0xb6e0a41c));
    const auto setMode=reinterpret_cast<int(*)(IUnknown*,NvMultiViewMode*)>(query(0x8285c8da));
    const auto createVs=reinterpret_cast<int(*)(ID3D11Device*,const void*,SIZE_T,ID3D11ClassLinkage*,const NvVertexShaderEx*,ID3D11VertexShader**)>(query(0x0beaa0b2));
    NvMultiViewSupport s{Ver<NvMultiViewSupport>(1),0};
    // SetMultiViewMode returns OK even where MVR is missing: this query is the only gate.
    if (!initialise || !support || !setMode || !createVs || initialise()!=0 || support(device.Get(),&s)!=0 || !(s.bits&1)) {
        puts("this card or driver has no Multi-View Rendering"); return 2;
    }
    puts("driver reports MVR");

    ComPtr<ID3DBlob> vsCode, psCode, messages;
    if (FAILED(D3DCompile(kShaders,sizeof(kShaders)-1,nullptr,nullptr,nullptr,"VS","vs_5_0",0,0,&vsCode,&messages)) ||
        FAILED(D3DCompile(kShaders,sizeof(kShaders)-1,nullptr,nullptr,nullptr,"PS","ps_5_0",0,0,&psCode,&messages))) {
        puts(messages ? static_cast<const char*>(messages->GetBufferPointer()) : "compile"); return 1;
    }
    // Only the vertex shader is created through NVAPI; the pixel shader is ordinary.
    const struct { int type; const char* name; } names[]{{5,"NV_POSITION"},{2,"NV_VIEWPORT_MASK"},{4,"NV_VIEWPORT_MASK_2_SEMANTIC"}};
    NvSemantic semantics[3]{};
    for (int i=0;i<3;++i) { semantics[i].version=Ver<NvSemantic>(1); semantics[i].type=names[i].type; strcpy_s(semantics[i].name,names[i].name); }
    const NvVertexShaderEx args{Ver<NvVertexShaderEx>(3),3,semantics,FALSE,FALSE};
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    if (const int status=createVs(device.Get(),vsCode->GetBufferPointer(),vsCode->GetBufferSize(),nullptr,&args,&vs)) {
        printf("CreateVertexShaderEx refused: %d\n",status); return 1; // Never draw in multi-view mode after this.
    }
    device->CreatePixelShader(psCode->GetBufferPointer(),psCode->GetBufferSize(),nullptr,&ps);

    constexpr int kSize=64;
    D3D11_TEXTURE2D_DESC td{kSize,kSize,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0,0};
    ComPtr<ID3D11Texture2D> target, staging; ComPtr<ID3D11RenderTargetView> rtv;
    device->CreateTexture2D(&td,nullptr,&target); device->CreateRenderTargetView(target.Get(),nullptr,&rtv);
    td.Usage=D3D11_USAGE_STAGING; td.BindFlags=0; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ; device->CreateTexture2D(&td,nullptr,&staging);
    D3D11_RASTERIZER_DESC rd{D3D11_FILL_SOLID,D3D11_CULL_NONE}; rd.DepthClipEnable=TRUE; ComPtr<ID3D11RasterizerState> raster; device->CreateRasterizerState(&rd,&raster);

    int failures=0;
    for (const unsigned wanted:{15u,3u}) { // All four views, then only views 0 and 1.
        Constants c{};
        for (int v=0;v<4;++v) { c.offset[v][0]=(v&1) ? 0.f : -1.f; c.offset[v][1]=(v&2) ? 0.f : -1.f; }
        const auto bit=[&](unsigned v) { return (wanted>>v)&1 ? 1u<<v : 0u; };
        for (int i=0;i<4;++i) { c.maskA[i]=bit(0)|bit(1)<<16; c.maskB[i]=bit(2)|bit(3)<<16; }
        const D3D11_BUFFER_DESC bd{sizeof(c),D3D11_USAGE_DEFAULT,D3D11_BIND_CONSTANT_BUFFER,0,0,0}; const D3D11_SUBRESOURCE_DATA bs{&c,0,0};
        ComPtr<ID3D11Buffer> constants; device->CreateBuffer(&bd,&bs,&constants);
        D3D11_VIEWPORT viewports[4]; for (int v=0;v<4;++v) viewports[v]={float((v&1)*32),float((v>>1)*32),32,32,0,1};
        const float black[4]{};
        context->ClearRenderTargetView(rtv.Get(),black);
        context->OMSetRenderTargets(1,rtv.GetAddressOf(),nullptr);
        context->RSSetState(raster.Get()); context->RSSetViewports(4,viewports);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context->VSSetShader(vs.Get(),nullptr,0); context->VSSetConstantBuffers(0,1,constants.GetAddressOf()); context->PSSetShader(ps.Get(),nullptr,0);

        NvMultiViewMode mode{Ver<NvMultiViewMode>(1),4,{},1};
        setMode(context.Get(),&mode);
        context->Draw(4,0);                                 // One draw.
        mode.views=1; mode.independentViewportMasks=0;
        setMode(context.Get(),&mode);                       // Off before any ordinary draw.

        context->CopyResource(staging.Get(),target.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&map))) { printf("device removed: 0x%08lx\n",device->GetDeviceRemovedReason()); return 1; }
        for (int y=4;y<kSize;y+=8) {
            for (int x=4;x<kSize;x+=8) {
                const bool lit=static_cast<const uint8_t*>(map.pData)[y*map.RowPitch+x*4]!=0;
                const int view=(x>=32)+(y>=32)*2;
                const bool right=x%32>=16, top=y%32<16;     // Clip y points up.
                const bool expected=((wanted>>view)&1) && right==((view&1)!=0) && top==((view&2)!=0);
                failures+=lit!=expected; putchar(lit ? '#' : '.');
            }
            putchar('\n');
        }
        context->Unmap(staging.Get(),0);
        printf("views 0x%x: %s\n",wanted,failures ? "WRONG" : "ok");
    }
    return failures ? 1 : 0;
}
