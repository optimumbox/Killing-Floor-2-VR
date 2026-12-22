// Draws a scene once per view, then once for four views, and compares the two
// depth buffers bit by bit. The NVIDIA part runs only on a GPU that has it.
#include "../SharedDraws.h"
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
using Microsoft::WRL::ComPtr;
using namespace kf2vr::adapter;
int checks=0,failures=0;
void Test(bool ok,const char* what) { ++checks; if (!ok) { ++failures; std::printf("FAIL %s\n",what); } }
// As KF2's: object transform, then the view-projection's rows in slot 1.
const char* kCommon=R"(cbuffer O:register(b0){float4x4 local;float4 wind;float4 bones[12];};
cbuffer V:register(b1){float4 vp[4];float4 origin;float4 preView;float4 rest[4];};
float4 Clip(float4 p){return p.x*vp[0]+p.y*vp[1]+p.z*vp[2]+p.w*vp[3];}
)";
const char* kShaders[]{
R"(float4 main(float3 p:POSITION):SV_Position{return Clip(mul(float4(p,1),local));})",
R"(void main(float3 p:POSITION,out float2 uv:TEXCOORD0,out float4 o:SV_Position){float4 w=mul(float4(p,1),local);
 w.xyz+=wind.xyz*sin(wind.w+w.x);uv=p.xy;o=Clip(w);})",
R"(void main(float3 p:POSITION,uint id:SV_VertexID,out float4 o:SV_Position,out float3 eye:TEXCOORD1,out float4 clip:TEXCOORD2){
 float4 w=0;for(uint i=0;i<4;++i){uint b=(id+i)%4*3;w.xyz+=.25*float3(dot(bones[b],float4(p,1)),dot(bones[b+1],float4(p,1)),dot(bones[b+2],float4(p,1)));}
 w.w=1;w=mul(w,local);if(wind.w>0)w.y+=.01*wind.y;o=Clip(w);eye=origin.xyz-w.xyz;clip=o;})",
R"(float4 main(float3 p:POSITION):SV_Position{float4 w=mul(float4(p,1),local);w.xyz+=.01*normalize(origin.xyz-w.xyz);return Clip(w);})"};
// A cut-out material without view constants, and one with.
const char* kPixels[]{"void main(float2 uv:TEXCOORD0,float4 p:SV_Position){clip(frac(uv.x*7)-.4);}",
"cbuffer V:register(b2){float4 v[20];};void main(float2 uv:TEXCOORD0,float4 p:SV_Position){clip(frac(uv.x*7+v[3].x)-.4);}"};
struct Matrix { float m[4][4]; };
int main() {
    ComPtr<IDXGIFactory1> factory; CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter,nvidia;
    for (UINT i=0;factory && factory->EnumAdapters1(i,&adapter)==S_OK;++i) { DXGI_ADAPTER_DESC1 d; adapter->GetDesc1(&d); if (d.VendorId==0x10de) { nvidia=adapter; break; } }
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nvidia.Get(),nvidia ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context))) return 1;
    // The software renderer stands in for a card without Multi-View Rendering.
    ComPtr<ID3D11Device> plain;
    if (SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&plain,nullptr,nullptr)))
        Test(!SharedDraws::Supported(plain.Get()),"no multi-view on the software renderer");
    Test(!SharedDraws::Supported(nullptr),"no device, no multi-view");
    // The adapter's startup check must agree with the card itself.
    if (nvidia) Test(SharedDraws::SupportedByAnyCard()==SharedDraws::Supported(device.Get()),"startup check matches the card");
    std::printf("multi-view on the test card: %d\n",SharedDraws::Supported(device.Get()));
    constexpr UINT W=512,H=512;
    ComPtr<ID3D11Texture2D> depth,read; ComPtr<ID3D11DepthStencilView> dsv;
    D3D11_TEXTURE2D_DESC td{W,H,1,1,DXGI_FORMAT_D32_FLOAT,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_DEPTH_STENCIL,0,0};
    device->CreateTexture2D(&td,nullptr,&depth); device->CreateDepthStencilView(depth.Get(),nullptr,&dsv);
    td.Usage=D3D11_USAGE_STAGING; td.BindFlags=0; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ; device->CreateTexture2D(&td,nullptr,&read);
    // A wavy grid of triangles.
    std::vector<float> vertices; std::vector<std::uint16_t> indices;
    for (int y=0;y<=40;++y) for (int x=0;x<=40;++x) vertices.insert(vertices.end(),{x*.1f-2.f,y*.1f-2.f,.4f*std::sin(x*.7f)*std::cos(y*.9f)});
    for (int y=0;y<40;++y) for (int x=0;x<40;++x) { const std::uint16_t a=static_cast<std::uint16_t>(y*41+x); for (int i:{0,1,41,41,1,42}) indices.push_back(static_cast<std::uint16_t>(a+i)); }
    const auto buffer=[&](const void* data,std::size_t bytes,UINT bind) {
        ComPtr<ID3D11Buffer> b; const D3D11_BUFFER_DESC d{static_cast<UINT>(bytes),D3D11_USAGE_DEFAULT,bind,0,0,0}; const D3D11_SUBRESOURCE_DATA s{data,0,0};
        device->CreateBuffer(&d,&s,&b); return b;
    };
    const auto vb=buffer(vertices.data(),vertices.size()*4,D3D11_BIND_VERTEX_BUFFER), ib=buffer(indices.data(),indices.size()*2,D3D11_BIND_INDEX_BUFFER);
    struct Object { Matrix local{}; float wind[4]{.05f,.1f,.02f,1}; float bones[12][4]{}; } object;
    const float a=.37f; object.local={{{std::cos(a),.1f,std::sin(a),0},{0,1.013f,0,0},{-std::sin(a),0,std::cos(a),0},{.123f,-.0457f,5.31f,1}}};
    for (int b=0;b<4;++b) for (int r=0;r<3;++r) { object.bones[b*3+r][r]=1.f+.01f*b; object.bones[b*3+r][3]=.02f*b; }
    const auto objectBuffer=buffer(&object,sizeof(object),D3D11_BIND_CONSTANT_BUFFER);
    // Two eyes, and a narrower off-centre view of each.
    std::array<SharedDraws::View,4> views{};
    for (int i=0;i<4;++i) {
        const float eye=(i&1) ? -.0641f : 0.f, turn=(i&1) ? .043f : 0.f, zoom=i<2 ? 1.f : 2.13f, shift=i<2 ? 0.f : .217f;
        const float c=std::cos(turn), s=std::sin(turn), n=.1f;
        float rows[10][4]{{zoom*c-shift*s,0,s*0-s,-s},{0,zoom*1.03f,0,0},{zoom*s+shift*c,-shift,c,c},{zoom*eye,0,-n,0},{-eye*.5f,0,0,1},{7.5f,-3.25f,11.f,1}};
        std::memcpy(views[i].vertex.data(),rows,160);
        views[i].viewport={(i&1)*256.f,(i>>1)*256.f,256,256,0,1};
    }
    D3D11_RASTERIZER_DESC rd{D3D11_FILL_SOLID,D3D11_CULL_NONE}; rd.DepthClipEnable=TRUE; rd.ScissorEnable=TRUE;
    ComPtr<ID3D11RasterizerState> raster; device->CreateRasterizerState(&rd,&raster);
    D3D11_DEPTH_STENCIL_DESC dd{TRUE,D3D11_DEPTH_WRITE_MASK_ALL,D3D11_COMPARISON_LESS_EQUAL}; ComPtr<ID3D11DepthStencilState> ds; device->CreateDepthStencilState(&dd,&ds);
    context->RSSetState(raster.Get()); context->OMSetDepthStencilState(ds.Get(),0); context->OMSetRenderTargets(0,nullptr,dsv.Get());
    const UINT stride=12,zero=0; context->IASetVertexBuffers(0,1,vb.GetAddressOf(),&stride,&zero); context->IASetIndexBuffer(ib.Get(),DXGI_FORMAT_R16_UINT,0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); context->VSSetConstantBuffers(0,1,objectBuffer.GetAddressOf());
    const D3D11_RECT full{0,0,16384,16384};
    ComPtr<ID3D11Buffer> perView[4]; for (int i=0;i<4;++i) perView[i]=buffer(views[i].vertex.data(),160,D3D11_BIND_CONSTANT_BUFFER);
    const auto readDepth=[&] {
        std::vector<float> out(W*H); context->CopyResource(read.Get(),depth.Get()); D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(read.Get(),0,D3D11_MAP_READ,0,&m))) { std::printf("device lost %08lx\n",device->GetDeviceRemovedReason()); std::exit(1); }
        for (UINT y=0;y<H;++y) std::memcpy(&out[y*W],static_cast<char*>(m.pData)+y*m.RowPitch,W*4);
        context->Unmap(read.Get(),0); return out;
    };
    const UINT count=static_cast<UINT>(indices.size());
    for (int mode=0;mode<2;++mode) {
        SharedDraws shared;
        Test(shared.Initialise(device.Get(),context.Get(),mode==1),"initialise");
        if (mode==1 && !shared.Nvidia()) { std::printf("NVIDIA multi-view not available: skipped\n"); break; }
        for (int run=0;run<6;++run) {
            const int n=run<4 ? run : 1; // The last two add a pixel shader.
            ComPtr<ID3D11PixelShader> pixel;
            if (run>=4) {
                ComPtr<ID3DBlob> code; const char* text=kPixels[run-4];
                D3DCompile(text,std::strlen(text),nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&code,nullptr);
                device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&pixel);
                SharedDraws::Remember(pixel.Get(),code->GetBufferPointer(),code->GetBufferSize());
                Test(PixelShaderIgnoresView(code->GetBufferPointer(),code->GetBufferSize())==(run==4),"pixel shader's view constants found");
            }
            context->PSSetShader(pixel.Get(),nullptr,0);
            const std::string source=std::string(kCommon)+kShaders[n];
            ComPtr<ID3DBlob> code,error;
            if (FAILED(D3DCompile(source.data(),source.size(),nullptr,nullptr,nullptr,"main","vs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&error))) { std::printf("%s",static_cast<char*>(error->GetBufferPointer())); return 1; }
            std::string why; bool differ=false; const auto patched=PatchViewShader(code->GetBufferPointer(),code->GetBufferSize(),why,&differ);
            Test(n==3 || differ==(n==2),"other view-dependent outputs found");
            // The last moves its vertices by the eye position: repeated instead.
            Test(patched.empty()==(n==3),"patched as expected"); if (patched.empty()) std::printf("shader %d: %s\n",n,why.c_str());
            if (n<3) { ComPtr<ID3D11VertexShader> plain; Test(SUCCEEDED(device->CreateVertexShader(patched.data(),patched.size(),nullptr,&plain)),"patched container is valid"); }
            ComPtr<ID3D11VertexShader> shader; device->CreateVertexShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader);
            SharedDraws::Remember(shader.Get(),code->GetBufferPointer(),code->GetBufferSize());
            const D3D11_INPUT_ELEMENT_DESC element{"POSITION",0,DXGI_FORMAT_R32G32B32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0};
            ComPtr<ID3D11InputLayout> layout; device->CreateInputLayout(&element,1,code->GetBufferPointer(),code->GetBufferSize(),&layout);
            context->IASetInputLayout(layout.Get()); context->VSSetShader(shader.Get(),nullptr,0);
            for (unsigned mask:{15u,3u}) {
                context->ClearDepthStencilView(dsv.Get(),D3D11_CLEAR_DEPTH,1,0); context->RSSetScissorRects(1,&full);
                for (int i=0;i<4;++i) if (mask>>i&1) { context->RSSetViewports(1,&views[i].viewport); context->VSSetConstantBuffers(1,1,perView[i].GetAddressOf()); context->DrawIndexed(count,0,0); }
                const auto expected=readDepth();
                context->ClearDepthStencilView(dsv.Get(),D3D11_CLEAR_DEPTH,1,0);
                context->RSSetViewports(1,&views[0].viewport); context->VSSetConstantBuffers(1,1,perView[0].GetAddressOf());
                Test(shared.SetViews(views) && shared.Begin(mask),"begin");
                shared.Draw([&] { context->DrawIndexed(count,0,0); });
                shared.End();
                const auto actual=readDepth();
                std::size_t different=0,drawn[4]{};
                for (UINT y=0;y<H;++y) for (UINT x=0;x<W;++x) { different+=std::memcmp(&expected[y*W+x],&actual[y*W+x],4)!=0; drawn[(y/256)*2+x/256]+=expected[y*W+x]<1; }
                Test(!different,"shared draw matches separate draws exactly");
                Test(drawn[0]>1000 && drawn[1]>1000 && (drawn[2]>1000)==(mask==15),"the views show the mesh");
                if (different) std::printf("mode %d run %d mask %u: %zu pixels differ (%zu %zu %zu %zu drawn)\n",mode,run,mask,different,drawn[0],drawn[1],drawn[2],drawn[3]);
                D3D11_VIEWPORT now{}; UINT one=1; context->RSGetViewports(&one,&now); ComPtr<ID3D11VertexShader> bound; context->VSGetShader(&bound,nullptr,nullptr);
                ComPtr<ID3D11Buffer> constants; context->VSGetConstantBuffers(1,1,&constants);
                Test(!std::memcmp(&now,&views[0].viewport,sizeof(now)) && bound==shader && constants==perView[0],"state restored");
            }
        }
        const auto& c=shared.Counts();
        std::printf("mode %d merged=%llu repeated=%llu patched=%llu rejected=%llu\n",mode,static_cast<unsigned long long>(c.merged),static_cast<unsigned long long>(c.repeated),static_cast<unsigned long long>(c.patched),static_cast<unsigned long long>(c.rejected));
        Test(mode==0 ? c.repeated==12 && !c.merged : c.merged==8 && c.repeated==4,"draws merged where possible");
        auto apart=views; apart[1].vertex[80]^=std::byte{1};
        Test(!shared.SetViews(apart) && !shared.Begin(15),"different origins refused");
    }
    std::string why; const char junk[64]{}; Test(PatchViewShader(junk,64,why).empty() && !why.empty(),"junk refused");
    context->ClearState();
    std::printf("Shared draws checks=%d failures=%d\n",checks,failures);
    return failures ? 1 : 0;
}
