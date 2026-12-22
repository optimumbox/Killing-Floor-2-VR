#pragma once
// Quad views: each eye is drawn twice, as an outer view of its whole field at
// low density and an inner view of a window around the gaze at full density.
// Both pairs use the ordinary single-pass two-view path at the same size
// (sizePercent of each axis of the eye's output), one submission each, so
// every two-view fix applies to both. This class keeps the four finished
// images and blends each eye's two into its output-size image.
#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include "Foveation.h"

namespace kf2vr::adapter {

// Where one eye's inner view lies in its output image (output pixels).
struct QuadWindow { int x=0, y=0; unsigned width=0, height=0; };

class QuadViews {
public:
    enum Layer : unsigned { Outer=0, Inner=1 };
    // Render thread. The texture holding one finished view, made at this size
    // (shader-readable, UAV): the caller copies or upscales into it.
    ID3D11Texture2D* Target(ID3D11Device* device, Layer layer, unsigned eye, unsigned width, unsigned height,
                            DXGI_FORMAT unorm, std::string& error);
    void MarkReady(Layer layer, unsigned eye) noexcept { if (eye<2) views_[layer][eye].ready=true; }
    // Blends the eye's ready views into its output image and uses them up.
    // Without an inner view the outer one fills the eye. Null: nothing usable.
    // The game's pipeline state comes back exactly.
    ID3D11Texture2D* Compose(ID3D11Device* device, ID3D11DeviceContext* context, unsigned eye, const QuadWindow& window,
                             unsigned outputWidth, unsigned outputHeight, float featherShare, std::string& error);
    void Shutdown() noexcept;

private:
    struct View {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        bool ready=false;
    };
    struct Output {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };
    bool Start(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error);
    View views_[2][2];
    Output output_[2];
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> state_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_;
};

}
