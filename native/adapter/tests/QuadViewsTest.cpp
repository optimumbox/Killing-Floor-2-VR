#include "../QuadViews.h"

#include <cmath>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace kf2vr::adapter;
using Microsoft::WRL::ComPtr;

namespace {
int failures=0;
void Expect(bool condition, const char* what) { if (!condition) { std::printf("FAIL: %s\n",what); ++failures; } }
using Pixels=std::vector<std::uint8_t>;
// A smooth picture of the whole eye: red follows x, green follows y; blue marks the layer.
Pixels Picture(unsigned w, unsigned h, float x0, float y0, float x1, float y1, std::uint8_t mark) {
    Pixels p(static_cast<std::size_t>(w)*h*4);
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
        auto* c=&p[(static_cast<std::size_t>(y)*w+x)*4];
        c[0]=static_cast<std::uint8_t>(std::lround(255*(x0+(x1-x0)*(x+.5f)/w)));
        c[1]=static_cast<std::uint8_t>(std::lround(255*(y0+(y1-y0)*(y+.5f)/h)));
        c[2]=mark; c[3]=255;
    }
    return p;
}
Pixels Read(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC d{}; texture->GetDesc(&d);
    d.Usage=D3D11_USAGE_STAGING; d.BindFlags=0; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&d,nullptr,&staging))) return {};
    context->CopyResource(staging.Get(),texture);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&m))) return {};
    Pixels out(static_cast<std::size_t>(d.Width)*d.Height*4);
    for (unsigned y=0;y<d.Height;++y) std::memcpy(&out[static_cast<std::size_t>(y)*d.Width*4],static_cast<std::uint8_t*>(m.pData)+y*m.RowPitch,d.Width*4);
    context->Unmap(staging.Get(),0);
    return out;
}
}

int main() {
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context))) {
        std::printf("FAIL: WARP device\n"); return 1;
    }
    constexpr unsigned out=128, view=64;
    const QuadWindow window{48,16,view,view};
    std::string error;
    QuadViews quad;
    const auto store=[&](QuadViews::Layer layer, const Pixels& p) {
        auto* t=quad.Target(device.Get(),layer,0,view,view,DXGI_FORMAT_R8G8B8A8_UNORM,error);
        Expect(t!=nullptr,"view texture");
        if (t) { context->UpdateSubresource(t,0,nullptr,p.data(),view*4,0); quad.MarkReady(layer,0); }
    };
    // The game's own state must come back.
    ComPtr<ID3D11Buffer> gameBuffer;
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth=16; bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    device->CreateBuffer(&bd,nullptr,&gameBuffer);
    ID3D11Buffer* bound=gameBuffer.Get(); context->CSSetConstantBuffers(0,1,&bound);

    store(QuadViews::Outer,Picture(view,view,0,0,1,1,0));
    store(QuadViews::Inner,Picture(view,view,48.f/out,16.f/out,112.f/out,80.f/out,255));
    auto* image=quad.Compose(device.Get(),context.Get(),0,window,out,out,.2f,error);
    Expect(image!=nullptr,"composed");
    if (image) {
        const auto p=Read(device.Get(),context.Get(),image);
        const auto at=[&](unsigned x, unsigned y) { return &p[(static_cast<std::size_t>(y)*out+x)*4]; };
        Expect(p.size()==static_cast<std::size_t>(out)*out*4,"output size");
        Expect(at(80,48)[2]==255 && at(10,100)[2]==0 && at(47,48)[2]==0 && at(112,48)[2]==0,"inner only inside its window");
        // Feather: 10% of 64 pixels in from the edge, rising.
        Expect(at(48,48)[2]<at(50,48)[2] && at(50,48)[2]<at(53,48)[2] && at(56,48)[2]==255,"soft edge");
        // Both views show one picture: no jump in position anywhere.
        int worst=0;
        for (unsigned y=2;y<out-2;++y) for (unsigned x=2;x<out-2;++x) {
            worst=std::max(worst,std::abs(at(x,y)[0]-static_cast<int>(std::lround(255*(x+.5f)/out))));
            worst=std::max(worst,std::abs(at(x,y)[1]-static_cast<int>(std::lround(255*(y+.5f)/out))));
        }
        Expect(worst<=2,"both views line up");
    }
    ID3D11Buffer* after=nullptr; context->CSGetConstantBuffers(0,1,&after);
    Expect(after==gameBuffer.Get(),"the game's state is restored");
    if (after) after->Release();

    // An inner view is used once: without a new one the outer fills the eye.
    store(QuadViews::Outer,Picture(view,view,0,0,1,1,0));
    image=quad.Compose(device.Get(),context.Get(),0,window,out,out,.2f,error);
    Expect(image && Read(device.Get(),context.Get(),image)[(48*out+80)*4+2]==0,"outer alone");
    // Nothing new at all: refused, never an old picture.
    Expect(!quad.Compose(device.Get(),context.Get(),0,window,out,out,.2f,error),"no views refused");
    // At the eye's edge the window has no soft edge on that side.
    store(QuadViews::Outer,Picture(view,view,0,0,1,1,0));
    store(QuadViews::Inner,Picture(view,view,0,0,.5f,.5f,255));
    image=quad.Compose(device.Get(),context.Get(),0,{0,0,view,view},out,out,.2f,error);
    Expect(image && Read(device.Get(),context.Get(),image)[2]==255,"sharp to the eye's edge");
    quad.Shutdown();
    if (failures) { std::printf("%d failure(s): %s\n",failures,error.c_str()); return 1; }
    std::printf("quad views: all passed\n");
    return 0;
}
