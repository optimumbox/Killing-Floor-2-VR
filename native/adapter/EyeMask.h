#pragma once
// The eye mask: the part of each eye's picture the headset's lens never
// shows, filled into the scene's depth as the nearest thing right after the
// game clears that depth, so nothing the game draws afterwards is shaded
// there. Ported from the owner's Black Ops 3 Zombies mod (EYE_MASK.md).
//
// The hidden area is the runtime's mesh (XR_KHR_visibility_mask) when it
// lies within the eye's angles, else a made-up round lens: everything outside
// a circle on the lens axis whose radius is cornerPercent of the eye's
// farthest side (SteamVR gives the Bigscreen Beyond 2 an empty mesh). KF2VR
// draws each eye in its own (off-centre) angles, so BO3's strips outside a
// centred box do not exist here.
//
// The fill tests depth in the game's own direction, learned from the clear's
// value (0: reversed, so the fill writes 1 with GREATER_EQUAL; 1: the fill
// writes 0 with LESS_EQUAL): a test in the other direction can turn the GPU's
// early depth rejection off for the rest of the frame, which cost BO3 more
// than the mask saved.
#include <d3d11_1.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "Foveation.h"

namespace kf2vr::adapter {

namespace eyemask {
// One eye's hidden area: clip-space triangles of its rect (x right, y up,
// three x,y vertices a triangle) and, for the VRS pattern, the tangent-space
// rectangles wholly hidden (the made-up lens's columns; none for a mesh).
struct TangentRect { float l=0, r=0, d=0, u=0; };
struct Built {
    std::vector<float> clip;
    std::vector<TangentRect> rects;
    float share=0;
    bool meshUsed=false, circle=false;
    std::string why;
};
// mesh: the runtime's hidden triangles in tangents (x,y per vertex), or empty.
Built Build(const foveation::EyeField& field, const std::vector<float>& mesh, float cornerPercent, float maxShare=.5f);
}

class EyeMask {
public:
    using SetTargetsFn=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,ID3D11RenderTargetView* const*,ID3D11DepthStencilView*);
    using DrawFn=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,UINT);

    void Configure(bool enabled, float cornerPercent) { enabled_=enabled; cornerPercent_=cornerPercent; }
    bool Enabled() const noexcept { return enabled_; }
    float CornerPercent() const noexcept { return cornerPercent_; }

    // Game thread, each single-pass pair: the eyes' rects in the pair's target
    // and their fields, and each eye's runtime mesh (empty: none yet).
    void Publish(const foveation::Eye (&eyes)[2], const std::vector<float> (&meshes)[2], unsigned atlasWidth,
                 unsigned atlasHeight);
    // For the VRS pattern: each eye's wholly hidden rectangles in the pair's
    // pixels, and a generation that moves when they change.
    std::uint64_t HiddenGeneration() const noexcept { return hiddenGeneration_.load(std::memory_order_acquire); }
    std::vector<foveation::PixelRect> HiddenRects() const;

    // Render thread, right after the game cleared depth on this view to the
    // value `cleared` (whole view; viewport: the clear's own rect, or null).
    void AfterClear(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, float cleared,
                    const D3D11_VIEWPORT* viewport, SetTargetsFn setTargets, DrawFn draw);
    std::string Summary();

private:
    struct EyeFill {
        foveation::EyeRect rect{};
        Microsoft::WRL::ComPtr<ID3D11Buffer> vb; unsigned count=0; std::uint64_t built=~0ull;
    };
    bool Start(ID3D11DeviceContext* context);
    bool Ready(unsigned eye);
    bool SceneDepth(ID3D11DepthStencilView* view, unsigned& width, unsigned& height);

    bool enabled_=false, failed_=false, started_=false;
    float cornerPercent_=100;
    mutable SRWLOCK lock_=SRWLOCK_INIT;
    // Game thread -> render thread (under lock_).
    foveation::Eye eyes_[2]{};
    std::vector<float> meshes_[2];
    unsigned atlasWidth_=0, atlasHeight_=0;
    std::uint64_t generation_=0;
    std::vector<foveation::PixelRect> hidden_;
    std::atomic<std::uint64_t> hiddenGeneration_{0};
    std::string why_="waiting for a picture";
    float share_[2]{};
    bool meshUsed_[2]{}, circle_[2]{};
    // Render thread.
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> layout_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> towardOne_, towardZero_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    EyeFill fill_[2];
    struct Seen { ID3D11DepthStencilView* view=nullptr; bool scene=false; unsigned w=0, h=0; };
    Seen seen_[8]{};
    unsigned seenNext_=0, seenAtlas_[2]{};
    ID3D11DeviceContext* owner_=nullptr;
    std::atomic<std::uint64_t> fills_{0}, skippedValue_{0}, skippedShape_{0};
};

}
