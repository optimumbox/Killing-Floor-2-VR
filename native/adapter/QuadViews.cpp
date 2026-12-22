#include "QuadViews.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace kf2vr::adapter {
using Microsoft::WRL::ComPtr;
namespace {
// The weight is foveation::CropWeight, line for line.
constexpr char kCompose[]=R"(
cbuffer Compose : register(b0) {
    float2 OutSize;
    float Feather;
    float HasInner;
    float4 Window;      // Output pixels: x, y, width, height.
};
Texture2D<float4> OuterView : register(t0);
Texture2D<float4> InnerView : register(t1);
SamplerState Linear : register(s0);
RWTexture2D<float4> Target : register(u0);
float Weight(float2 p) {
    if (HasInner < 0.5) return 0;
    if (p.x < Window.x || p.y < Window.y || p.x >= Window.x + Window.z || p.y >= Window.y + Window.w) return 0;
    if (!(Feather > 0)) return 1;
    float d = Feather;
    if (Window.x > 0) d = min(d, p.x - Window.x);
    if (Window.y > 0) d = min(d, p.y - Window.y);
    if (Window.x + Window.z < OutSize.x) d = min(d, Window.x + Window.z - p.x);
    if (Window.y + Window.w < OutSize.y) d = min(d, Window.y + Window.w - p.y);
    return saturate(d / Feather);
}
[numthreads(8,8,1)]
void CS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 p = float2(id.xy) + 0.5;
    const float w = Weight(p);
    float4 c = 0;
    if (w < 1) c = OuterView.SampleLevel(Linear, p / OutSize, 0);
    if (w > 0) c = lerp(c, InnerView.SampleLevel(Linear, (p - Window.xy) / Window.zw, 0), w);
    Target[id.xy] = c;
}
)";
struct alignas(16) Constants { float outSize[2], feather, hasInner, window[4]; };
static_assert(sizeof(Constants)==32);

std::string Hex(const char* what, HRESULT hr) {
    char text[160];
    std::snprintf(text,sizeof(text),"%s failed (0x%08lx)",what,static_cast<unsigned long>(hr));
    return text;
}
D3D11_TEXTURE2D_DESC Describe(unsigned width, unsigned height, DXGI_FORMAT format) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width=width; d.Height=height; d.MipLevels=1; d.ArraySize=1; d.Format=format; d.SampleDesc={1,0};
    d.Usage=D3D11_USAGE_DEFAULT; d.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
    return d;
}
bool Fits(ID3D11Texture2D* texture, unsigned width, unsigned height, DXGI_FORMAT format) {
    if (!texture) return false;
    D3D11_TEXTURE2D_DESC d{}; texture->GetDesc(&d);
    return d.Width==width && d.Height==height && d.Format==format;
}
}

ID3D11Texture2D* QuadViews::Target(ID3D11Device* device, Layer layer, unsigned eye, unsigned width, unsigned height,
                                   DXGI_FORMAT unorm, std::string& error) {
    if (!device || layer>Inner || eye>1 || !width || !height) { error="quad view target is invalid"; return nullptr; }
    View& v=views_[layer][eye];
    v.ready=false;
    if (Fits(v.texture.Get(),width,height,unorm)) return v.texture.Get();
    v.srv.Reset(); v.texture.Reset();
    const auto d=Describe(width,height,unorm);
    HRESULT hr=device->CreateTexture2D(&d,nullptr,&v.texture);
    if (SUCCEEDED(hr)) hr=device->CreateShaderResourceView(v.texture.Get(),nullptr,&v.srv);
    if (FAILED(hr)) { v.texture.Reset(); error=Hex("CreateTexture2D(quad view)",hr); return nullptr; }
    return v.texture.Get();
}

bool QuadViews::Start(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error) {
    if (shader_ && linear_) return true;
    ComPtr<ID3D11Device1> device1;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context_))) || FAILED(device->QueryInterface(IID_PPV_ARGS(&device1)))) {
        error="D3D11.1 is unavailable"; return false;
    }
    const D3D_FEATURE_LEVEL level=std::min(device->GetFeatureLevel(),D3D_FEATURE_LEVEL_11_1);
    const UINT flags=(device->GetCreationFlags()&D3D11_CREATE_DEVICE_SINGLETHREADED)
        ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0u;
    HRESULT hr=device1->CreateDeviceContextState(flags,&level,1,D3D11_SDK_VERSION,__uuidof(ID3D11Device),nullptr,&state_);
    if (FAILED(hr)) { error=Hex("CreateDeviceContextState(quad views)",hr); return false; }
    D3D11_BUFFER_DESC cb{}; cb.ByteWidth=sizeof(Constants); cb.Usage=D3D11_USAGE_DEFAULT; cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(hr=device->CreateBuffer(&cb,nullptr,&constants_))) { error=Hex("CreateBuffer(quad views)",hr); return false; }
    D3D11_SAMPLER_DESC sd{};
    sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc=D3D11_COMPARISON_NEVER; sd.MaxLOD=D3D11_FLOAT32_MAX;
    if (FAILED(hr=device->CreateSamplerState(&sd,&linear_))) { error=Hex("CreateSamplerState(quad views)",hr); return false; }
    ComPtr<ID3DBlob> code, messages;
    hr=D3DCompile(kCompose,sizeof(kCompose)-1,"KF2VR quad views",nullptr,nullptr,"CS","cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&messages);
    if (FAILED(hr)) {
        error="D3DCompile(quad views): ";
        if (messages) error.append(static_cast<const char*>(messages->GetBufferPointer()),messages->GetBufferSize());
        return false;
    }
    if (FAILED(hr=device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader_))) {
        error=Hex("CreateComputeShader(quad views)",hr); return false;
    }
    return true;
}

ID3D11Texture2D* QuadViews::Compose(ID3D11Device* device, ID3D11DeviceContext* context, unsigned eye, const QuadWindow& window,
                                    unsigned outputWidth, unsigned outputHeight, float featherShare, std::string& error) {
    if (!device || !context || eye>1 || !outputWidth || !outputHeight) { error="quad view compose input is invalid"; return nullptr; }
    View& outer=views_[Outer][eye]; View& inner=views_[Inner][eye];
    const bool hasInner=inner.ready && window.width && window.height, hasOuter=outer.ready;
    inner.ready=outer.ready=false;
    if (!hasOuter) { error="the outer view is missing"; return nullptr; }
    if (!Start(device,context,error)) return nullptr;
    D3D11_TEXTURE2D_DESC source{}; outer.texture->GetDesc(&source);
    Output& out=output_[eye];
    if (!Fits(out.texture.Get(),outputWidth,outputHeight,source.Format)) {
        out.uav.Reset(); out.texture.Reset();
        const auto d=Describe(outputWidth,outputHeight,source.Format);
        HRESULT hr=device->CreateTexture2D(&d,nullptr,&out.texture);
        if (SUCCEEDED(hr)) hr=device->CreateUnorderedAccessView(out.texture.Get(),nullptr,&out.uav);
        if (FAILED(hr)) { out.texture.Reset(); error=Hex("CreateTexture2D(quad output)",hr); return nullptr; }
    }
    Constants c{};
    c.outSize[0]=static_cast<float>(outputWidth); c.outSize[1]=static_cast<float>(outputHeight);
    c.feather=std::clamp(featherShare,0.f,1.f)*.5f*static_cast<float>(std::min(window.width,window.height));
    c.hasInner=hasInner ? 1.f : 0.f;
    c.window[0]=static_cast<float>(window.x); c.window[1]=static_cast<float>(window.y);
    c.window[2]=static_cast<float>(std::max(window.width,1u)); c.window[3]=static_cast<float>(std::max(window.height,1u));
    ComPtr<ID3DDeviceContextState> saved;
    context_->SwapDeviceContextState(state_.Get(),&saved);
    context_->UpdateSubresource(constants_.Get(),0,nullptr,&c,0,0);
    ID3D11ShaderResourceView* srvs[]{outer.srv.Get(),hasInner ? inner.srv.Get() : nullptr};
    ID3D11UnorderedAccessView* uav=out.uav.Get();
    ID3D11Buffer* cb=constants_.Get(); ID3D11SamplerState* sampler=linear_.Get();
    context_->CSSetShader(shader_.Get(),nullptr,0);
    context_->CSSetConstantBuffers(0,1,&cb);
    context_->CSSetSamplers(0,1,&sampler);
    context_->CSSetShaderResources(0,2,srvs);
    context_->CSSetUnorderedAccessViews(0,1,&uav,nullptr);
    context_->Dispatch((outputWidth+7)/8,(outputHeight+7)/8,1);
    ID3D11ShaderResourceView* noSrvs[2]{}; ID3D11UnorderedAccessView* noUav=nullptr;
    context_->CSSetShaderResources(0,2,noSrvs);
    context_->CSSetUnorderedAccessViews(0,1,&noUav,nullptr);
    context_->SwapDeviceContextState(saved.Get(),nullptr);
    return out.texture.Get();
}

void QuadViews::Shutdown() noexcept {
    for (auto& layer:views_) for (auto& v:layer) v=View{};
    for (auto& o:output_) o=Output{};
    linear_.Reset(); constants_.Reset(); shader_.Reset(); state_.Reset(); context_.Reset();
}

}
