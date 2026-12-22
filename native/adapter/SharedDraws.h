#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <d3d11.h>

namespace kf2vr::adapter {

// One draw for several views (quad views' depth prepass). NVIDIA's Multi-View
// Rendering runs the vertex shader once and rasterises up to four views, each
// to its own viewport, from extra positions in the shader's output. KF2's
// compiled shaders have one, so PatchViewShader repeats the instructions that
// lead from the view-projection matrix to SV_Position for each other view.

// Vertex constants slot 1 holds the view: registers 0-3 the translated
// view-projection. The patched shader reads the other views' from slot 13
// (registers 0-11), and the viewport masks from registers 12 and 13.
inline constexpr unsigned kViewSlot=1, kOtherViewsSlot=13, kOtherViewsRegisters=14;

// A vs_5_0 container with three more positions, or empty with the reason.
// Each added position is computed by the same instructions as the original.
// othersDiffer: another output also depends on the view, and is view 0's.
std::vector<std::byte> PatchViewShader(const void* bytecode,std::size_t size,std::string& error,bool* othersDiffer=nullptr);
// A pixel shader that never reads the engine's view constants (slot 2).
bool PixelShaderIgnoresView(const void* bytecode,std::size_t size);

class SharedDraws {
public:
    struct View {
        D3D11_VIEWPORT viewport{};
        // The engine's per-view constants: VS slot 1, PS slot 2, HS 4, DS 5.
        std::array<std::byte,160> vertex{};
        std::array<std::byte,320> pixel{};
        std::array<std::byte,80> hull{}, domain{};
    };
    struct Counters { std::uint64_t merged=0, repeated=0, patched=0, rejected=0, unknown=0; };

    SharedDraws();
    ~SharedDraws();
    // useNvidia=false (or another GPU): every draw is repeated per view.
    bool Initialise(ID3D11Device* device,ID3D11DeviceContext* context,bool useNvidia=true);
    bool Nvidia() const noexcept;
    // Whether this device's card and driver have Multi-View Rendering.
    static bool Supported(ID3D11Device* device);
    // Whether any graphics card in this PC does, before the game's device
    // exists. The game may still use another card: check Nvidia() then.
    static bool SupportedByAnyCard();
    // At creation, any thread: keeps the bytecode on the shader object.
    static void Remember(ID3D11VertexShader* shader,const void* bytecode,std::size_t size) noexcept;
    static void Remember(ID3D11PixelShader* shader,const void* bytecode,std::size_t size) noexcept;
    // This frame's four views; false when they cannot share draws (their
    // object transforms start from different origins, or a buffer failed).
    bool SetViews(const std::array<View,4>& views);
    // Between Begin and End, Draw covers the views in mask; bit 0 must be set:
    // the engine's own state is view 0's.
    bool Begin(unsigned mask);
    void End();
    bool Active() const noexcept { return mask_!=0; }
    template<class Issue> void Draw(Issue&& issue) {
        if (PrepareMerged()) { issue(); FinishMerged(); return; }
        SaveRepeated();
        for (unsigned view=0;view<4;++view) if (mask_&(1u<<view)) { PrepareRepeated(view); issue(); }
        FinishRepeated();
    }
    const Counters& Counts() const noexcept { return counters_; }
    const std::string& LastRejection() const noexcept { return rejection_; }
private:
    bool PrepareMerged();
    void FinishMerged();
    void SaveRepeated();
    void PrepareRepeated(unsigned view);
    void FinishRepeated();
    void SetMode(bool on);
    struct Impl; std::unique_ptr<Impl> impl_;
    unsigned mask_=0;
    Counters counters_{};
    std::string rejection_;
};

} // namespace kf2vr::adapter
