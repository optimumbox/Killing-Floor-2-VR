#include "Dlss.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include "Foveation.h"

namespace kf2vr::adapter {
namespace {
using Microsoft::WRL::ComPtr;

// Arbitrary, stable NGX project identity for this mod.
constexpr char kProjectId[]="6d3c0f52-8a1e-4b7d-9f2e-4b2f6c1a9e30";

// Depth -> R32F depth and previous-minus-current UV motion, render size.
constexpr char kMotionShader[]=R"(
cbuffer Reprojection : register(b0) {
    row_major float4x4 PrevFromCur;
    float2 Size;
    float2 InvSize;
    float Valid;
    float2 Offset;    // The eye's origin in the scene depth target.
    float Padding;
};
Texture2D<float> SceneDepth : register(t0);
RWTexture2D<float2> Motion : register(u0);
RWTexture2D<float> DepthOut : register(u1);
[numthreads(8,8,1)]
void CS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)Size.x || id.y >= (uint)Size.y) return;
    const float depth = SceneDepth.Load(int3(id.xy + uint2(Offset), 0));
    DepthOut[id.xy] = depth;
    float2 motion = 0;
    if (Valid > 0.5) {
        const float2 uv = (float2(id.xy) + 0.5) * InvSize;
        const float4 current = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
        const float4 previous = mul(current, PrevFromCur);
        if (previous.w > 1e-6) {
            const float2 ndc = previous.xy / previous.w;
            const float2 previousUv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
            motion = previousUv - uv;
            if (any(!(abs(motion) < 4.0))) motion = 0;
        }
    }
    Motion[id.xy] = motion;
}
)";

// AMD FidelityFX CAS (MIT), no-scaling path of ffx_cas.h, exact reciprocals.
// The DLSS output is display-encoded; CAS shapes contrast in that space.
constexpr char kSharpenShader[]=R"(
cbuffer Sharpen : register(b0) {
    float Peak;       // -1 / lerp(8, 5, sharpness)
    float3 Padding;
    uint2 Size;
    uint2 Padding2;
};
Texture2D<float4> Source : register(t0);
RWTexture2D<float4> Target : register(u0);
float3 Tap(int2 p) { return Source.Load(int3(clamp(p, int2(0, 0), int2(Size) - 1), 0)).rgb; }
[numthreads(8,8,1)]
void CS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Size.x || id.y >= Size.y) return;
    const int2 p = int2(id.xy);
    const float3 a = Tap(p + int2(-1,-1)), b = Tap(p + int2(0,-1)), c = Tap(p + int2(1,-1));
    const float3 d = Tap(p + int2(-1, 0));
    const float4 centre = Source.Load(int3(p, 0));
    const float3 e = centre.rgb;
    const float3 f = Tap(p + int2(1, 0));
    const float3 g = Tap(p + int2(-1, 1)), h = Tap(p + int2(0, 1)), i = Tap(p + int2(1, 1));
    float3 mn = min(min(min(d, e), min(f, b)), h);
    const float3 mn2 = min(min(mn, a), min(min(c, g), i));
    mn += mn2;
    float3 mx = max(max(max(d, e), max(f, b)), h);
    const float3 mx2 = max(max(mx, a), max(max(c, g), i));
    mx += mx2;
    float3 amp = saturate(min(mn, 2.0 - mx) / max(mx, 1e-5));
    amp = sqrt(amp);
    const float3 w = amp * Peak;
    const float3 weight = 1.0 / (1.0 + 4.0 * w);
    Target[id.xy] = float4(saturate((b * w + d * w + f * w + h * w + e) * weight), centre.a);
}
)";
// Foveated DLSS: the crop's motion, the eye's own plus how far the crop moved
// since the last frame (UV units of the eye), so DLSS's history follows it.
constexpr char kCropMotionShader[]=R"(
cbuffer CropMotion : register(b0) {
    int2 Origin;
    float2 Shift;
    uint2 Size;
    uint2 Padding;
};
Texture2D<float2> Motion : register(t0);
RWTexture2D<float2> Target : register(u0);
[numthreads(8,8,1)]
void CS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Size.x || id.y >= Size.y) return;
    Target[id.xy] = Motion.Load(int3(int2(id.xy) + Origin, 0)) + Shift;
}
)";
// Foveated DLSS: the eye's output, the DLSS crop where it lies and the frame's
// bilinear upscale around it (sampled where the scene was, undoing the
// jitter), blended over the feather band. The weight is CropWeight in
// Foveation.h, line for line.
constexpr char kComposeShader[]=R"(
cbuffer Compose : register(b0) {
    float2 OutSize;
    float2 Jitter;      // Render pixels, x right, y down.
    float2 InvRender;
    float Feather;
    float Show;
    float4 Crop;        // Output pixels: x, y, width, height.
};
Texture2D<float4> Frame : register(t0);
Texture2D<float4> Fovea : register(t1);
SamplerState Linear : register(s0);
RWTexture2D<float4> Target : register(u0);
float Weight(float2 p) {
    if (p.x < Crop.x || p.y < Crop.y || p.x >= Crop.x + Crop.z || p.y >= Crop.y + Crop.w) return 0;
    if (!(Feather > 0)) return 1;
    float d = Feather;
    if (Crop.x > 0) d = min(d, p.x - Crop.x);
    if (Crop.y > 0) d = min(d, p.y - Crop.y);
    if (Crop.x + Crop.z < OutSize.x) d = min(d, Crop.x + Crop.z - p.x);
    if (Crop.y + Crop.w < OutSize.y) d = min(d, Crop.y + Crop.w - p.y);
    return saturate(d / Feather);
}
[numthreads(8,8,1)]
void CS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 p = float2(id.xy) + 0.5;
    const float w = Weight(p);
    float4 c = 0;
    if (w < 1) {
        c = Frame.SampleLevel(Linear, p / OutSize - Jitter * InvRender, 0);
        if (Show > 0.5) c.rgb = lerp(c.rgb, float3(1, 0, 0), 0.25);
    }
    if (w > 0) c = lerp(c, Fovea.Load(int3(int2(id.xy) - int2(Crop.xy), 0)), w);
    Target[id.xy] = c;
}
)";
struct alignas(16) CropMotionConstants {
    int origin[2]; float shift[2];
    unsigned size[2], padding[2];
};
static_assert(sizeof(CropMotionConstants)==32);
struct alignas(16) ComposeConstants {
    float outSize[2], jitter[2], invRender[2], feather, show, crop[4];
};
static_assert(sizeof(ComposeConstants)==48);

struct alignas(16) SharpenConstants {
    float peak, padding[3];
    unsigned size[2], padding2[2];
};
static_assert(sizeof(SharpenConstants)==32);

struct alignas(16) MotionConstants {
    float prevFromCur[4][4];
    float size[2], invSize[2];
    float valid, offset[2], padding;
};
static_assert(sizeof(MotionConstants)==96);

DXGI_FORMAT UnormOf(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
bool DepthFamily(DXGI_FORMAT format) {
    return format==DXGI_FORMAT_R24G8_TYPELESS || format==DXGI_FORMAT_D24_UNORM_S8_UINT;
}
std::string Hex(const char* what, long value) {
    char text[160];
    std::snprintf(text,sizeof(text),"%s failed (0x%08lx)",what,static_cast<unsigned long>(value));
    return text;
}

void Multiply(const double a[4][4], const double b[4][4], double out[4][4]) {
    for (int r=0;r<4;++r) for (int c=0;c<4;++c) {
        double sum=0; for (int k=0;k<4;++k) sum+=a[r][k]*b[k][c];
        out[r][c]=sum;
    }
}
void Widen(const pinned::NativeMatrix4& m, double out[4][4]) {
    for (int r=0;r<4;++r) for (int c=0;c<4;++c) out[r][c]=m.m[r][c];
}
bool Invert(const double m[4][4], double out[4][4]) {
    double a[4][8];
    for (int r=0;r<4;++r) for (int c=0;c<8;++c) a[r][c]=c<4 ? m[r][c] : (c-4==r ? 1.0 : 0.0);
    for (int col=0;col<4;++col) {
        int pivot=col;
        for (int r=col+1;r<4;++r) if (std::fabs(a[r][col])>std::fabs(a[pivot][col])) pivot=r;
        if (!(std::fabs(a[pivot][col])>1e-30)) return false;
        if (pivot!=col) for (int c=0;c<8;++c) std::swap(a[pivot][c],a[col][c]);
        const double scale=1.0/a[col][col];
        for (int c=0;c<8;++c) a[col][c]*=scale;
        for (int r=0;r<4;++r) if (r!=col) {
            const double f=a[r][col];
            if (f!=0) for (int c=0;c<8;++c) a[r][c]-=f*a[col][c];
        }
    }
    for (int r=0;r<4;++r) for (int c=0;c<4;++c) out[r][c]=a[r][c+4];
    return true;
}
float Halton(std::uint32_t index, std::uint32_t base) {
    float f=1.0f, r=0.0f;
    while (index) { f/=static_cast<float>(base); r+=f*static_cast<float>(index%base); index/=base; }
    return r;
}
} // namespace

bool ParseDlssMode(std::wstring_view text, DlssMode& mode) noexcept {
    std::wstring lower;
    for (auto ch:text) if (ch!=L' ' && ch!=L'_' && ch!=L'-') lower+=static_cast<wchar_t>(std::towlower(ch));
    if (lower.empty() || lower==L"off" || lower==L"0") { mode=DlssMode::Off; return true; }
    if (lower==L"dlaa") { mode=DlssMode::Dlaa; return true; }
    if (lower==L"quality") { mode=DlssMode::Quality; return true; }
    if (lower==L"balanced") { mode=DlssMode::Balanced; return true; }
    if (lower==L"performance") { mode=DlssMode::Performance; return true; }
    if (lower==L"ultraperformance") { mode=DlssMode::UltraPerformance; return true; }
    return false;
}
const char* DlssModeName(DlssMode mode) noexcept {
    switch (mode) {
    case DlssMode::Dlaa: return "DLAA";
    case DlssMode::Quality: return "Quality";
    case DlssMode::Balanced: return "Balanced";
    case DlssMode::Performance: return "Performance";
    case DlssMode::UltraPerformance: return "UltraPerformance";
    default: return "Off";
    }
}
double DlssRenderRatio(DlssMode mode) noexcept {
    switch (mode) {
    case DlssMode::Dlaa: return 1.0;
    case DlssMode::Quality: return 2.0/3.0;
    case DlssMode::Balanced: return 0.58;
    case DlssMode::Performance: return 0.5;
    case DlssMode::UltraPerformance: return 1.0/3.0;
    default: return 1.0;
    }
}
unsigned DlssRenderExtent(unsigned output, DlssMode mode) noexcept {
    if (!output) return 0;
    const auto value=static_cast<unsigned>(std::lround(static_cast<double>(output)*DlssRenderRatio(mode)));
    return std::clamp(value,1u,output);
}
DlssJitter DlssJitterForPhase(std::uint32_t phase, unsigned renderWidth, unsigned outputWidth) noexcept {
    // NVIDIA's guidance: at least 8 phases, times the squared upscale factor.
    const double scale=renderWidth ? static_cast<double>(outputWidth)/renderWidth : 1.0;
    const auto phases=std::clamp(static_cast<std::uint32_t>(std::ceil(8.0*scale*scale)),8u,72u);
    const std::uint32_t k=phase%phases+1;
    return {Halton(k,2)-0.5f, Halton(k,3)-0.5f};
}
bool DlssReprojection(const pinned::NativeMatrix4& viewCur, const pinned::NativeMatrix4& projCur,
                      const pinned::NativeMatrix4& viewPrev, const pinned::NativeMatrix4& projPrev,
                      float out[4][4]) noexcept {
    double vc[4][4],pc[4][4],vp[4][4],pp[4][4],cur[4][4],prev[4][4],inverse[4][4],result[4][4];
    Widen(viewCur,vc);Widen(projCur,pc);Widen(viewPrev,vp);Widen(projPrev,pp);
    Multiply(vc,pc,cur);Multiply(vp,pp,prev);
    if (!Invert(cur,inverse)) return false;
    Multiply(inverse,prev,result);
    for (int r=0;r<4;++r) for (int c=0;c<4;++c) {
        if (!std::isfinite(result[r][c])) return false;
        out[r][c]=static_cast<float>(result[r][c]);
    }
    return true;
}
void DlssViewOrigin(const pinned::NativeMatrix4& view, double origin[3]) noexcept {
    for (int j=0;j<3;++j) {
        double sum=0;
        for (int i=0;i<3;++i) sum+=static_cast<double>(view.m[3][i])*view.m[j][i];
        origin[j]=-sum;
    }
}

struct DlssUpscaler::Impl {
    std::wstring ngxDirectory, dataDirectory;
    ID3D11Device* device=nullptr;
    ComPtr<ID3D11DeviceContext1> context;
    ComPtr<ID3DDeviceContextState> privateState;
    ComPtr<ID3D11ComputeShader> motionShader, sharpenShader, cropMotionShader, composeShader;
    ComPtr<ID3D11Buffer> constants, sharpenConstants, cropMotionConstants, composeConstants;
    ComPtr<ID3D11SamplerState> linear;
    bool foveaReady=false, foveaBroken=false;
    NVSDK_NGX_Parameter* params=nullptr;
    bool ngxReady=false, attempted=false;
    struct Eye {
        ComPtr<ID3D11Texture2D> colorIn, depthCopy, depthOut, motion;
        ComPtr<ID3D11Texture2D> upscaled; // DLSS output before sharpening.
        ComPtr<ID3D11ShaderResourceView> upscaledView;
        ComPtr<ID3D11ShaderResourceView> depthView;
        ComPtr<ID3D11UnorderedAccessView> motionUav, depthUav;
        NVSDK_NGX_Handle* feature=nullptr;
        unsigned renderWidth=0, renderHeight=0, outputWidth=0, outputHeight=0;
        unsigned depthWidth=0, depthHeight=0;
        DXGI_FORMAT colorFormat=DXGI_FORMAT_UNKNOWN;
        pinned::NativeMatrix4 previousView{}, previousProjection{};
        bool historyValid=false;
        // Foveated DLSS.
        ComPtr<ID3D11ShaderResourceView> colorInView, motionView;
        ComPtr<ID3D11Texture2D> cropMotion, cropOut;
        ComPtr<ID3D11UnorderedAccessView> cropMotionUav;
        ComPtr<ID3D11ShaderResourceView> cropOutView;
        NVSDK_NGX_Handle* cropFeature=nullptr;
        unsigned cropWidth=0, cropHeight=0, cropOutWidth=0, cropOutHeight=0;
        foveation::CropState crop{};
        bool cropUsed=false, wholeUsed=false;
    };
    std::array<Eye,4> eyes; // 0,1: the eyes; 2,3: quad views' inner views.

    bool Initialise(ID3D11Device* suppliedDevice, ID3D11DeviceContext* supplied, DlssMode mode, std::string& error) {
        if (ngxReady) {
            if (suppliedDevice!=device) { error="DLSS device changed"; return false; }
            return true;
        }
        if (attempted) { error="DLSS initialisation already failed"; return false; }
        attempted=true;
        device=suppliedDevice;
        if (FAILED(supplied->QueryInterface(IID_PPV_ARGS(&context)))) { error="ID3D11DeviceContext1 unavailable"; return false; }
        ComPtr<ID3D11Device1> device1;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device1)))) { error="ID3D11Device1 unavailable"; return false; }
        const D3D_FEATURE_LEVEL level=std::min(device->GetFeatureLevel(),D3D_FEATURE_LEVEL_11_1);
        const UINT flags=(device->GetCreationFlags()&D3D11_CREATE_DEVICE_SINGLETHREADED)
            ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0u;
        HRESULT hr=device1->CreateDeviceContextState(flags,&level,1,D3D11_SDK_VERSION,__uuidof(ID3D11Device),nullptr,&privateState);
        if (FAILED(hr)) { error=Hex("CreateDeviceContextState",hr); return false; }
        ComPtr<ID3DBlob> code, messages;
        hr=D3DCompile(kMotionShader,sizeof(kMotionShader)-1,"KF2VR DLSS motion",nullptr,nullptr,"CS","cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&messages);
        if (FAILED(hr)) {
            error="D3DCompile(DLSS motion): ";
            if (messages) error.append(static_cast<const char*>(messages->GetBufferPointer()),messages->GetBufferSize());
            return false;
        }
        hr=device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&motionShader);
        if (FAILED(hr)) { error=Hex("CreateComputeShader(DLSS motion)",hr); return false; }
        code.Reset(); messages.Reset();
        hr=D3DCompile(kSharpenShader,sizeof(kSharpenShader)-1,"KF2VR DLSS sharpen",nullptr,nullptr,"CS","cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&messages);
        if (FAILED(hr)) {
            error="D3DCompile(DLSS sharpen): ";
            if (messages) error.append(static_cast<const char*>(messages->GetBufferPointer()),messages->GetBufferSize());
            return false;
        }
        hr=device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&sharpenShader);
        if (FAILED(hr)) { error=Hex("CreateComputeShader(DLSS sharpen)",hr); return false; }
        D3D11_BUFFER_DESC cb{};cb.ByteWidth=sizeof(MotionConstants);cb.Usage=D3D11_USAGE_DYNAMIC;
        cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;cb.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
        hr=device->CreateBuffer(&cb,nullptr,&constants);
        if (FAILED(hr)) { error=Hex("CreateBuffer(DLSS constants)",hr); return false; }
        cb.ByteWidth=sizeof(SharpenConstants);
        hr=device->CreateBuffer(&cb,nullptr,&sharpenConstants);
        if (FAILED(hr)) { error=Hex("CreateBuffer(DLSS sharpen constants)",hr); return false; }

        const wchar_t* paths[]{ngxDirectory.c_str()};
        NVSDK_NGX_FeatureCommonInfo info{};
        info.PathListInfo.Path=paths;
        info.PathListInfo.Length=ngxDirectory.empty() ? 0u : 1u;
        info.LoggingInfo.MinimumLoggingLevel=NVSDK_NGX_LOGGING_LEVEL_OFF;
        auto result=NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId,NVSDK_NGX_ENGINE_TYPE_CUSTOM,"1.0",
            dataDirectory.c_str(),device,&info);
        if (NVSDK_NGX_FAILED(result)) { error=Hex("NVSDK_NGX_D3D11_Init",result); return false; }
        result=NVSDK_NGX_D3D11_GetCapabilityParameters(&params);
        if (NVSDK_NGX_FAILED(result) || !params) { error=Hex("NVSDK_NGX_D3D11_GetCapabilityParameters",result); return false; }
        int available=0, driverUpdate=0;
        params->Get(NVSDK_NGX_Parameter_SuperSampling_Available,&available);
        params->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver,&driverUpdate);
        if (driverUpdate) { error="DLSS needs a newer NVIDIA driver"; return false; }
        if (!available) { error="DLSS Super Resolution is not available on this GPU/driver"; return false; }
        (void)mode;
        ngxReady=true;
        return true;
    }

    bool Texture(unsigned width, unsigned height, DXGI_FORMAT format, UINT bind, ComPtr<ID3D11Texture2D>& out,
                 const char* what, std::string& error) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width=width;d.Height=height;d.MipLevels=1;d.ArraySize=1;d.Format=format;d.SampleDesc={1,0};
        d.Usage=D3D11_USAGE_DEFAULT;d.BindFlags=bind;
        out.Reset();
        const HRESULT hr=device->CreateTexture2D(&d,nullptr,&out);
        if (FAILED(hr)) { error=Hex(what,hr); return false; }
        return true;
    }

    void ReleaseFeature(Eye& e) {
        if (e.feature) { NVSDK_NGX_D3D11_ReleaseFeature(e.feature); e.feature=nullptr; }
        if (e.cropFeature) { NVSDK_NGX_D3D11_ReleaseFeature(e.cropFeature); e.cropFeature=nullptr; }
        e.cropWidth=e.cropHeight=e.cropOutWidth=e.cropOutHeight=0;
        e.crop={}; e.cropUsed=e.wholeUsed=false;
    }
    static NVSDK_NGX_PerfQuality_Value Quality(DlssMode mode, bool sameSize) {
        if (sameSize) return NVSDK_NGX_PerfQuality_Value_DLAA;
        switch (mode) {
        case DlssMode::Balanced: return NVSDK_NGX_PerfQuality_Value_Balanced;
        case DlssMode::Performance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        case DlssMode::UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        default: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        }
    }
    bool Compile(const char* source, std::size_t size, const char* name, ComPtr<ID3D11ComputeShader>& out, std::string& error) {
        ComPtr<ID3DBlob> code, messages;
        HRESULT hr=D3DCompile(source,size,name,nullptr,nullptr,"CS","cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&messages);
        if (FAILED(hr)) {
            error=std::string("D3DCompile(")+name+"): ";
            if (messages) error.append(static_cast<const char*>(messages->GetBufferPointer()),messages->GetBufferSize());
            return false;
        }
        hr=device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&out);
        if (FAILED(hr)) { error=Hex("CreateComputeShader",hr); return false; }
        return true;
    }
    bool StartFovea(std::string& error) {
        if (foveaReady) return true;
        if (foveaBroken) { error="foveated DLSS failed earlier"; return false; }
        foveaBroken=true;
        if (!Compile(kCropMotionShader,sizeof(kCropMotionShader)-1,"KF2VR DLSS crop motion",cropMotionShader,error) ||
            !Compile(kComposeShader,sizeof(kComposeShader)-1,"KF2VR DLSS compose",composeShader,error)) return false;
        D3D11_BUFFER_DESC cb{};cb.ByteWidth=sizeof(CropMotionConstants);cb.Usage=D3D11_USAGE_DYNAMIC;
        cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;cb.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
        HRESULT hr=device->CreateBuffer(&cb,nullptr,&cropMotionConstants);
        if (FAILED(hr)) { error=Hex("CreateBuffer(DLSS crop motion constants)",hr); return false; }
        cb.ByteWidth=sizeof(ComposeConstants);
        hr=device->CreateBuffer(&cb,nullptr,&composeConstants);
        if (FAILED(hr)) { error=Hex("CreateBuffer(DLSS compose constants)",hr); return false; }
        D3D11_SAMPLER_DESC sd{};
        sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc=D3D11_COMPARISON_NEVER; sd.MaxLOD=D3D11_FLOAT32_MAX;
        hr=device->CreateSamplerState(&sd,&linear);
        if (FAILED(hr)) { error=Hex("CreateSamplerState(DLSS compose)",hr); return false; }
        foveaBroken=false; foveaReady=true;
        return true;
    }
    // The eye's crop resources and its own DLSS feature, cw x ch in, cow x coh out.
    bool EnsureCrop(Eye& e, DlssMode mode, unsigned cw, unsigned ch, unsigned cow, unsigned coh, DXGI_FORMAT outFormat,
                    std::string& error) {
        if (!e.colorInView) {
            HRESULT hr=device->CreateShaderResourceView(e.colorIn.Get(),nullptr,&e.colorInView);
            if (FAILED(hr)) { error=Hex("CreateShaderResourceView(DLSS colour)",hr); return false; }
        }
        if (!e.motionView) {
            HRESULT hr=device->CreateShaderResourceView(e.motion.Get(),nullptr,&e.motionView);
            if (FAILED(hr)) { error=Hex("CreateShaderResourceView(DLSS motion)",hr); return false; }
        }
        D3D11_TEXTURE2D_DESC od{};
        if (e.cropOut) e.cropOut->GetDesc(&od);
        if (e.cropFeature && e.cropWidth==cw && e.cropHeight==ch && e.cropOutWidth==cow && e.cropOutHeight==coh &&
            od.Format==outFormat) return true;
        if (e.cropFeature) { NVSDK_NGX_D3D11_ReleaseFeature(e.cropFeature); e.cropFeature=nullptr; }
        if (!Texture(cw,ch,DXGI_FORMAT_R16G16_FLOAT,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS,e.cropMotion,"CreateTexture2D(DLSS crop motion)",error)) return false;
        if (!Texture(cow,coh,outFormat,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS,e.cropOut,"CreateTexture2D(DLSS crop output)",error)) return false;
        e.cropMotionUav.Reset(); e.cropOutView.Reset();
        HRESULT hr=device->CreateUnorderedAccessView(e.cropMotion.Get(),nullptr,&e.cropMotionUav);
        if (FAILED(hr)) { error=Hex("CreateUnorderedAccessView(DLSS crop motion)",hr); return false; }
        hr=device->CreateShaderResourceView(e.cropOut.Get(),nullptr,&e.cropOutView);
        if (FAILED(hr)) { error=Hex("CreateShaderResourceView(DLSS crop output)",hr); return false; }
        NVSDK_NGX_DLSS_Create_Params create{};
        create.Feature.InWidth=cw;create.Feature.InHeight=ch;
        create.Feature.InTargetWidth=cow;create.Feature.InTargetHeight=coh;
        create.Feature.InPerfQualityValue=Quality(mode,cw==cow && ch==coh);
        create.InFeatureCreateFlags=NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        const auto result=NGX_D3D11_CREATE_DLSS_EXT(context.Get(),&e.cropFeature,params,&create);
        if (NVSDK_NGX_FAILED(result) || !e.cropFeature) { e.cropFeature=nullptr; error=Hex("NGX_D3D11_CREATE_DLSS_EXT(crop)",result); return false; }
        e.cropWidth=cw;e.cropHeight=ch;e.cropOutWidth=cow;e.cropOutHeight=coh;
        e.crop={}; e.cropUsed=false;
        return true;
    }
    template<class T> bool Upload(ID3D11Buffer* buffer, const T& value) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(buffer,0,D3D11_MAP_WRITE_DISCARD,0,&mapped))) return false;
        std::memcpy(mapped.pData,&value,sizeof(value));
        context->Unmap(buffer,0);
        return true;
    }

    bool EnsureEye(Eye& e, DlssMode mode, DXGI_FORMAT colorFormat, unsigned rw, unsigned rh,
                   unsigned ow, unsigned oh, unsigned dw, unsigned dh, bool whole, std::string& error) {
        if (e.colorFormat!=colorFormat || e.renderWidth!=rw || e.renderHeight!=rh) {
            if (!Texture(rw,rh,colorFormat,D3D11_BIND_SHADER_RESOURCE,e.colorIn,"CreateTexture2D(DLSS colour)",error)) return false;
            if (!Texture(rw,rh,DXGI_FORMAT_R32_FLOAT,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS,e.depthOut,"CreateTexture2D(DLSS depth)",error)) return false;
            if (!Texture(rw,rh,DXGI_FORMAT_R16G16_FLOAT,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS,e.motion,"CreateTexture2D(DLSS motion)",error)) return false;
            e.motionUav.Reset();e.depthUav.Reset();e.colorInView.Reset();e.motionView.Reset();
            HRESULT hr=device->CreateUnorderedAccessView(e.motion.Get(),nullptr,&e.motionUav);
            if (FAILED(hr)) { error=Hex("CreateUnorderedAccessView(DLSS motion)",hr); return false; }
            hr=device->CreateUnorderedAccessView(e.depthOut.Get(),nullptr,&e.depthUav);
            if (FAILED(hr)) { error=Hex("CreateUnorderedAccessView(DLSS depth)",hr); return false; }
            ReleaseFeature(e);
            e.historyValid=false;
        }
        if (e.depthWidth!=dw || e.depthHeight!=dh || !e.depthCopy) {
            if (!Texture(dw,dh,DXGI_FORMAT_R24G8_TYPELESS,D3D11_BIND_SHADER_RESOURCE,e.depthCopy,"CreateTexture2D(DLSS depth copy)",error)) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format=DXGI_FORMAT_R24_UNORM_X8_TYPELESS;v.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D;v.Texture2D.MipLevels=1;
            e.depthView.Reset();
            const HRESULT hr=device->CreateShaderResourceView(e.depthCopy.Get(),&v,&e.depthView);
            if (FAILED(hr)) { error=Hex("CreateShaderResourceView(DLSS depth copy)",hr); return false; }
            e.depthWidth=dw;e.depthHeight=dh;
        }
        if (e.outputWidth!=ow || e.outputHeight!=oh) { ReleaseFeature(e); e.historyValid=false; }
        if (whole && !e.feature) {
            NVSDK_NGX_PerfQuality_Value quality=NVSDK_NGX_PerfQuality_Value_MaxQuality;
            switch (mode) {
            case DlssMode::Dlaa: quality=NVSDK_NGX_PerfQuality_Value_DLAA; break;
            case DlssMode::Balanced: quality=NVSDK_NGX_PerfQuality_Value_Balanced; break;
            case DlssMode::Performance: quality=NVSDK_NGX_PerfQuality_Value_MaxPerf; break;
            case DlssMode::UltraPerformance: quality=NVSDK_NGX_PerfQuality_Value_UltraPerformance; break;
            default: break;
            }
            NVSDK_NGX_DLSS_Create_Params create{};
            create.Feature.InWidth=rw;create.Feature.InHeight=rh;
            create.Feature.InTargetWidth=ow;create.Feature.InTargetHeight=oh;
            create.Feature.InPerfQualityValue=quality;
            create.InFeatureCreateFlags=NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
            const auto result=NGX_D3D11_CREATE_DLSS_EXT(context.Get(),&e.feature,params,&create);
            if (NVSDK_NGX_FAILED(result) || !e.feature) {
                e.feature=nullptr;
                error=Hex("NGX_D3D11_CREATE_DLSS_EXT",result);
                return false;
            }
            e.historyValid=false;
        }
        e.colorFormat=colorFormat;
        e.renderWidth=rw;e.renderHeight=rh;e.outputWidth=ow;e.outputHeight=oh;
        return true;
    }

    void Shutdown() {
        for (auto& e:eyes) { ReleaseFeature(e); e=Eye{}; }
        cropMotionShader.Reset();composeShader.Reset();cropMotionConstants.Reset();composeConstants.Reset();linear.Reset();
        foveaReady=false;
        if (params) { NVSDK_NGX_D3D11_DestroyParameters(params); params=nullptr; }
        if (ngxReady && device) NVSDK_NGX_D3D11_Shutdown1(device);
        ngxReady=false;
        constants.Reset();motionShader.Reset();sharpenConstants.Reset();sharpenShader.Reset();
        privateState.Reset();context.Reset();
        device=nullptr;
    }
};

DlssUpscaler::DlssUpscaler() : impl_(std::make_unique<Impl>()) {}
DlssUpscaler::~DlssUpscaler()=default;

void DlssUpscaler::Configure(DlssMode mode, std::wstring ngxDirectory, std::wstring dataDirectory) {
    mode_=mode;
    impl_->ngxDirectory=std::move(ngxDirectory);
    impl_->dataDirectory=std::move(dataDirectory);
}

void DlssUpscaler::Fail(const std::string& why) {
    if (!failed_.exchange(true,std::memory_order_acq_rel)) failure_=why;
}

void DlssUpscaler::Reset() noexcept {
    for (auto& e:impl_->eyes) e.historyValid=false;
}

void DlssUpscaler::Shutdown() noexcept {
    impl_->Shutdown();
}

bool DlssUpscaler::Evaluate(ID3D11Device* device, ID3D11DeviceContext* context, unsigned eye,
                            ID3D11Texture2D* color, ID3D11Texture2D* depth, ID3D11Texture2D* output,
                            const DlssEyeInput& input, std::string& error) {
    error.clear();
    if (!Active()) { error="DLSS inactive"; return false; }
    if (eye>3 || !device || !context || !color || !depth || !output || !input.valid) { error="DLSS input missing"; return false; }
    auto& p=*impl_;
    if (!p.Initialise(device,context,mode_,error)) { Fail(error); return false; }
    D3D11_TEXTURE2D_DESC cd{},dd{},od{};
    color->GetDesc(&cd);depth->GetDesc(&dd);output->GetDesc(&od);
    const unsigned rw=input.renderWidth, rh=input.renderHeight;
    const DXGI_FORMAT colorFormat=UnormOf(cd.Format);
    const unsigned rx=input.renderX, ry=input.renderY;
    if (!rw || !rh || rx>cd.Width || ry>cd.Height || rw>cd.Width-rx || rh>cd.Height-ry
        || cd.SampleDesc.Count!=1 || colorFormat==DXGI_FORMAT_UNKNOWN) {
        error="DLSS colour does not match the eye render size/format"; return false;
    }
    if (!DepthFamily(dd.Format) || dd.SampleDesc.Count!=1 || dd.Width<rx+rw || dd.Height<ry+rh) {
        error="DLSS scene depth does not cover the eye render"; return false;
    }
    if (UnormOf(od.Format)!=colorFormat || !(od.BindFlags&D3D11_BIND_UNORDERED_ACCESS) || od.Width<rw || od.Height<rh) {
        error="DLSS output texture is unusable"; return false;
    }
    auto& e=p.eyes[eye];

    // Copies are independent of pipeline state; take them in the game's state.
    // A depth-stencil copy must be whole-subresource.
    // EnsureEye may create the NGX feature, which binds state: do it privately.
    ComPtr<ID3DDeviceContextState> gameState;
    p.context->SwapDeviceContextState(p.privateState.Get(),&gameState);
    struct Restore {
        ID3D11DeviceContext1* context; ID3DDeviceContextState* state;
        ~Restore() { context->SwapDeviceContextState(state,nullptr); }
    } restore{p.context.Get(),gameState.Get()};

    // Foveated: a crop of the eye's render, its share of each axis, in whole
    // 16-pixel steps; off when the crop would be the whole eye.
    const double axisShare=std::clamp(static_cast<double>(foveaArea_),0.1,1.0);
    const unsigned cw=foveation::CropSize(rw,static_cast<float>(axisShare),16), ch=foveation::CropSize(rh,static_cast<float>(axisShare),16);
    bool fovea=fovea_ && !p.foveaBroken && (cw<rw || ch<rh);
    if (!p.EnsureEye(e,mode_,colorFormat,rw,rh,od.Width,od.Height,dd.Width,dd.Height,!fovea,error)) { Fail(error); return false; }
    const D3D11_BOX box{rx,ry,0,rx+rw,ry+rh,1};
    p.context->CopySubresourceRegion(e.colorIn.Get(),0,0,0,0,color,0,&box);
    p.context->CopyResource(e.depthCopy.Get(),depth);

    // Camera-only reprojection. A cut (travel, teleport, respawn) resets history.
    bool reset=!e.historyValid;
    MotionConstants constants{};
    if (!reset) {
        double now[3],before[3];
        DlssViewOrigin(input.view,now);DlssViewOrigin(e.previousView,before);
        const double dx=now[0]-before[0],dy=now[1]-before[1],dz=now[2]-before[2];
        if (dx*dx+dy*dy+dz*dz>300.0*300.0 ||
            !DlssReprojection(input.view,input.projection,e.previousView,e.previousProjection,constants.prevFromCur))
            reset=true;
    }
    constants.valid=reset ? 0.0f : 1.0f;
    constants.offset[0]=static_cast<float>(rx);constants.offset[1]=static_cast<float>(ry);
    constants.size[0]=static_cast<float>(rw);constants.size[1]=static_cast<float>(rh);
    constants.invSize[0]=1.0f/static_cast<float>(rw);constants.invSize[1]=1.0f/static_cast<float>(rh);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr=p.context->Map(p.constants.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&mapped);
    if (FAILED(hr)) { error=Hex("Map(DLSS constants)",hr); return false; }
    std::memcpy(mapped.pData,&constants,sizeof(constants));
    p.context->Unmap(p.constants.Get(),0);

    ID3D11ShaderResourceView* srv=e.depthView.Get();
    ID3D11UnorderedAccessView* uavs[]{e.motionUav.Get(),e.depthUav.Get()};
    ID3D11Buffer* cb=p.constants.Get();
    p.context->CSSetShader(p.motionShader.Get(),nullptr,0);
    p.context->CSSetConstantBuffers(0,1,&cb);
    p.context->CSSetShaderResources(0,1,&srv);
    p.context->CSSetUnorderedAccessViews(0,2,uavs,nullptr);
    p.context->Dispatch((rw+7)/8,(rh+7)/8,1);
    ID3D11ShaderResourceView* nullSrv=nullptr;
    ID3D11UnorderedAccessView* nullUavs[2]{};
    p.context->CSSetShaderResources(0,1,&nullSrv);
    p.context->CSSetUnorderedAccessViews(0,2,nullUavs,nullptr);
    p.context->CSSetShader(nullptr,nullptr,0);

    // With sharpening, DLSS (or the fovea's compose) writes an intermediate
    // that CAS then filters into the caller's output; without it, the output.
    const bool sharpen=sharpness_>0.0f;
    if (sharpen) {
        D3D11_TEXTURE2D_DESC ud{};
        if (e.upscaled) e.upscaled->GetDesc(&ud);
        if (!e.upscaled || ud.Width!=od.Width || ud.Height!=od.Height || ud.Format!=od.Format) {
            if (!p.Texture(od.Width,od.Height,od.Format,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS,
                    e.upscaled,"CreateTexture2D(DLSS upscaled)",error)) { Fail(error); return false; }
            e.upscaledView.Reset();
            hr=device->CreateShaderResourceView(e.upscaled.Get(),nullptr,&e.upscaledView);
            if (FAILED(hr)) { error=Hex("CreateShaderResourceView(DLSS upscaled)",hr); Fail(error); return false; }
        }
    }
    ID3D11Texture2D* const target=sharpen ? e.upscaled.Get() : output;

    if (fovea) {
        std::string why;
        const unsigned cow=foveation::CropOutput(cw,rw,od.Width), coh=foveation::CropOutput(ch,rh,od.Height);
        ComPtr<ID3D11UnorderedAccessView> targetUav;
        if (!p.StartFovea(why) || !p.EnsureCrop(e,mode_,cw,ch,cow,coh,od.Format,why) ||
            FAILED(device->CreateUnorderedAccessView(target,nullptr,&targetUav))) {
            if (why.empty()) why="CreateUnorderedAccessView(DLSS compose target) failed";
            p.foveaBroken=true;
            foveaFallbacks_.fetch_add(1);
            foveaWhy_=why;
            fovea=false;
            // The whole eye's feature, made now.
            if (!p.EnsureEye(e,mode_,colorFormat,rw,rh,od.Width,od.Height,dd.Width,dd.Height,true,error)) { Fail(error); return false; }
        } else {
            const float gx=input.gazeValid ? input.gazeX : rw*.5f, gy=input.gazeValid ? input.gazeY : rh*.5f;
            const auto place=foveation::PlaceCrop(e.crop,rw,rh,cw,ch,gx,gy,16,.25f);
            const bool cropReset=reset || place.reset || !e.cropUsed;
            if (cropReset) foveaResets_.fetch_add(1);
            if (place.dx || place.dy) foveaMoves_.fetch_add(1);
            CropMotionConstants mc{};
            mc.origin[0]=place.ox; mc.origin[1]=place.oy;
            mc.shift[0]=static_cast<float>(place.dx)/static_cast<float>(rw);
            mc.shift[1]=static_cast<float>(place.dy)/static_cast<float>(rh);
            mc.size[0]=cw; mc.size[1]=ch;
            if (!p.Upload(p.cropMotionConstants.Get(),mc)) { error="Map(DLSS crop motion constants) failed"; return false; }
            ID3D11ShaderResourceView* mv=e.motionView.Get();
            ID3D11UnorderedAccessView* cmu=e.cropMotionUav.Get();
            ID3D11Buffer* mcb=p.cropMotionConstants.Get();
            p.context->CSSetShader(p.cropMotionShader.Get(),nullptr,0);
            p.context->CSSetConstantBuffers(0,1,&mcb);
            p.context->CSSetShaderResources(0,1,&mv);
            p.context->CSSetUnorderedAccessViews(0,1,&cmu,nullptr);
            p.context->Dispatch((cw+7)/8,(ch+7)/8,1);
            p.context->CSSetShaderResources(0,1,&nullSrv);
            p.context->CSSetUnorderedAccessViews(0,1,nullUavs,nullptr);

            NVSDK_NGX_D3D11_DLSS_Eval_Params eval{};
            eval.Feature.pInColor=e.colorIn.Get();
            eval.Feature.pInOutput=e.cropOut.Get();
            eval.pInDepth=e.depthOut.Get();
            eval.pInMotionVectors=e.cropMotion.Get();
            eval.InJitterOffsetX=-input.jitter.x;
            eval.InJitterOffsetY=-input.jitter.y;
            eval.InRenderSubrectDimensions={cw,ch};
            eval.InColorSubrectBase={static_cast<unsigned>(place.ox),static_cast<unsigned>(place.oy)};
            eval.InDepthSubrectBase=eval.InColorSubrectBase;
            eval.InReset=cropReset ? 1 : 0;
            eval.InMVScaleX=static_cast<float>(rw);
            eval.InMVScaleY=static_cast<float>(rh);
            const auto result=NGX_D3D11_EVALUATE_DLSS_EXT(p.context.Get(),e.cropFeature,p.params,&eval);
            if (NVSDK_NGX_FAILED(result)) { error=Hex("NGX_D3D11_EVALUATE_DLSS_EXT(crop)",result); Fail(error); return false; }
            e.cropUsed=true; e.wholeUsed=false;

            ComposeConstants cc{};
            cc.outSize[0]=static_cast<float>(od.Width); cc.outSize[1]=static_cast<float>(od.Height);
            cc.jitter[0]=input.jitter.x; cc.jitter[1]=input.jitter.y;
            cc.invRender[0]=1.f/rw; cc.invRender[1]=1.f/rh;
            const unsigned cox=std::min(foveation::CropOutput(static_cast<unsigned>(place.ox),rw,od.Width),od.Width-cow);
            const unsigned coy=std::min(foveation::CropOutput(static_cast<unsigned>(place.oy),rh,od.Height),od.Height-coh);
            cc.crop[0]=static_cast<float>(cox); cc.crop[1]=static_cast<float>(coy);
            cc.crop[2]=static_cast<float>(cow); cc.crop[3]=static_cast<float>(coh);
            cc.feather=std::clamp(foveaFeather_,0.f,1.f)*static_cast<float>(std::min(cow,coh))*.5f;
            cc.show=foveaShow_ ? 1.f : 0.f;
            if (!p.Upload(p.composeConstants.Get(),cc)) { error="Map(DLSS compose constants) failed"; return false; }
            ID3D11ShaderResourceView* sources[]{e.colorInView.Get(),e.cropOutView.Get()};
            ID3D11UnorderedAccessView* tu=targetUav.Get();
            ID3D11Buffer* ccb=p.composeConstants.Get();
            ID3D11SamplerState* sampler=p.linear.Get();
            p.context->CSSetShader(p.composeShader.Get(),nullptr,0);
            p.context->CSSetConstantBuffers(0,1,&ccb);
            p.context->CSSetShaderResources(0,2,sources);
            p.context->CSSetSamplers(0,1,&sampler);
            p.context->CSSetUnorderedAccessViews(0,1,&tu,nullptr);
            p.context->Dispatch((od.Width+7)/8,(od.Height+7)/8,1);
            ID3D11ShaderResourceView* nullSrvs[2]{};
            p.context->CSSetShaderResources(0,2,nullSrvs);
            p.context->CSSetUnorderedAccessViews(0,1,nullUavs,nullptr);
            p.context->CSSetShader(nullptr,nullptr,0);
            foveaCrops_.fetch_add(1);
        }
    }
    if (!fovea) {
        NVSDK_NGX_D3D11_DLSS_Eval_Params eval{};
        eval.Feature.pInColor=e.colorIn.Get();
        eval.Feature.pInOutput=target;
        eval.pInDepth=e.depthOut.Get();
        eval.pInMotionVectors=e.motion.Get();
        // DLSS reads the offset as where the content moved: the negated sample offset.
        eval.InJitterOffsetX=-input.jitter.x;
        eval.InJitterOffsetY=-input.jitter.y;
        eval.InRenderSubrectDimensions={rw,rh};
        eval.InReset=(reset || !e.wholeUsed) ? 1 : 0;
        eval.InMVScaleX=static_cast<float>(rw);
        eval.InMVScaleY=static_cast<float>(rh);
        const auto result=NGX_D3D11_EVALUATE_DLSS_EXT(p.context.Get(),e.feature,p.params,&eval);
        if (NVSDK_NGX_FAILED(result)) { error=Hex("NGX_D3D11_EVALUATE_DLSS_EXT",result); Fail(error); return false; }
        e.wholeUsed=true; e.cropUsed=false;
    }

    if (sharpen) {
        ComPtr<ID3D11UnorderedAccessView> sharpenTarget;
        hr=device->CreateUnorderedAccessView(output,nullptr,&sharpenTarget);
        if (FAILED(hr)) { error=Hex("CreateUnorderedAccessView(DLSS sharpen output)",hr); Fail(error); return false; }
        SharpenConstants sc{};
        sc.peak=-1.0f/(8.0f+(5.0f-8.0f)*sharpness_);
        sc.size[0]=od.Width; sc.size[1]=od.Height;
        hr=p.context->Map(p.sharpenConstants.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&mapped);
        if (FAILED(hr)) { error=Hex("Map(DLSS sharpen constants)",hr); return false; }
        std::memcpy(mapped.pData,&sc,sizeof(sc));
        p.context->Unmap(p.sharpenConstants.Get(),0);
        ID3D11ShaderResourceView* source=e.upscaledView.Get();
        ID3D11UnorderedAccessView* uav=sharpenTarget.Get();
        ID3D11Buffer* scb=p.sharpenConstants.Get();
        p.context->CSSetShader(p.sharpenShader.Get(),nullptr,0);
        p.context->CSSetConstantBuffers(0,1,&scb);
        p.context->CSSetShaderResources(0,1,&source);
        p.context->CSSetUnorderedAccessViews(0,1,&uav,nullptr);
        p.context->Dispatch((od.Width+7)/8,(od.Height+7)/8,1);
        p.context->CSSetShaderResources(0,1,&nullSrv);
        p.context->CSSetUnorderedAccessViews(0,1,nullUavs,nullptr);
        p.context->CSSetShader(nullptr,nullptr,0);
    }
    (void)mapped;
    e.previousView=input.view;
    e.previousProjection=input.projection;
    e.historyValid=true;
    return true;
}
std::string DlssUpscaler::FoveaSummary() const {
    char line[512];
    std::snprintf(line,sizeof(line),"DLSS fovea on=%d crop=%.0f%% feather=%.0f%% crops=%llu resets=%llu moves=%llu fallbacks=%llu why=%s",
        fovea_ ? 1 : 0,foveaArea_*100,foveaFeather_*100,static_cast<unsigned long long>(foveaCrops_.load()),
        static_cast<unsigned long long>(foveaResets_.load()),static_cast<unsigned long long>(foveaMoves_.load()),
        static_cast<unsigned long long>(foveaFallbacks_.load()),foveaWhy_.empty() ? "-" : foveaWhy_.c_str());
    return line;
}
} // namespace kf2vr::adapter
