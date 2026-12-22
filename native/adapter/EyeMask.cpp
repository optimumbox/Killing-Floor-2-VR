#include "EyeMask.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace kf2vr::adapter {
using Microsoft::WRL::ComPtr;
namespace fov = foveation;

namespace eyemask {
namespace {
bool Inside(const float* p, const float* a, const float* b, const float* c) {
    const auto side=[](const float* p, const float* u, const float* v) { return (v[0]-u[0])*(p[1]-u[1])-(v[1]-u[1])*(p[0]-u[0]); };
    const float d1=side(p,a,b), d2=side(p,b,c), d3=side(p,c,a);
    const bool neg=d1<0 || d2<0 || d3<0, pos=d1>0 || d2>0 || d3>0;
    return !(neg && pos);
}
void Quad(std::vector<float>& out, float x0, float y0, float x1, float y1) {
    const float v[]{x0,y0,x1,y0,x1,y1, x0,y0,x1,y1,x0,y1};
    out.insert(out.end(),v,v+12);
}
}

Built Build(const fov::EyeField& f, const std::vector<float>& mesh, float cornerPercent, float maxShare) {
    Built b;
    const float left=f.tanLeft, right=f.tanRight, up=f.tanUp, down=f.tanDown;
    if (!(left<right) || !(down<up)) { b.why="the eye's angles are not a box"; return b; }
    // A tangent to the eye rect's clip space (x right, y up).
    const auto px=[&](float t) { return 2.f*(t-left)/(right-left)-1.f; };
    const auto py=[&](float t) { return 2.f*(t-down)/(up-down)-1.f; };
    // The runtime's mesh, only when every vertex lies within the eye's angles
    // (5% slack): a mesh in other units would black out the view.
    if (!mesh.empty()) {
        const float sx=.05f*(right-left), sy=.05f*(up-down);
        bool fits=mesh.size()%6==0;
        for (std::size_t i=0;fits && i+1<mesh.size();i+=2)
            if (!(mesh[i]>=left-sx && mesh[i]<=right+sx && mesh[i+1]>=down-sy && mesh[i+1]<=up+sy)) fits=false;
        if (fits) {
            for (std::size_t i=0;i+1<mesh.size();i+=2) { b.clip.push_back(px(mesh[i])); b.clip.push_back(py(mesh[i+1])); }
            b.meshUsed=true;
        } else b.why="the runtime's hidden area does not lie within the eye's angles: not used";
    }
    // No mesh: a round lens on the axis, its radius cornerPercent of the
    // farthest side; everything outside it filled, in columns, each keeping
    // the circle's tallest point within it.
    if (!b.meshUsed && cornerPercent>0) {
        const float r=cornerPercent/100.f*std::max(std::max(-left,right),std::max(up,-down));
        const auto half=[&](float x) { const float u=x/r; return u*u<1 ? r*std::sqrt(1-u*u) : 0.f; };
        constexpr int kColumns=64;
        for (int i=0;i<kColumns;++i) {
            const float x0=left+(right-left)*i/kColumns, x1=left+(right-left)*(i+1)/kColumns;
            const float h=(x0<=0 && 0<=x1) ? r : std::max(half(x0),half(x1));
            if (h<up) { Quad(b.clip,px(x0),py(h),px(x1),py(up)); b.rects.push_back({x0,x1,h,up}); }
            if (-h>down) { Quad(b.clip,px(x0),py(down),px(x1),py(-h)); b.rects.push_back({x0,x1,down,-h}); }
        }
        b.circle=true;
    }
    // The share on a grid: each sample once however many triangles hold it.
    int hit=0;
    constexpr int n=64;
    for (int gy=0;gy<n;++gy) for (int gx=0;gx<n;++gx) {
        const float p[2]{-1+(gx+.5f)*2.f/n,-1+(gy+.5f)*2.f/n};
        for (std::size_t t=0;t+5<b.clip.size();t+=6)
            if (Inside(p,&b.clip[t],&b.clip[t+2],&b.clip[t+4])) { ++hit; break; }
    }
    b.share=static_cast<float>(hit)/(n*n);
    if (b.share>maxShare) {
        char text[160];
        std::snprintf(text,sizeof(text),"the mask would cover %.0f%% of the picture (over %.0f%%): a mapping error, nothing filled",
            b.share*100,maxShare*100);
        b=Built{}; b.why=text;
    }
    return b;
}
}

void EyeMask::Publish(const fov::Eye (&eyes)[2], const std::vector<float> (&meshes)[2], unsigned atlasWidth,
                      unsigned atlasHeight) {
    if (!enabled_) return;
    bool changed=false;
    AcquireSRWLockExclusive(&lock_);
    for (int e=0;e<2;++e) {
        const auto& a=eyes_[e]; const auto& b=eyes[e];
        if (std::fabs(a.field.tanLeft-b.field.tanLeft)>1e-5f || std::fabs(a.field.tanRight-b.field.tanRight)>1e-5f ||
            std::fabs(a.field.tanUp-b.field.tanUp)>1e-5f || std::fabs(a.field.tanDown-b.field.tanDown)>1e-5f ||
            a.rect.x!=b.rect.x || a.rect.y!=b.rect.y || a.rect.width!=b.rect.width || a.rect.height!=b.rect.height ||
            meshes_[e]!=meshes[e]) changed=true;
    }
    if (changed || atlasWidth!=atlasWidth_ || atlasHeight!=atlasHeight_) {
        for (int e=0;e<2;++e) { eyes_[e]=eyes[e]; meshes_[e]=meshes[e]; }
        atlasWidth_=atlasWidth; atlasHeight_=atlasHeight;
        ++generation_;
        // The wholly hidden rectangles in the pair's pixels, for VRS.
        hidden_.clear();
        for (int e=0;e<2;++e) {
            const auto built=eyemask::Build(eyes[e].field,meshes[e],cornerPercent_);
            share_[e]=built.share; meshUsed_[e]=built.meshUsed; circle_[e]=built.circle;
            if (e==0) why_.clear();
            if (!built.why.empty()) why_=built.why;
            for (const auto& r:built.rects) {
                float x0=0,y0=0,x1=0,y1=0;
                fov::TangentsToPixel({r.l,r.u},eyes[e].rect,eyes[e].field,x0,y0);
                fov::TangentsToPixel({r.r,r.d},eyes[e].rect,eyes[e].field,x1,y1);
                hidden_.push_back({x0,y0,x1,y1});
            }
        }
        hiddenGeneration_.fetch_add(1,std::memory_order_acq_rel);
    }
    ReleaseSRWLockExclusive(&lock_);
}

std::vector<fov::PixelRect> EyeMask::HiddenRects() const {
    AcquireSRWLockShared(&lock_);
    auto copy=hidden_;
    ReleaseSRWLockShared(&lock_);
    return copy;
}

bool EyeMask::Start(ID3D11DeviceContext* context) {
    if (started_) return true;
    if (failed_) return false;
    owner_=context;
    context->GetDevice(&device_);
    ComPtr<ID3D11Device1> device1;
    D3D_FEATURE_LEVEL level=std::min(device_->GetFeatureLevel(),D3D_FEATURE_LEVEL_11_1), chosen{};
    const UINT flags=(device_->GetCreationFlags()&D3D11_CREATE_DEVICE_SINGLETHREADED)
        ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0u;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&context_))) || FAILED(device_.As(&device1)) ||
        FAILED(device1->CreateDeviceContextState(flags,&level,1,D3D11_SDK_VERSION,__uuidof(ID3D11Device),&chosen,&state_))) {
        failed_=true; why_="D3D11.1 state isolation unavailable"; return false;
    }
    // Each vertex at its clip-space x, y and the fill's depth (b0.x).
    constexpr char kVs[]="cbuffer Fill:register(b0){float depth;float3 pad;};"
        "float4 main(float2 p:POSITION):SV_Position{return float4(p,depth,1);}";
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kVs,sizeof(kVs)-1,"KF2VR eye mask",nullptr,nullptr,"main","vs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors))) {
        failed_=true; why_="the fill's vertex shader did not compile"; return false;
    }
    const D3D11_INPUT_ELEMENT_DESC element{"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0};
    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable=TRUE; ds.DepthWriteMask=D3D11_DEPTH_WRITE_MASK_ALL; ds.StencilEnable=FALSE;
    ds.DepthFunc=D3D11_COMPARISON_GREATER_EQUAL;
    D3D11_DEPTH_STENCIL_DESC dz=ds; dz.DepthFunc=D3D11_COMPARISON_LESS_EQUAL;
    D3D11_RASTERIZER_DESC rs{}; rs.FillMode=D3D11_FILL_SOLID; rs.CullMode=D3D11_CULL_NONE; rs.DepthClipEnable=TRUE;
    D3D11_BUFFER_DESC cb{}; cb.ByteWidth=16; cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER; cb.Usage=D3D11_USAGE_DEFAULT;
    if (FAILED(device_->CreateVertexShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&vs_)) ||
        FAILED(device_->CreateInputLayout(&element,1,code->GetBufferPointer(),code->GetBufferSize(),&layout_)) ||
        FAILED(device_->CreateDepthStencilState(&ds,&towardOne_)) || FAILED(device_->CreateDepthStencilState(&dz,&towardZero_)) ||
        FAILED(device_->CreateRasterizerState(&rs,&raster_)) || FAILED(device_->CreateBuffer(&cb,nullptr,&constants_))) {
        failed_=true; why_="the fill's resources could not be made"; return false;
    }
    started_=true;
    return true;
}

// The scene's depth: D24S8 family, one sample, writable, at least the pair's size.
bool EyeMask::SceneDepth(ID3D11DepthStencilView* view, unsigned& width, unsigned& height) {
    for (const Seen& s:seen_) if (s.view==view && view) { width=s.w; height=s.h; return s.scene; }
    Seen s; s.view=view;
    D3D11_DEPTH_STENCIL_VIEW_DESC vd{}; view->GetDesc(&vd);
    ComPtr<ID3D11Resource> r; view->GetResource(&r);
    ComPtr<ID3D11Texture2D> t; D3D11_TEXTURE2D_DESC d{};
    if (r && SUCCEEDED(r.As(&t))) t->GetDesc(&d);
    s.w=d.Width; s.h=d.Height;
    s.scene=t && d.SampleDesc.Count==1 && vd.ViewDimension==D3D11_DSV_DIMENSION_TEXTURE2D &&
        !(vd.Flags&D3D11_DSV_READ_ONLY_DEPTH) &&
        (d.Format==DXGI_FORMAT_R24G8_TYPELESS || d.Format==DXGI_FORMAT_D24_UNORM_S8_UINT);
    seen_[seenNext_++%8]=s;
    width=s.w; height=s.h;
    return s.scene;
}

bool EyeMask::Ready(unsigned eye) {
    EyeFill& f=fill_[eye];
    AcquireSRWLockShared(&lock_);
    const std::uint64_t generation=generation_;
    const bool fresh=f.built!=generation;
    fov::Eye e=eyes_[eye];
    std::vector<float> mesh;
    if (fresh) mesh=meshes_[eye];
    ReleaseSRWLockShared(&lock_);
    f.rect=e.rect;
    if (!fresh) return f.count!=0;
    f.built=generation; f.vb.Reset(); f.count=0;
    if (!e.rect.width || !e.rect.height) return false;
    const auto built=eyemask::Build(e.field,mesh,cornerPercent_);
    if (built.clip.empty()) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth=static_cast<UINT>(built.clip.size()*sizeof(float));
    bd.BindFlags=D3D11_BIND_VERTEX_BUFFER; bd.Usage=D3D11_USAGE_IMMUTABLE;
    D3D11_SUBRESOURCE_DATA data{built.clip.data(),0,0};
    if (FAILED(device_->CreateBuffer(&bd,&data,&f.vb))) return false;
    f.count=static_cast<unsigned>(built.clip.size()/2);
    return true;
}

void EyeMask::AfterClear(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, float cleared,
                         const D3D11_VIEWPORT* viewport, SetTargetsFn setTargets, DrawFn draw) {
    if (!enabled_ || failed_ || !context || !view || !setTargets || !draw) return;
    // Only a clear to the far end tells the direction.
    if (cleared!=0.f && cleared!=1.f) { skippedValue_.fetch_add(1); return; }
    unsigned width=0, height=0;
    unsigned atlasWidth=0, atlasHeight=0;
    AcquireSRWLockShared(&lock_); atlasWidth=atlasWidth_; atlasHeight=atlasHeight_; ReleaseSRWLockShared(&lock_);
    if (atlasWidth!=seenAtlas_[0] || atlasHeight!=seenAtlas_[1]) {
        for (auto& s:seen_) s=Seen{};
        seenAtlas_[0]=atlasWidth; seenAtlas_[1]=atlasHeight;
    }
    if (!atlasWidth || !SceneDepth(view,width,height) || width<atlasWidth || height<atlasHeight) { skippedShape_.fetch_add(1); return; }
    if (!Start(context)) return;
    if (context!=owner_) return; // Only the game's immediate context.
    // The eyes this clear covered: both for a whole clear, else those the
    // clear's rect overlaps by at least half.
    bool eyesHit[2]{};
    for (unsigned e=0;e<2;++e) {
        if (!Ready(e)) continue;
        const auto& r=fill_[e].rect;
        if (!viewport) { eyesHit[e]=true; continue; }
        const float ox=std::max(0.f,std::min(viewport->TopLeftX+viewport->Width,static_cast<float>(r.x+r.width))-std::max(viewport->TopLeftX,static_cast<float>(r.x)));
        const float oy=std::max(0.f,std::min(viewport->TopLeftY+viewport->Height,static_cast<float>(r.y+r.height))-std::max(viewport->TopLeftY,static_cast<float>(r.y)));
        eyesHit[e]=ox*oy>=.5f*r.width*r.height;
    }
    if (!eyesHit[0] && !eyesHit[1]) return;
    const float nearest=cleared==0.f ? 1.f : 0.f;
    ComPtr<ID3DDeviceContextState> saved;
    context_->SwapDeviceContextState(state_.Get(),&saved);
    const float constants[4]{nearest,0,0,0};
    context_->UpdateSubresource(constants_.Get(),0,nullptr,constants,0,0);
    ID3D11Buffer* cb=constants_.Get();
    context_->VSSetShader(vs_.Get(),nullptr,0);
    context_->VSSetConstantBuffers(0,1,&cb);
    context_->PSSetShader(nullptr,nullptr,0);
    context_->IASetInputLayout(layout_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->RSSetState(raster_.Get());
    context_->OMSetDepthStencilState(cleared==0.f ? towardOne_.Get() : towardZero_.Get(),0);
    setTargets(context_.Get(),0,nullptr,view);
    for (unsigned e=0;e<2;++e) {
        if (!eyesHit[e]) continue;
        const auto& r=fill_[e].rect;
        const D3D11_VIEWPORT vp{static_cast<float>(r.x),static_cast<float>(r.y),static_cast<float>(r.width),
            static_cast<float>(r.height),0.f,1.f};
        context_->RSSetViewports(1,&vp);
        ID3D11Buffer* vb=fill_[e].vb.Get(); const UINT stride=8, offset=0;
        context_->IASetVertexBuffers(0,1,&vb,&stride,&offset);
        draw(context_.Get(),fill_[e].count,0);
    }
    setTargets(context_.Get(),0,nullptr,nullptr);
    context_->SwapDeviceContextState(saved.Get(),nullptr);
    fills_.fetch_add(1);
}

std::string EyeMask::Summary() {
    AcquireSRWLockShared(&lock_);
    char line[384];
    std::snprintf(line,sizeof(line),"EyeMask fills=%llu skippedValue=%llu skippedShape=%llu share=%.1f%%/%.1f%% mesh=%d/%d circle=%d/%d corners=%.0f%% why=%s",
        static_cast<unsigned long long>(fills_.load()),static_cast<unsigned long long>(skippedValue_.load()),
        static_cast<unsigned long long>(skippedShape_.load()),share_[0]*100,share_[1]*100,meshUsed_[0],meshUsed_[1],
        circle_[0],circle_[1],cornerPercent_,failed_ ? why_.c_str() : (why_.empty() ? "-" : why_.c_str()));
    ReleaseSRWLockShared(&lock_);
    return line;
}

}
