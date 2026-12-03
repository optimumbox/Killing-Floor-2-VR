#include "GazeVrs.h"

#include <windows.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace kf2vr::adapter {
namespace {
using Microsoft::WRL::ComPtr;
namespace fov = foveation;

// NVAPI through its query interface: nvapi64.dll is the driver's own, so no
// SDK is linked. Ids and layouts as NVAPI's public header (R4xx and later);
// each structure's version is its size with version 1 in the high word.
constexpr unsigned kInitialize=0x0150E828, kGraphicsCaps=0x52B1499A, kCreateView=0x99CA2DFF,
                   kSetView=0x1B0C2F83, kSetRates=0x34F7938F;
constexpr unsigned kTile=16; // NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH/HEIGHT
struct NvCaps { std::uint32_t bits; std::uint32_t reserved[7]; }; // bit 1: variable pixel rate shading
struct NvViewDesc { std::uint32_t version; DXGI_FORMAT format; std::uint32_t dimension; std::uint32_t mip, first, size; };
struct NvViewportRate { std::uint8_t enable; std::int32_t table[16]; };
// NVAPI's D3D11 header is {version, numViewports, pViewports}, 16 bytes; BO3's
// first run met a driver that refused a 24-byte shape with an enable byte, so
// that one is kept only as the answer to -9 (incompatible structure).
struct NvViewportsRates { std::uint32_t version; std::uint32_t count; NvViewportRate* viewports; };
struct NvViewportsRatesAlt { std::uint32_t version; std::uint8_t enable; std::uint32_t count; NvViewportRate* viewports; };
static_assert(sizeof(NvViewportRate)==68 && sizeof(NvViewportsRates)==16 && sizeof(NvViewportsRatesAlt)==24 &&
              sizeof(NvViewDesc)==24, "NVAPI shapes");
constexpr int kIncompatibleStruct=-9;
constexpr std::uint32_t Version1(std::size_t size) { return static_cast<std::uint32_t>(size)|(1u<<16); }
constexpr std::uint32_t kTexture2D=4; // NV_SRRV_DIMENSION_TEXTURE2D
std::int32_t NvRate(fov::Rate r) { return 5+static_cast<std::int32_t>(r); }

using QueryFn=void*(__cdecl*)(unsigned);
using InitFn=int(__cdecl*)();
using CapsFn=int(__cdecl*)(IUnknown*,std::uint32_t,NvCaps*);
using CreateViewFn=int(__cdecl*)(ID3D11Device*,ID3D11Resource*,NvViewDesc*,IUnknown**);
using SetViewFn=int(__cdecl*)(ID3D11DeviceContext*,IUnknown*);
using SetRatesFn=int(__cdecl*)(ID3D11DeviceContext*,void*);

// A gaze move smaller than this (degrees) keeps the pattern: the rings are
// tens of degrees wide, and each rebuild uploads the whole pattern.
const float kMoveCos=std::cos(0.75f*3.14159265f/180.f);

void Log(const char* text) {
    // The adapter's own log is not reachable from here; the caller logs
    // Summary(). Warnings also go to the debugger for local diagnosis.
    OutputDebugStringA(text);
}
}

bool GazeVrs::Configure(bool enabled, Centre centre, const fov::Rings& rings, std::string& why) {
    if (rings.count<1) { why="no rings"; return false; }
    enabled_=enabled; centre_=centre; rings_=rings;
    AcquireSRWLockExclusive(&lock_);
    why_=enabled ? "waiting for the first scene pass" : "off";
    ReleaseSRWLockExclusive(&lock_);
    return true;
}

void GazeVrs::Publish(const fov::Eye (&eyes)[2], bool gazeValid, unsigned atlasWidth, unsigned atlasHeight) {
    if (!enabled_) return;
    AcquireSRWLockExclusive(&lock_);
    published_.eyes[0]=eyes[0]; published_.eyes[1]=eyes[1];
    published_.gazeValid=gazeValid && centre_==Centre::Gaze;
    if (!published_.gazeValid) published_.eyes[0].gaze=published_.eyes[1].gaze={};
    published_.atlasWidth=atlasWidth; published_.atlasHeight=atlasHeight;
    ++published_.serial;
    ReleaseSRWLockExclusive(&lock_);
}

bool GazeVrs::Fail(const std::string& why) {
    failed_=true;
    AcquireSRWLockExclusive(&lock_); why_=why; ReleaseSRWLockExclusive(&lock_);
    Log(("KF2VR GazeVrs: "+why+"; every pixel is shaded as before\n").c_str());
    return false;
}

bool GazeVrs::Start(ID3D11DeviceContext* context) {
    if (started_) return true;
    if (failed_) return false;
    ComPtr<ID3D11Device> device; context->GetDevice(&device);
    device_=device.Get(); // Borrowed: the game's device outlives its immediate context's use here.
    const HMODULE nv=LoadLibraryW(L"nvapi64.dll");
    if (!nv) return Fail("nvapi64.dll is not there (not an NVIDIA driver)");
    const auto query=reinterpret_cast<QueryFn>(GetProcAddress(nv,"nvapi_QueryInterface"));
    if (!query) return Fail("nvapi64.dll has no nvapi_QueryInterface");
    const auto init=reinterpret_cast<InitFn>(query(kInitialize));
    const int status=init ? init() : -1;
    if (status!=0) return Fail("NvAPI_Initialize returned "+std::to_string(status));
    createView_=query(kCreateView); setView_=query(kSetView); setRates_=query(kSetRates);
    if (!createView_ || !setView_ || !setRates_) return Fail("this driver's NVAPI has no D3D11 variable rate shading");
    if (const auto caps=reinterpret_cast<CapsFn>(query(kGraphicsCaps))) {
        NvCaps value{};
        if (caps(device_,Version1(sizeof(NvCaps)),&value)==0 && !(value.bits&2))
            return Fail("this graphics card has no variable rate shading (Turing or newer is needed)");
    }
    started_=true;
    return true;
}

bool GazeVrs::MakeTexture(unsigned tilesW, unsigned tilesH) {
    if (texture_ && tilesW_==tilesW && tilesH_==tilesH) return true;
    if (view_) { view_->Release(); view_=nullptr; }
    if (texture_) { texture_->Release(); texture_=nullptr; }
    D3D11_TEXTURE2D_DESC d{};
    d.Width=tilesW; d.Height=tilesH; d.MipLevels=1; d.ArraySize=1; d.Format=DXGI_FORMAT_R8_UINT;
    d.SampleDesc.Count=1; d.Usage=D3D11_USAGE_DEFAULT; d.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&d,nullptr,&texture_)))
        return Fail("the shading-rate texture could not be made ("+std::to_string(tilesW)+"x"+std::to_string(tilesH)+")");
    NvViewDesc vd{Version1(sizeof(NvViewDesc)),DXGI_FORMAT_R8_UINT,kTexture2D,0,0,0};
    const int status=reinterpret_cast<CreateViewFn>(createView_)(device_,texture_,&vd,&view_);
    if (status!=0 || !view_) return Fail("NvAPI_D3D11_CreateShadingRateResourceView returned "+std::to_string(status));
    tilesW_=tilesW; tilesH_=tilesH; dirty_=true;
    return true;
}

// The viewports' rate table (index = ring, last = outer), or none to stop.
bool GazeVrs::ApplyRates(ID3D11DeviceContext* context, bool on) {
    const auto set=reinterpret_cast<SetRatesFn>(setRates_);
    NvViewportRate rate{};
    rate.enable=1;
    for (auto& entry:rate.table) entry=NvRate(fov::Rate::R1x1);
    for (int i=0;i<rings_.count;++i) rate.table[i]=NvRate(rings_.rate[i]);
    rate.table[rings_.count]=NvRate(rings_.outer);
    NvViewportRate* one=on ? &rate : nullptr;
    int status=kIncompatibleStruct;
    if (ratesLayout_!=24) {
        NvViewportsRates d{Version1(sizeof(NvViewportsRates)),one ? 1u : 0u,one};
        status=set(context,&d);
        if (status==0) ratesLayout_=16;
    }
    if (status==kIncompatibleStruct && ratesLayout_!=16) {
        NvViewportsRatesAlt d{Version1(sizeof(NvViewportsRatesAlt)),static_cast<std::uint8_t>(on),one ? 1u : 0u,one};
        status=set(context,&d);
        if (status==0) ratesLayout_=24;
    }
    if (status!=0) callFailures_.fetch_add(1);
    return status==0;
}

void GazeVrs::Off(ID3D11DeviceContext* context) {
    if (!on_ || !context) return;
    ApplyRates(context,false);
    if (reinterpret_cast<SetViewFn>(setView_)(context,nullptr)!=0) callFailures_.fetch_add(1);
    on_=false;
    offs_.fetch_add(1);
}

// The scene's own depth (KF2: D24S8, single sample) at least the pair's size,
// with every colour target the same size. A depth-only pass (shadows,
// prepass) has no colour target and is never coarser.
bool GazeVrs::SceneBind(UINT count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth,
                        unsigned& width, unsigned& height) {
    if (!depth || !count || !targets) return false;
    ID3D11RenderTargetView* list[8]{};
    for (UINT i=0;i<count && i<8;++i) list[i]=targets[i];
    for (const Seen& s:seen_)
        if (s.depth==depth && std::memcmp(s.targets,list,sizeof(list))==0) { width=s.w; height=s.h; return s.scene; }
    Seen s; s.depth=depth; std::memcpy(s.targets,list,sizeof(list));
    ComPtr<ID3D11Resource> resource; depth->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC d{};
    if (resource && SUCCEEDED(resource.As(&texture))) texture->GetDesc(&d);
    s.w=d.Width; s.h=d.Height;
    s.scene=texture && d.SampleDesc.Count==1 &&
        (d.Format==DXGI_FORMAT_R24G8_TYPELESS || d.Format==DXGI_FORMAT_D24_UNORM_S8_UINT);
    unsigned colour=0;
    for (ID3D11RenderTargetView* view:list) {
        if (!view || !s.scene) continue;
        ++colour;
        ComPtr<ID3D11Resource> r; view->GetResource(&r);
        ComPtr<ID3D11Texture2D> t; D3D11_TEXTURE2D_DESC c{};
        if (!r || FAILED(r.As(&t))) { s.scene=false; continue; }
        t->GetDesc(&c);
        if (c.Width!=d.Width || c.Height!=d.Height || c.SampleDesc.Count!=1) s.scene=false;
    }
    if (!colour) s.scene=false;
    // A released view's address can return for another view; the cache is
    // small and turns over, as the eye mask's and BO3's.
    seen_[seenNext_++%32]=s;
    width=s.w; height=s.h;
    return s.scene;
}

void GazeVrs::Rebuild(ID3D11DeviceContext* context, const Snapshot& snapshot, unsigned tilesW, unsigned tilesH) {
    fov::Eye eyes[2]{snapshot.eyes[0],snapshot.eyes[1]};
    for (auto& eye:eyes) eye.gaze=fov::ClampToField(eye.gaze,eye.field);
    fov::BuildPattern(rings_,eyes,2,tilesW,tilesH,kTile,pattern_);
    context->UpdateSubresource(texture_,0,nullptr,pattern_.data(),tilesW,tilesW*tilesH);
    share_=fov::ShadingShare(rings_,pattern_,eyes,2,tilesW,kTile);
    builtGaze_[0]=eyes[0].gaze; builtGaze_[1]=eyes[1].gaze;
    builtValid_=snapshot.gazeValid;
    builtAtlas_[0]=snapshot.atlasWidth; builtAtlas_[1]=snapshot.atlasHeight;
    dirty_=false;
    rebuilds_.fetch_add(1);
}

void GazeVrs::Targets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets,
                      ID3D11DepthStencilView* depth) {
    if (!enabled_ || failed_) return;
    unsigned width=0, height=0;
    if (!SceneBind(count,targets,depth,width,height)) { Off(context); return; }
    Snapshot snapshot;
    AcquireSRWLockShared(&lock_); snapshot=published_; ReleaseSRWLockShared(&lock_);
    // No pair yet, or the scene target smaller than the pair (a capture):
    // shade it fully.
    if (!snapshot.serial || width<snapshot.atlasWidth || height<snapshot.atlasHeight) { Off(context); return; }
    if (!Start(context)) return;
    const unsigned tilesW=(width+kTile-1)/kTile, tilesH=(height+kTile-1)/kTile;
    if (!MakeTexture(tilesW,tilesH)) return;
    if (snapshot.serial!=builtSerial_) {
        builtSerial_=snapshot.serial;
        bool moved=builtValid_!=snapshot.gazeValid || builtAtlas_[0]!=snapshot.atlasWidth ||
            builtAtlas_[1]!=snapshot.atlasHeight;
        for (int e=0;e<2 && !moved;++e) {
            const auto g=fov::ClampToField(snapshot.eyes[e].gaze,snapshot.eyes[e].field);
            moved=fov::CosBetween(g,builtGaze_[e])<kMoveCos;
        }
        if (moved) dirty_=true;
        (snapshot.gazeValid ? gazeFrames_ : fixedFrames_).fetch_add(1);
    }
    if (dirty_) Rebuild(context,snapshot,tilesW,tilesH);
    if (!on_) {
        if (reinterpret_cast<SetViewFn>(setView_)(context,view_)!=0) { callFailures_.fetch_add(1); return; }
        if (!ApplyRates(context,true)) {
            reinterpret_cast<SetViewFn>(setView_)(context,nullptr);
            Fail("NvAPI_D3D11_RSSetViewportsPixelShadingRates was refused");
            return;
        }
        on_=true;
        AcquireSRWLockExclusive(&lock_); why_="shading"; ReleaseSRWLockExclusive(&lock_);
    }
    binds_.fetch_add(1);
}

std::string GazeVrs::Summary() {
    AcquireSRWLockShared(&lock_);
    const std::string why=why_;
    ReleaseSRWLockShared(&lock_);
    char line[384];
    std::snprintf(line,sizeof(line),
        "GazeVrs state=%s centre=%s binds=%llu offs=%llu rebuilds=%llu gazeFrames=%llu fixedFrames=%llu "
        "callFailures=%llu tiles=%ux%u ratesLayout=%d shading=%.0f%%",
        why.c_str(),centre_==Centre::Gaze ? "gaze" : "fixed",
        static_cast<unsigned long long>(binds_.load()),static_cast<unsigned long long>(offs_.load()),
        static_cast<unsigned long long>(rebuilds_.load()),static_cast<unsigned long long>(gazeFrames_.load()),
        static_cast<unsigned long long>(fixedFrames_.load()),static_cast<unsigned long long>(callFailures_.load()),
        tilesW_,tilesH_,ratesLayout_,share_*100.f);
    return line;
}

}
