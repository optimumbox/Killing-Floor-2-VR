#pragma once
// Eye-tracked variable rate shading through NVIDIA's D3D11 VRS (NVAPI).
//
// The game thread publishes each single-pass pair's eye rects, fields, gaze
// and the HUD panels' rects (Publish). On the render thread, every
// OMSetRenderTargets of the game's immediate context is classed: colour
// targets of at least the pair's size in a colour format, with the scene's
// depth or none (base pass, lighting, translucency, HBAO+'s full-size passes,
// reflections, full-size post-processing) get the gaze pattern; anything
// else (shadow maps, downsampled passes, velocity, linear depth, the
// swapchain's back buffer where Canvas draws, the mod's own blits on its
// private context) takes it off. DLSS/DLAA is a compute pass: VRS has no
// effect on it. Fail soft: no nvapi64.dll, no VRS on the
// card, or a refused call logs the reason once and every pixel is shaded as
// before.
#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "Foveation.h"

namespace kf2vr::adapter {

class GazeVrs {
public:
    enum class Centre { Gaze, Fixed };
    // Startup, before any frame. False with the reason when the text is bad.
    bool Configure(bool enabled, Centre centre, const foveation::Rings& rings, std::string& why);
    bool Enabled() const noexcept { return enabled_; }

    // Game thread: the pair just submitted. gazeValid false: straight ahead.
    static constexpr unsigned kMaxFine=10;
    void Publish(const foveation::Eye (&eyes)[2], bool gazeValid, unsigned atlasWidth, unsigned atlasHeight,
                 const foveation::PixelRect* fine=nullptr, unsigned fineCount=0);
    // Game thread: the lens's hidden area (the eye mask's rectangles, pixels),
    // shaded at 4x4 whatever the rings say; generation moves when they change.
    void SetHidden(std::vector<foveation::PixelRect> rects, std::uint64_t generation);
    // Any thread: the swapchain's back buffer (Canvas and the stock HUD draw
    // there), always shaded fully.
    void SetBackBuffer(ID3D11Resource* buffer) noexcept { backBuffer_.store(buffer,std::memory_order_release); }

    // Render thread, the game's immediate context: after its own
    // OMSetRenderTargets has been forwarded.
    void Targets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets,
                 ID3D11DepthStencilView* depth);
    // Render thread: take the pattern off (before presenting and the mod's own passes).
    void Off(ID3D11DeviceContext* context);
    // One line for the log, every few seconds.
    std::string Summary();

private:
    struct Snapshot {
        foveation::Eye eyes[2]{};
        bool gazeValid=false;
        unsigned atlasWidth=0, atlasHeight=0;
        foveation::PixelRect fine[kMaxFine]{};
        unsigned fineCount=0;
        std::uint64_t hiddenGeneration=0;
        std::uint64_t serial=0;
    };
    bool Start(ID3D11DeviceContext* context);
    bool Fail(const std::string& why);
    bool MakeTexture(unsigned tilesW, unsigned tilesH);
    bool ApplyRates(ID3D11DeviceContext* context, bool on);
    bool Classify(UINT count, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth,
                   unsigned& width, unsigned& height);
    void Rebuild(ID3D11DeviceContext* context, const Snapshot& snapshot, unsigned tilesW, unsigned tilesH);

    bool enabled_=false;
    Centre centre_=Centre::Gaze;
    foveation::Rings rings_=foveation::DefaultRings();

    // Game thread -> render thread.
    SRWLOCK lock_=SRWLOCK_INIT;
    Snapshot published_{};
    std::vector<foveation::PixelRect> hidden_;

    // Render thread only.
    bool started_=false, failed_=false, on_=false, ratesSet_=false;
    std::string why_="off";
    void* setView_=nullptr; void* setRates_=nullptr; void* createView_=nullptr;
    int ratesLayout_=0; // 16 or 24: the descriptor size the driver took.
    ID3D11Device* device_=nullptr;
    ID3D11Texture2D* texture_=nullptr;
    IUnknown* view_=nullptr;
    unsigned tilesW_=0, tilesH_=0;
    std::uint64_t builtSerial_=~0ull;
    foveation::EyeGaze builtGaze_[2]{};
    bool builtValid_=false, dirty_=true;
    unsigned builtAtlas_[2]{};
    std::uint64_t builtHidden_=0;
    std::vector<foveation::PixelRect> hiddenCopy_;
    int builtFine_[kMaxFine][4]{}; unsigned builtFineCount_=0;
    std::atomic<ID3D11Resource*> backBuffer_{nullptr};
    ID3D11Resource* seenBackBuffer_=nullptr;
    std::vector<std::uint8_t> pattern_;
    struct Seen { ID3D11DepthStencilView* depth=nullptr; ID3D11RenderTargetView* targets[8]{}; bool scene=false; unsigned w=0, h=0; };
    Seen seen_[32]{};
    unsigned seenNext_=0;
    float share_=1.f;

    // Counters (render thread writes, Summary reads).
    std::atomic<std::uint64_t> binds_{0}, offs_{0}, rebuilds_{0}, callFailures_{0}, gazeFrames_{0}, fixedFrames_{0};
};

}
