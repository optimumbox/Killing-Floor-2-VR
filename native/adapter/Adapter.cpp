#include "ReplayInput.h"
#include <bit>
#include <fstream>
#include "MotionClip.h"
#include "MotionRuntime.h"
#include "localtest/Bridge.h"
#include "IndependentLocomotion.h"
#include "FocusTiming.h"
#include "VRSessionInput.h"
#include "RingsideBell.h"
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <bcrypt.h>
#include <wrl/client.h>
#include <intrin.h>
#include <share.h>
#include <MinHook.h>
#include <atomic>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <cwctype>
#include <vector>
#include <cmath>
#include <algorithm>
#include "kf2vr/adapter/VerifiedLayout.h"
#include "kf2vr/adapter/LocalWorldGate.h"
#include "kf2vr/xr/OpenXrD3D11Backend.h"
#include "AtlasBlit.h"
#include "LoadingPlate.h"
#include "StereoViews.h"
#include "Dlss.h"
#include "EyeCapture.h"
#include "StereoReflections.h"
#include "XrGamepad.h"
#include "HeadAim.h"
#include "WeaponHaptics.h"
#include "HandWrist.h"
#include "PresentHandoff.h"
#include "GameScript.h"
#include "EpicSession.h"
#include "include/kf2vr/adapter/GameBuild.h"
#include "ScriptField.h"
#include "ScriptWriteBatch.h"
#include "FrameTiming.h"
#include "FrameDrilldown.h"
#include "RenderPassReadback.h"
#include "EyeResolution.h"
#include "GpuFrameTiming.h"
#include "../portal/PortalCapture.h"
#include "../portal/PortalHitscan.h"
#include "WeaponIsolation.h"
#include "WeaponContext.h"
#include "WeaponHandling.h"
#include "PerkContext.h"
#include "DamagePopupScore.h"
#include "PromoEventLog.h"
#include "PromoSyncMarker.h"
#include "ReloadMeshPop.h"
#include "WeaponRuntimeDispatch.h"
#include "VmCallbackFilter.h"
#include "VmEntryIdentity.h"
#include "VmSampleTiming.h"
#include "RPGBackBlast.h"
#include "GazeVrs.h"
#include "EyeMask.h"
#include "QuadViews.h"
#include "SharedDraws.h"
#include "ProjectileToss.h"
#include "MenuPointerInput.h"
#include "MenuNativeLayout.h"
#include "MenuCursor.h"
#include "MenuRenderLayers.h"
#include "SpatialHud.h"
#include "SpatialHudStockDraw.h"
#include "ForegroundDepth.h"
#include "HudTextAlpha.h"
#include "RenderCommand.h"
#include "kf2vr/Basis.h"
#include "../diagnostics/D3D11Capture.h"
#include "../diagnostics/RenderDocCapture.h"

using Microsoft::WRL::ComPtr;
namespace {
// Passive mode only records evidence. Explicit local stereo mode temporarily
// replaces the validated scene-family view list and publishes a virtual pad.
// Function ABIs and RVAs come from docs/re/01-render-integration-map.md and
// are enabled only after independently hashing a supported executable.
FILE* logFile=nullptr;
SRWLOCK logLock=SRWLOCK_INIT;
uintptr_t gameBase=0;
std::atomic<unsigned long long> presents{},views{},families{};
std::atomic<unsigned long long> padPolls{},padActivePolls{};
std::atomic<DWORD> worldDrawThread{0};
std::atomic<HWND> replayProbeWindow{nullptr};
unsigned eyeRenderPercent=100; // Updated only on the XR owner thread before Canvas construction.
bool reuseVmIdentity=true; // Matched A/B build: disable only redundant-read removal.
bool fastVmIdentity=false; // Opt-in experiment; live VM entry arguments only.
bool batchHandWrites=false; // Opt-in experiment; one validated update per SupplyHands.
// Both eyes of an accepted render pair share one pose lease, so hands, weapon
// and spatial HUD are placed once, before the left eye. The switch restores the
// original repeat before the right eye for A/B comparison.
bool perEyePresentation=false;
FILE* benchmarkFile=nullptr;
bool renderPassReadbackVerified=false;
kf2vr::adapter::timing::FrameDrilldown frameDrilldown;
namespace pinned=kf2vr::adapter::pinned;
namespace xr=kf2vr::xr;
namespace adapter=kf2vr::adapter;
namespace menuNative=kf2vr::adapter::menu_native;
adapter::RenderCommandQueue renderQueue;
// DLSS Super Resolution (KF2VR_DLSS). Configured once at startup; the game
// thread sizes and jitters each eye pass, eye snapshot commands evaluate it.
adapter::DlssUpscaler dlss;
std::uint32_t dlssPhase=0;            // Game thread: one jitter phase per stereo pair.
adapter::DlssJitter dlssJitter{};     // Game thread: this pair's sample offset.
std::uint64_t dlssSkips=0,dlssFailures=0,dlssFrames=0;
// -kf2vr-single-pass (Steam build only): both eyes in one scene family, side
// by side in a double-width target, so the game thread draws the viewport and
// the renderer builds visibility/shadows once per frame instead of per eye.
// KF2's world lighting only takes its special path for exactly one view
// (KFGame.exe 0x9116b3, tools/re/audit_multiview_lighting.py); the lighting
// hook below runs it once per eye with the renderer's view array narrowed.
bool singlePass=false;
std::uint64_t singlePassLightingSplits=0,singlePassPairs=0;
// Game thread: the keep-world-depth choice of this pair's presentation, so the
// right eye's renderer re-arms foreground depth exactly as the left eye did.
bool keepWorldDepthRequested=false;
// Single-pass diagnostics: -kf2vr-sp-split submits each eye separately (fixes
// translucency/flicker but costs the render-thread savings);
// -kf2vr-sp-stock-lighting leaves KF2's two-view lighting fallback in place;
// -kf2vr-eye-capture saves a few raw/output eye images beside native.log.
// -kf2vr-sp-separate-state gives the right eye its own view state (left eye then
// lost objects); -kf2vr-sp-right-occlusion keeps occlusion culling on the right
// eye, which shares the left eye's occlusion history (right eye flickered).
bool singlePassSplit=false,singlePassStockLighting=false,eyeCaptureEnabled=false;
// -kf2vr-sp-left-occlusion keeps occlusion culling on the left eye.
bool singlePassSeparateState=false,singlePassRightOcclusion=false,singlePassLeftOcclusion=false;
// Left-eye occlusion culling (default; -kf2vr-sp-no-occlusion turns it off):
// the right eye runs visibility without a view state and then takes a state of
// its own (rightEyeLateState) for late passes, so the player's state holds the
// left eye's queries only.
bool singlePassOcclusion=false;
std::atomic<void*> rightEyeLateState{nullptr};
// The D3D11 RHI's view constants (0xcd61d0 -> 0xcd6270) fill a 0xa0-byte shadow
// ([[rhi+0x4f4]+8]+0x5c) for VS constant buffer 1, but in single-pass the left
// eye's occlusion queries drew with the right eye's constants still in the GPU
// buffer, testing every box from the right eye's projection. The left eye's
// constants are kept here and written before its first query draw.
std::atomic<bool> leftOcclusionTests{false};
std::array<std::byte,0xa0> leftQueryConstants{};
bool leftQueryConstantsPending=false;
// The view whose queries run now, for the constants above.
const void* occlusionTestView=nullptr;
// The right eye runs occlusion queries too, in its own state
// (rightEyeLateState). -kf2vr-sp-no-right-culling leaves it frustum culled.
bool rightCulling=false;
std::uint64_t queryConstantWrites=0;
// Render thread: the game's D3D11 context, from OMSetRenderTargets (single-pass only).
ID3D11DeviceContext* gameContext=nullptr;
std::wstring eyeCaptureDirectory;
unsigned eyeCaptures=0;
ULONGLONG nextEyeCapture=0;
// KF2VR_VRS=gaze|fixed (single-pass only): NVIDIA variable rate shading in
// rings around the eye's gaze (or straight ahead); KF2VR_VRS_RINGS overrides
// the rings ("14:1x1,26:2x2,2x4").
adapter::GazeVrs gazeVrs;
std::uint64_t gazeVrsPairs=0;
// KF2VR_EYE_MASK=1 (single-pass only): the lens's hidden area filled into the
// scene depth after each clear (KF2VR_EYE_MASK_CORNERS: the made-up lens's
// radius, percent of the eye's farthest side, when the runtime gives no mesh).
adapter::EyeMask eyeMask;
std::vector<float> eyeMaskMeshes[2];
unsigned eyeMaskQueries=0;
ULONGLONG nextEyeMaskQuery=0;
// Where the eyes look, through blinks: held 180 ms, then back to straight
// ahead over 250 ms (the owner's BO3 policy). The raw point drives VRS; the
// smoothed one (50 ms) places the foveated DLSS crop.
adapter::foveation::Policy gazePolicy;
adapter::foveation::PolicyConfig gazePolicyConfig;
float dlssGazePixel[2][2]{};
bool dlssGazeValid=false;
// KF2VR_QUAD_VIEWS=1 (single-pass only): four views in one submission. The two
// eyes' whole fields at low density, and for each eye a window around the gaze,
// KF2VR_QUAD_VIEWS_SIZE percent of each axis, at full density. All four have
// one size, in a 2x2 grid. A failure returns to ordinary rendering for the
// session.
struct QuadFrame {
    bool active=false;           // This frame draws the four views.
    adapter::QuadWindow window[2]{};
    unsigned outputWidth=0, outputHeight=0;
};
bool quadRequested=false, quadEnabled=false;
unsigned quadPercent=50;
float quadFeather=.2f;
std::atomic<bool> quadFailed{false};
QuadFrame quadFrame;                              // Game thread.
adapter::foveation::CropState quadPlace[2];       // Game thread.
// Quad views' static depth prepass: one draw for the views that all see a mesh.
// -kf2vr-no-shared-draws leaves every view to draw its own.
adapter::SharedDraws sharedDraws;                 // Render thread.
std::atomic<bool> sharedDrawsEnabled{false};
// The inner views' own states for late passes, as rightEyeLateState.
std::atomic<void*> innerLateStates[2]{};
adapter::QuadViews quadViews;                     // Render thread.
std::atomic<std::uint64_t> quadFrames{0}, quadComposed{0}, quadHidden{0};
bool QuadActive() { return quadEnabled && !quadFailed.load(std::memory_order_acquire); }
void QuadFail(const std::string& why);
// One eye's size in the headset image, and the size of each quad view of it.
unsigned EyeOutputWidth(); unsigned EyeOutputHeight();
unsigned ViewOutput(unsigned eyeOutput) {
    return QuadActive() ? adapter::foveation::CropSize(eyeOutput,static_cast<float>(quadPercent)/100.f,16) : eyeOutput;
}
void SplitBeforeEye(unsigned eye);
void SplitAfterEye(unsigned eye);
// KF2VR_HIDE_BILE_LENS=1: skip the Bloat bile camera-lens particles, a
// full-view translucent emitter whose overdraw is very costly per VR eye.
bool hideBileLens=false;
std::uint64_t bileLensSkipped=0;
// KF2VR_HIDE_BLOOD_LENS=1: likewise skip the hit blood-splatter lens particles.
// The red damage tint is a separate post-process effect and stays.
bool hideBloodLens=false;
std::uint64_t bloodLensSkipped=0;
// Everything Present needs from the game side for one frame. The game thread
// fills it after the frame's last draw and hands it over through renderQueue,
// so it reaches the render side in draw order and Present never reads script.
struct FramePacket {
    xr::FrameState frame;
    bool atlasReady=false,menuFrame=false,menuBackdrop=true;
    bool needsEyes=false; // Both eye snapshots must have been copied.
    adapter::SpatialMenuPanel menuPanel;
    adapter::SpatialMenuPointer menuPointer;
    adapter::ComfortEffects effects;
    int benchmarkPhase=0;
    kf2vr::Vec3 pawnLocation{};
    std::array<kf2vr::adapter::RenderPassReadback,2> renderPasses{};
};
// Touched only by render commands and Present.
struct RenderSide {
    FramePacket packet;
    bool xrPending=false; // An XR frame is begun and not yet ended.
    std::uint64_t begunSample=0;
    std::array<bool,2> eyeCopied{};
    bool fault=false; // A command for the next packet failed.
    ComPtr<ID3D11Texture2D> sceneDepth; // DLSS: the HDR scene's depth target, as last bound.
    std::array<ComPtr<ID3D11Texture2D>,2> eyeDepth; // Single-pass: each eye's depth, copied after its renderer.
    std::array<ComPtr<ID3D11Texture2D>,2> dlssOutput; // DLSS: per-eye output-size images.
};
// The game thread owns the rest, except the fields marked atomic; -onethread
// makes both sides one thread. Deliberately no global destructor calls into
// OpenXR under loader lock. Stop is explicit in Present.
struct DemoRuntime {
    xr::OpenXrD3D11Backend backend;
    adapter::AtlasBlit blit;
    adapter::StereoViews stereo;
    adapter::SpatialMenu menu;
    adapter::XrGamepad gamepad;
    adapter::HeadAim headAim;
    adapter::HeadAim::RenderPairLease renderPairLease;
    kf2vr::Vec3 renderWorldViewOffset{}; // Captured by the left eye; leased to its right eye.
    bool pairPresented=false; // The left eye placed hands/weapon/HUD for the current pair.
    adapter::GameScript script;
    xr::FrameState frame;
    RenderSide render;
    adapter::timing::GpuFrameTiming gpuTiming;
    std::atomic<bool> gpuTimingReady{false};
    std::uint64_t gpuTimingSample=0;
    unsigned gpuTimingWidth=0,gpuTimingHeight=0;
    double benchmarkLastPresent=0;
    std::uint64_t benchmarkLastSubmitted=0;
    int benchmarkLastPhase=0;
    bool benchmarkInvalid=false;
    bool benchmarkViewFrozen=false;
    xr::FrameState benchmarkView; // Level head at its first tracked position; eyes/hands relative to it.
    ULONGLONG sampleTick=0;
    // These are the only runtime ownership fields touched by other threads.
    std::atomic<DWORD> ownerThread{0};
    std::atomic<IDXGISwapChain*> ownerSwapchain{nullptr};
    std::atomic<bool> failureRequested{false};
    // Render-side events whose gameplay cleanup must run on the game thread.
    std::atomic<bool> gameStopRequested{false};
    std::atomic<std::uint64_t> resizeNotices{0};
    std::uint64_t resizeNoticesSeen=0;
    adapter::PresentHandoff presentHandoff;
    // Swapchain identity is borrowed and used only for pointer comparison.
    // pending: the game holds a begun XR frame for its current draw, until the
    // frame packet hands it to Present. RenderSide::xrPending is the XR state.
    bool attempted=false,pending=false,atlasReady=false;
    std::atomic<bool> ready{false},failed{false};
    // Static head-locked LOADING quad (LoadingPlate.h): submitted wherever the
    // game has no world to show, including from the loading movie's thread.
    std::atomic<bool> loadingPlate{false};
    std::uint64_t loadingPlateLogged=0;
    std::atomic<unsigned> width{0},height{0}; // Desktop backbuffer.
    std::atomic<std::uint64_t> resizeGeneration{0};
    std::uint64_t atlasDrops=0;
    bool captureAttempted=false;
    std::array<kf2vr::adapter::RenderPassReadback,2> renderPasses{};
    std::array<bool,11> nativeKeys{};
    void* nativeInputClient=nullptr;
    std::uint64_t nativeInputTicks=0;
    std::uint64_t weaponObservations=0;
    void* controlledPawn=nullptr;
    void* heldWeapon=nullptr;
    void* handsBridge=nullptr;
    void* session=nullptr; // Borrowed from the persistent, script-owned viewport.
    std::atomic<bool> sessionRegistered{false};
    std::atomic<bool> travelling{false};
    adapter::SessionMenuInput sessionMenuInput;
    adapter::SnapTurnInput snapTurn;
    float turnAxis=0;
    std::uint64_t sessionInputSample=0;
    void* controlledController=nullptr;
    bool handsValid=false;
    // The script's current lean allowance, read with the hands and reused by
    // the render pass so both eyes and hands share one bound.
    float leanMetres=adapter::kDefaultLeanMetres;
    unsigned aimScope=0;
    adapter::WeaponAimStack itemAim;
    adapter::WeaponHandlingStack weaponHandling;
    unsigned viewRotationScope=0;
    pinned::NativeRotator intendedViewDelta{};
    std::uint64_t handCapture=0,aimObservations=0;
    std::uint64_t walkBobSuppressions=0,forcedLookSuppressions=0;
    std::uint64_t recoilViewSuppressions=0,cameraEffectSuppressions=0;
    std::uint64_t roomMovementTicks=0;
    void* replayPawn=nullptr;
    kf2vr::Quat replayBody;
    int eyePass=-1;
    bool menuVisible=false,menuFrame=false,menuBackdrop=true;
    bool menuInputBlocked=false;
    adapter::MenuPointerInput menuInput;
    adapter::SpatialHud hud;
    void* menuTarget=nullptr;
    void* menuCursorViewport=nullptr;
    menuNative::Point menuCursor;
    bool menuCursorActive=false;
    std::uint64_t menuCursorReads=0;
    std::uint64_t menuInputRefusals=0;
    std::uint64_t menuFrames=0;
    ComPtr<ID3D11Texture2D> eyeAtlas;
    ComPtr<ID3D11ShaderResourceView> eyeAtlasView;
};
DemoRuntime* demo=nullptr;
unsigned EyeOutputWidth() { return adapter::ScaledEyeExtent(demo->backend.RecommendedWidth(),eyeRenderPercent); }
unsigned EyeOutputHeight() { return adapter::ScaledEyeExtent(demo->backend.RecommendedHeight(),eyeRenderPercent); }
void UpdateSession(void* session);
void* MenuOwner() { return demo ? (demo->session ? demo->session : demo->handsBridge) : nullptr; }
// Gameplay hooks act once XR is claimed, on the world's game thread. Present and
// render commands run on the owner (render) thread; -onethread makes them one.
bool GameOwnsXr() {
    return demo && demo->ownerThread.load(std::memory_order_acquire) &&
        GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire);
}
bool stereoRequested=false;
// -kf2vr-threaded-render without -onethread: UE3's render thread draws frame N
// while the game thread ticks N+1. Stereo only; replay and portals stay serial.
bool threadedRender=false;
bool networkRequested=false;
bool handReplayRequested=false;
bool inputReplayRequested=false;
adapter::ReplayInput replayInput;
static adapter::motion::Runtime motionRuntime;
using ProcessExit=void(WINAPI*)(UINT);
ProcessExit originalProcessExit=nullptr;
static kf2vr::localtest::Bridge localTestControl;
bool portalRequested=false;
bool singleViewDiagnostic=false;
wchar_t stopRequestPath[32768]{};
wchar_t captureRootPath[32768]{};
wchar_t playablePath[32768]{};
PresentationCapture presentationCapture;
// Owned by the thread that executes render commands. Game-side code changes
// them only through renderQueue, so each change lands between the same draws.
adapter::ForegroundDepth foregroundDepth;
std::vector<adapter::ForegroundDepth> foregroundDepthStack;
adapter::HudTextAlpha hudTextAlpha;
bool OnRenderCommandThread() { return GetCurrentThreadId()==renderQueue.ExecutingThread(); }
// HUD alpha repair runs wherever UE3 executes render commands: under threaded
// rendering that is the thread that drains the ring, even before (or between)
// this adapter's own commands updating the executing thread.
bool OnHudRenderThread() {
    const DWORD current=GetCurrentThreadId();
    return current==renderQueue.ExecutingThread() || (renderQueue.Threaded() && current==renderQueue.DrainingThread());
}
std::uint64_t hudAlphaFallbacks=0,hudClearsOffThread=0,hudTraceClears=0,hudTraceBinds=0,hudLoggedClaims=0;
// One-time trace of how HUD-size targets are cleared and bound (threaded only).
bool HudSizeTarget(ID3D11RenderTargetView* view,D3D11_TEXTURE2D_DESC& d) {
    if(!view) return false;
    ComPtr<ID3D11Resource> resource;view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;if(FAILED(resource.As(&texture))) return false;
    texture->GetDesc(&d);
    if(d.Width==768 && d.Height==768) return true;
    for(unsigned i=0;i<adapter::HudTextAlpha::PanelCount;++i)
        if(d.Width==adapter::HudTextAlpha::PanelWidth[i] && d.Height==adapter::HudTextAlpha::PanelHeight[i]) return true;
    return false;
}
using ClearColor=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,ID3D11RenderTargetView*,const FLOAT*);
using SetTargets=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,ID3D11RenderTargetView* const*,ID3D11DepthStencilView*);
using DrawIndexed=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,UINT,INT);
ClearColor originalClearColor=nullptr;
SetTargets originalSetTargets=nullptr;
DrawIndexed originalDrawIndexed=nullptr;
std::uint64_t hudAlphaTargets=0;
std::uint64_t hudAlphaDraws=0;
// Bounded selector diagnostics: opaque notches can survive when every
// translucent tile loses coverage. Record the actual D3D path, not asset files.
bool selectorDiagnostics=false;
unsigned selectorRegistrations=0,selectorClears=0,selectorDraws=0;
using Draw=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,UINT);
Draw originalDraw=nullptr;
void Log(const char* format,...);
kf2vr::adapter::promo::Log promoLog;
kf2vr::adapter::promo::SyncMarker promoMarker;
void TraceSelectorTarget(ID3D11DeviceContext* context,ID3D11RenderTargetView* view,
    const char* phase,bool corrected,const FLOAT* clear=nullptr) {
    if(!view) return;
    ComPtr<ID3D11Resource> resource;view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;if(FAILED(resource.As(&texture))) return;
    D3D11_TEXTURE2D_DESC target{};texture->GetDesc(&target);
    if(target.Width!=768 || target.Height!=768) return;
    auto& count=clear ? selectorClears : selectorDraws;
    if(count>=64) return;
    ++count;
    if(clear) {
        Log("KF2VR_SELECTOR_GPU phase=%s sample=%u resource=%p format=%u rgba=%.3f,%.3f,%.3f,%.3f",
            phase,count,resource.Get(),target.Format,clear[0],clear[1],clear[2],clear[3]);return;
    }
    ComPtr<ID3D11BlendState> blend;FLOAT factors[4]{};UINT mask=0;
    context->OMGetBlendState(&blend,factors,&mask);
    D3D11_BLEND_DESC desc{};if(blend) blend->GetDesc(&desc);
    const auto& rt=desc.RenderTarget[0];
    ComPtr<ID3D11ShaderResourceView> srv;context->PSGetShaderResources(0,1,&srv);
    ComPtr<ID3D11Resource> source;ComPtr<ID3D11Texture2D> sourceTexture;
    D3D11_TEXTURE2D_DESC src{};
    if(srv) { srv->GetResource(&source);if(SUCCEEDED(source.As(&sourceTexture))) sourceTexture->GetDesc(&src); }
    Log("KF2VR_SELECTOR_GPU phase=%s sample=%u resource=%p format=%u corrected=%d blend=%d write=%u rgb=%u,%u,%u alpha=%u,%u,%u source=%p size=%ux%u mips=%u",
        phase,count,resource.Get(),target.Format,corrected,rt.BlendEnable,rt.RenderTargetWriteMask,
        rt.SrcBlend,rt.DestBlend,rt.BlendOp,rt.SrcBlendAlpha,rt.DestBlendAlpha,rt.BlendOpAlpha,
        source.Get(),src.Width,src.Height,src.MipLevels);
}
void QuadFail(const std::string& why) {
    if (!quadFailed.exchange(true,std::memory_order_acq_rel)) Log("QuadViews failed: %s; ordinary rendering from here",why.c_str());
}
using ClearDepth=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,ID3D11DepthStencilView*,UINT,FLOAT,UINT8);
ClearDepth originalClearDepth=nullptr;
std::uint64_t preservedForegroundDepth=0;
thread_local void* lastLocalFamily=nullptr;
thread_local void* lastLocalPlayer=nullptr;
thread_local void* lastLocalViewport=nullptr;
using CalcView=void*(*)(void*,void*,void*,void*,void*,void*);
using SubmitScene=void(*)(void*,void*);
using Present=HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*,UINT,UINT);
using Resize=HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*,UINT,UINT,UINT,DXGI_FORMAT,UINT);
CalcView originalCalc=nullptr;
SubmitScene originalSubmit=nullptr;
// Engine portal captures of VRPortal actors; idle unless one renders.
kf2vr::portal::PortalCapture portalCapture;
kf2vr::portal::PortalHitscan portalHitscan;
Present originalPresent=nullptr;
Resize originalResize=nullptr;
using ViewportDraw=void(*)(void*,void*,void*);
ViewportDraw originalViewportDraw=nullptr;
menuNative::GetMousePositionFn originalGetMousePosition=nullptr;
pinned::PlayerControllerTickFn originalControllerTick=nullptr;
using ProcessInternal=void(*)(void*,void*,void*);
ProcessInternal originalProcessInternal=nullptr;
using TraceStart=void(*)(void*,void*,void*);
TraceStart originalTraceStart=nullptr;
TraceStart originalPhysicalStart=nullptr;
adapter::WeaponViewRotationFn originalWeaponViewRotation=nullptr;
using GetPad=DWORD(WINAPI*)(DWORD,XINPUT_STATE*);
using GetPadCaps=DWORD(WINAPI*)(DWORD,DWORD,XINPUT_CAPABILITIES*);
GetPad originalGetPad=nullptr;
GetPadCaps originalGetPadCaps=nullptr;
std::atomic<bool> virtualPadEnabled=false;
void Log(const char* format,...) {
    if (!logFile) return;
    AcquireSRWLockExclusive(&logLock);
    std::fprintf(logFile,"tick_ms=%llu thread=%lu ",GetTickCount64(),GetCurrentThreadId());
    va_list args; va_start(args,format); std::vfprintf(logFile,format,args); va_end(args);
    std::fputc('\n',logFile); std::fflush(logFile);
    ReleaseSRWLockExclusive(&logLock);
}
void WINAPI HookProcessExit(UINT code) {
    // Drain before ExitProcess starts DLL teardown, on the producer thread.
    // This callback never runs from this adapter's DllMain.
    const auto gameThread=worldDrawThread.load(std::memory_order_acquire);
    if (!gameThread || GetCurrentThreadId()==gameThread) motionRuntime.Shutdown();
    else Log("MotionSession orderly_flush=0 reason=non_game_thread_exit");
    originalProcessExit(code);
}
bool HashFile(const wchar_t* path,std::string& result) {
    HANDLE file=CreateFileW(path,GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE algorithm=nullptr;
    BCRYPT_HASH_HANDLE hash=nullptr;
    bool success=false;
    if (BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0 &&
        BCryptCreateHash(algorithm,&hash,nullptr,0,nullptr,0,0)>=0) {
        std::array<unsigned char,65536> data{}; DWORD count=0;
        bool ok=true;
        for (;;) {
            if (!ReadFile(file,data.data(),static_cast<DWORD>(data.size()),&count,nullptr)) { ok=false; break; }
            if (!count) break;
            if (BCryptHashData(hash,data.data(),count,0)<0) { ok=false; break; }
        }
        std::array<unsigned char,32> digest{};
        if (ok && BCryptFinishHash(hash,digest.data(),static_cast<ULONG>(digest.size()),0)>=0) {
            char hex[65]{};
            for (unsigned i=0;i<32;++i) std::snprintf(hex+i*2,3,"%02x",digest[i]);
            result=hex; success=true;
        }
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm,0);
    CloseHandle(file); return success;
}
// Periodic status lines (every 300th event) and the always-on frame pacing
// summary are diagnostics: they only run with -kf2vr-frame-timings (the
// launcher's Record performance data) or -kf2vr-verbose-log. Normal play logs
// the first few events of each kind.
bool verboseLog=false;
bool Interesting(unsigned long long count) { return count<6 || (verboseLog && count%300==0); }
bool Readable(const void* pointer,size_t bytes) {
    const uintptr_t start=reinterpret_cast<uintptr_t>(pointer);
    if (!start || start+bytes<start) return false;
    uintptr_t cursor=start;
    while (cursor<start+bytes) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor),&region,sizeof(region)) || region.State!=MEM_COMMIT ||
            (region.Protect&(PAGE_NOACCESS|PAGE_GUARD))) return false;
        const uintptr_t end=reinterpret_cast<uintptr_t>(region.BaseAddress)+region.RegionSize;
        if (end<=cursor) return false;
        cursor=end;
    }
    return true;
}
void DescribeView(void* family,void* view) {
    if (!Readable(family,pinned::family::kStaticPrefixSize) || !Readable(view,pinned::view::kAllocationSize)) {
        Log("View snapshot refused unreadable memory"); return;
    }
    pinned::FamilySnapshot f{}; pinned::ViewSnapshot v{};
    pinned::ReadFamily({static_cast<const std::byte*>(family),pinned::family::kStaticPrefixSize},f);
    pinned::ReadView({static_cast<const std::byte*>(view),pinned::view::kAllocationSize},v);
    Log("ViewFields family_count=%d capacity=%d target=%p scene=%p view_family=%p state=%p rect=%.1f,%.1f,%.1f,%.1f view_translation=%.3f,%.3f,%.3f projection_diag=%.5f,%.5f,%.5f,%.5f",
        f.count,f.capacity,reinterpret_cast<void*>(f.renderTarget),reinterpret_cast<void*>(f.scene),reinterpret_cast<void*>(v.family),reinterpret_cast<void*>(v.state),v.x,v.y,v.width,v.height,
        v.viewMatrix.m[3][0],v.viewMatrix.m[3][1],v.viewMatrix.m[3][2],v.projectionMatrix.m[0][0],v.projectionMatrix.m[1][1],v.projectionMatrix.m[2][2],v.projectionMatrix.m[3][3]);
}
void* HookCalc(void* player,void* family,void* location,void* rotation,void* viewport,void* drawer) {
    adapter::timing::Scope timing(adapter::timing::ViewSetup);
    void* result=originalCalc(player,family,location,rotation,viewport,drawer);
    const auto count=++views;
    if (result && reinterpret_cast<uintptr_t>(_ReturnAddress())-gameBase==adapter::build::Rva(0x676cca)) {
        lastLocalFamily=family;
        lastLocalPlayer=player;
        lastLocalViewport=viewport;
        DWORD unclaimed=0;
        worldDrawThread.compare_exchange_strong(unclaimed,GetCurrentThreadId(),std::memory_order_release);
    }
    if (Interesting(count)) {
        Log("CalcSceneView count=%llu player=%p family=%p viewport=%p result=%p caller_rva=%llx",count,player,family,viewport,result,
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress())-gameBase));
        if (result) {
            if (demo && GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire)) {
                demo->script.Initialise(gameBase);
                auto* client=demo->script.Read<void*>(player,L"ViewportClient");
                Log("SessionViewport custom=%d session=%p",demo->script.IsClass(client,L"VRGameViewportClient"),
                    demo->script.Read<void*>(client,L"VRSession"));
            }
            DescribeView(family,result);
            pinned::LocalWorldSnapshot world{};
            const bool standalone=pinned::CheckStandaloneWorld(gameBase,reinterpret_cast<uintptr_t>(player),
                [](uintptr_t source,void* target,size_t bytes) {
                    if (!Readable(reinterpret_cast<void*>(source),bytes)) return false;
                    std::memcpy(target,reinterpret_cast<void*>(source),bytes); return true;
                },world,adapter::build::Rva(pinned::kWorldPointerRva));
            Log("LocalWorld standalone=%d status=%d mode=%u world=%p controller=%p netDriver=%p",standalone,
                static_cast<int>(world.status),world.netMode,reinterpret_cast<void*>(world.world),
                reinterpret_cast<void*>(world.controller),reinterpret_cast<void*>(world.netDriver));
        }
    }
    return result;
}
// Threaded UE3 can stop and recreate its render thread ("RenderingThread %i").
// Whichever thread drains the adapter's commands owns rendering; the previous
// one has exited, so nothing else holds render-side state.
void FollowRenderThread() {
    if (!threadedRender || !demo) return;
    DWORD owner=demo->ownerThread.load(std::memory_order_acquire);
    const DWORD current=GetCurrentThreadId();
    if (!owner || current==owner || current!=renderQueue.DrainingThread()) return;
    const DWORD previous=owner;
    if (demo->ownerThread.compare_exchange_strong(owner,current,std::memory_order_acq_rel))
        Log("Render thread changed owner=%lu previous=%lu",current,previous);
}
void RequestThreadFailure(const char* operation) {
    // Runtime objects belong to the published owner thread. Only the atomic
    // request and internally locked gamepad may be touched by another thread.
    if (!demo->failureRequested.exchange(true,std::memory_order_acq_rel))
        Log("Stereo failed: %s ran outside owner thread; stop requested",operation);
    demo->gamepad.Cancel();
}
bool LocalWorld(void* localPlayer,pinned::LocalWorldSnapshot& out) {
    const bool standalone=pinned::CheckStandaloneWorld(gameBase,reinterpret_cast<uintptr_t>(localPlayer),
        [](uintptr_t source,void* target,size_t bytes) {
            if (!Readable(reinterpret_cast<void*>(source),bytes)) return false;
            std::memcpy(target,reinterpret_cast<void*>(source),bytes); return true;
        },out,adapter::build::Rva(pinned::kWorldPointerRva));
    if (standalone) return true;
    // Explicit network launch plus the current owning controller's completed
    // package handshake. The memory walk still proves local-player/world identity.
    // Never apply an XR pose to another controller or a dedicated-server world.
    if (!networkRequested || !demo || out.status!=pinned::LocalWorldStatus::NetworkMode ||
        out.netMode!=3 || !out.netDriver) return false;
    auto& script=demo->script;
    script.Initialise(gameBase);
    auto* controller=reinterpret_cast<void*>(out.controller);
    return pinned::IsAdmittedNetworkClient(out,networkRequested,
        script.IsClass(controller,L"KF2VRNetPlayerController"),
        script.Read<int>(controller,L"NativeNetworkReady"));
}
bool ReadRotation(void* controller,pinned::NativeRotator& out) {
    auto* rotation=static_cast<std::byte*>(controller)+pinned::kActorRotation;
    if (!Readable(rotation,sizeof(out))) return false;
    std::memcpy(&out,rotation,sizeof(out)); return true;
}
adapter::pinned::NativeRotator RotationFromQuat(const kf2vr::Quat& q) {
    const auto forward=q.Rotate({1,0,0}),right=q.Rotate({0,1,0}),up=q.Rotate({0,0,1});
    constexpr double units=65536.0/6.283185307179586;
    return {static_cast<int>(std::lround(std::atan2(forward.z,std::hypot(forward.x,forward.y))*units)),
        static_cast<int>(std::lround(std::atan2(forward.y,forward.x)*units)),
        static_cast<int>(std::lround(std::atan2(-right.z,up.z)*units))};
}
void SupplyLockTargets(void* bridge);
std::uint64_t SupplyHands(void* bridge) {
    auto& script=demo->script;
    if (script.Read<void*>(bridge,L"PC")!=demo->controlledController || !demo->controlledPawn) return 0;
    const int previousGrips=script.Read<int>(bridge,L"NativeGripMask");
    const int previousTriggers=script.Read<int>(bridge,L"NativeTriggerMask");
    demo->handsBridge=bridge;
    if (demo->session) script.Write(demo->session,L"Hands",bridge);
    script.Invoke(bridge,script.FindFunction(bridge,L"RefreshEyeBase"),nullptr);
    const auto eyeBase=script.Read<kf2vr::Vec3>(bridge,L"NativeEyeBase");
    adapter::ScriptWriteBatch writes(script,bridge,batchHandWrites);
    const auto commitWrites=[&] {
        if (writes.Commit()) return true;
        Log("HandWriteBatch invalid=1 reason=update-refused");
        demo->handsValid=false;
        demo->failureRequested.store(true,std::memory_order_release);
        return false;
    };
    adapter::pinned::NativeRotator current{};
    ReadRotation(demo->controlledController,current);
    adapter::AppliedHeadAim aim{};
    auto frame=demo->frame;
    if (inputReplayRequested) {
        if (demo->replayPawn!=demo->controlledPawn) {
            demo->replayPawn=demo->controlledPawn;
            demo->replayBody=adapter::NativeActorRotation({0,current.yaw,0});
        }
        aim.reference={}; aim.bodyRotation=demo->replayBody;
        frame=replayInput.Next(reinterpret_cast<uintptr_t>(bridge),reinterpret_cast<uintptr_t>(demo->controlledPawn));
        demo->frame=frame;
        Log("ReplayInput sample=%llu time=%.6f epoch=%llu focused=%d synced=%d finished=%d left=%.3f right=%.3f active=%d,%d valid=%d,%d",
            static_cast<unsigned long long>(frame.poseSampleId),frame.predictedDisplayTime,
            static_cast<unsigned long long>(frame.referenceSpaceEpoch),frame.state==xr::SessionState::Focused,
            frame.actionsSynced,replayInput.Finished(),frame.handLeft.triggerAxis,frame.handRight.triggerAxis,
            frame.handLeft.triggerActive,frame.handRight.triggerActive,frame.handLeft.poseValid,frame.handRight.poseValid);
    } else if (handReplayRequested) {
        // Explicit offline fixture: same tracking conversion as real OpenXR.
        // Never enabled by a headset focus loss or normal play.
        if (demo->replayPawn!=demo->controlledPawn) {
            demo->replayPawn=demo->controlledPawn;
            demo->replayBody=adapter::NativeActorRotation({0,current.yaw,0});
        }
        aim.reference={}; aim.bodyRotation=demo->replayBody;
        frame.state=xr::SessionState::Focused; frame.actionsSynced=true;
        frame.headPoseValid=frame.headPoseTracked=true;
        frame.shouldRender=frame.viewsValid=true;
        frame.handLeft.poseTracked=frame.handRight.poseTracked=true;
        frame.handLeft.poseValid=frame.handLeft.aimPoseValid=true;
        frame.handRight.poseValid=frame.handRight.aimPoseValid=true;
        frame.handLeft.grip.pos={-.2f,-.25f,-.65f};
        frame.handRight.grip.pos={.2f,-.25f,-.25f};
        frame.handLeft.aim.rot={}; frame.handRight.aim.rot={};
        // The deterministic HUD fixture intentionally inspects both palms.
        frame.handLeft.grip.rot=kf2vr::Quat::FromAxisAngle({0,0,1},1.5707963f);
        frame.handRight.grip.rot=kf2vr::Quat::FromAxisAngle({0,0,1},-1.5707963f);
        // No XR session supplies display time here. Advance it with real time
        // so time-gated consumers (the 120 ms wrist-reveal dwell) can complete.
        frame.predictedDisplayTime=static_cast<double>(GetTickCount64())/1000.0;
        frame.handLeft.gripAxis=frame.handRight.gripAxis=0;
        frame.handLeft.triggerAxis=frame.handRight.triggerAxis=0;
        frame.handLeft.primaryPressed=frame.handLeft.secondaryPressed=false;
        if(wcsstr(GetCommandLineW(),L"-kf2vr-motion-fixture")) {
            // Explicit non-XR validation publishes the SAME authored input sample.
            frame.poseSampleId=GetTickCount64();
            frame.handLeft.aim.pos=frame.handLeft.grip.pos;
            frame.handRight.aim.pos=frame.handRight.grip.pos;
            frame.handLeft.triggerActive=frame.handRight.triggerActive=true;
            frame.handLeft.gripActive=frame.handRight.gripActive=true;
            frame.handLeft.primaryActive=frame.handRight.primaryActive=true;
            frame.handLeft.triggerAxis=(frame.poseSampleId/150)%2?1.f:0.f;
            frame.handRight.primaryPressed=(frame.poseSampleId/200)%2!=0;
            frame.referenceSpaceEpoch=(frame.poseSampleId/600)%2;
            const float motionPhase=script.Read<float>(bridge,L"MotionFixtureElapsed");
            frame.handLeft.gripAxis=motionPhase>.8f&&motionPhase<3.f?1.f:0.f;
            frame.handRight.aim.rot=(kf2vr::Quat::FromAxisAngle({0,1,0},.25f*std::sin(motionPhase*1.7f))
                *kf2vr::Quat::FromAxisAngle({0,0,1},.5f*std::sin(motionPhase*1.3f))).Normalized();
            frame.handRight.grip.rot=frame.handRight.aim.rot;
            frame.head.rot=kf2vr::Quat::FromAxisAngle({0,1,0},.18f*std::sin(motionPhase*.8f));
            frame.head.pos={.04f*std::sin(motionPhase),.02f*std::cos(motionPhase),0};
            frame.handLeft.grip.pos.x += .12f*std::sin(motionPhase*2.f);
            frame.handRight.grip.pos.y += .18f*std::cos(motionPhase*2.f);
            frame.handLeft.aim.pos=frame.handLeft.grip.pos; frame.handRight.aim.pos=frame.handRight.grip.pos;
            demo->frame=frame;demo->sampleTick=GetTickCount64();
        }
    }
    if ((inputReplayRequested && (frame.state!=xr::SessionState::Focused || !frame.actionsSynced || !frame.headPoseValid)) ||
        (!handReplayRequested && (!demo->ready || demo->failed || !demo->sampleTick || GetTickCount64()-demo->sampleTick>250 ||
        demo->headAim.SpaceChanged(frame) ||
        !demo->headAim.RenderState(reinterpret_cast<uintptr_t>(demo->controlledController),current,aim) ||
        frame.state!=xr::SessionState::Focused || !frame.actionsSynced || !frame.headPoseValid))) {
        writes.Write(L"NativeConnection",handReplayRequested?2:1);
        writes.Write(L"NativeHeadTracked",0);
        writes.Write(L"NativeValidMask",0);
        writes.Write(L"NativeGripMask",0);
        writes.Write(L"NativeTriggerMask",0);
        writes.Write(L"NativeGripActiveMask",0);
        writes.Write(L"NativeTriggerActiveMask",0);
        writes.Write(L"NativeButtonActiveMask",0);
        writes.Write(L"NativeButtonMask",0);
        writes.Write(L"NativePhysicalButtonMask",0);
        writes.Write(L"NativePhysicalButtonActiveMask",0);
        writes.Write(L"NativeStickActiveMask",0);
        writes.Write(L"NativeMoveX",0.f);
        writes.Write(L"NativeMoveY",0.f);
        writes.Write(L"NativeTurnX",0.f);
        writes.Write(L"NativeStickClickMask",0);
        writes.Write(L"NativeStickClickActiveMask",0);
        writes.Write(L"NativeHapticMask",0);
        writes.Write(L"NativeHandHapticMask",0);
        writes.Write(L"LeftGripValue",0.f);
        writes.Write(L"RightGripValue",0.f);
        writes.Write(L"LeftTriggerValue",0.f);
        writes.Write(L"RightTriggerValue",0.f);
        writes.Write(L"NativeHudMask",0); writes.Write(L"NativeHudDetail",0); demo->hud.Reset();
        demo->handsValid=false;
        commitWrites();
        return 0;
    }
    demo->leanMetres=adapter::SanitiseLeanMetres(script.Read<float>(bridge,L"NativeLeanAllowance"));
    if (!handReplayRequested) adapter::BoundRoomView(aim,frame,demo->leanMetres);
    if(script.Read<int>(bridge,L"MotionPlayback") && script.Read<int>(bridge,L"MotionNetwork")) {
        frame.handLeft.triggerAxis=frame.handRight.triggerAxis=0;
        frame.handLeft.gripAxis=frame.handRight.gripAxis=0;
        frame.handLeft.primaryPressed=frame.handRight.primaryPressed=false;
        frame.handLeft.secondaryPressed=frame.handRight.secondaryPressed=false;
        frame.handLeft.stickX=frame.handLeft.stickY=frame.handRight.stickX=frame.handRight.stickY=0;
    }
    int valid=0,grips=0,triggers=0,gripActive=0,triggerActive=0;
    const auto referenceInverse=aim.reference.rot.Inverse();
    // Grip origin -> wrist joint, per the script's controller profile.
    const auto wristOffset=script.Read<kf2vr::Vec3>(bridge,L"NativeWristOffset");
    const auto convert=[&](const auto& hand,unsigned index,const wchar_t* posField,const wchar_t* rotField) {
        const auto* gripField=index==0?L"LeftGripValue":L"RightGripValue";
        const auto* triggerField=index==0?L"LeftTriggerValue":L"RightTriggerValue";
        writes.Write(gripField,0.f);
        writes.Write(triggerField,0.f);
        if (!hand.poseValid || !hand.aimPoseValid) return;
        const auto finite=[](float value) { return std::isfinite(value); };
        if (!finite(hand.grip.pos.x) || !finite(hand.grip.pos.y) || !finite(hand.grip.pos.z) ||
            !finite(hand.aim.rot.x) || !finite(hand.aim.rot.y) || !finite(hand.aim.rot.z) || !finite(hand.aim.rot.w) ||
            std::abs(hand.aim.rot.LengthSq()-1.f)>.02f) return;
        auto grip=hand.grip;
        grip.pos=referenceInverse.Rotate(grip.pos-aim.reference.pos);
        grip.rot=(referenceInverse*hand.aim.rot).Normalized();
        const auto local=kf2vr::ToUnreal(grip);
        // OpenXR's grip origin is the palm centroid; every script consumer of
        // this position expects the wrist joint the drawn hand hangs from.
        const auto position=eyeBase+aim.bodyRotation.Rotate(
            adapter::WristFromGrip(local.pos,local.rot,wristOffset,index));
        const auto rotation=RotationFromQuat((aim.bodyRotation*local.rot).Normalized());
        writes.Write(posField,position); writes.Write(rotField,rotation);
        // Expose the actual grip frame separately. The established fields above
        // intentionally retain OpenXR aim orientation for current weapon input.
        // A missing grip orientation falls back to the CURRENT valid aim frame,
        // never a stale wrist from a prior sample. This does not change aim input.
        writes.Write(index==0?L"NativeLeftGripRotation":L"NativeRightGripRotation",rotation);
        if (finite(hand.grip.rot.x) && finite(hand.grip.rot.y) && finite(hand.grip.rot.z) &&
            finite(hand.grip.rot.w) && std::abs(hand.grip.rot.LengthSq()-1.f)<.02f) {
            auto actualGrip=hand.grip;
            actualGrip.rot=(referenceInverse*hand.grip.rot).Normalized();
            const auto localGrip=kf2vr::ToUnreal(actualGrip);
            writes.Write(index==0?L"NativeLeftGripRotation":L"NativeRightGripRotation",
                RotationFromQuat((aim.bodyRotation*localGrip.rot).Normalized()));
        }
        const float gripValue=hand.gripActive && finite(hand.gripAxis) ? std::clamp(hand.gripAxis,0.f,1.f) : 0.f;
        const float triggerValue=hand.triggerActive && finite(hand.triggerAxis) ? std::clamp(hand.triggerAxis,0.f,1.f) : 0.f;
        writes.Write(gripField,gripValue);
        writes.Write(triggerField,triggerValue);
        valid|=1<<index;
        // Carry and fire remain latched through ordinary analog pressure
        // jitter. Invalid/inactive samples clear the latch and cannot count
        // as the physical release required by the script's rearm gate.
        const int bit=1<<index;
        if (hand.gripActive && finite(hand.gripAxis)) {
            gripActive|=bit;
            if ((previousGrips&bit) ? hand.gripAxis>.2f : hand.gripAxis>=.65f) grips|=bit;
        }
        if (hand.triggerActive && finite(hand.triggerAxis)) {
            triggerActive|=bit;
            if ((previousTriggers&bit) ? hand.triggerAxis>.1f : hand.triggerAxis>=.55f) triggers|=bit;
        }
    };
    convert(frame.handLeft,0,L"LeftPosition",L"LeftRotation");
    convert(frame.handRight,1,L"RightPosition",L"RightRotation");
    const auto headRelative=kf2vr::BasisXrToUnreal(referenceInverse.Rotate(frame.head.pos-aim.reference.pos))*kf2vr::kProvisionalUnrealUnitsPerMetre;
    writes.Write(L"NativeHeadHeight",frame.head.pos.y);
    writes.Write(L"NativeStandingHeight",demo->headAim.StandingHeight());
    const auto& headQ=frame.head.rot;
    const bool headOrientationValid=std::isfinite(headQ.x) && std::isfinite(headQ.y) &&
        std::isfinite(headQ.z) && std::isfinite(headQ.w) && std::abs(headQ.LengthSq()-1.f)<.02f;
    writes.Write(L"NativeHeadTracked",int(frame.headPoseTracked &&
        std::isfinite(frame.head.pos.x) && std::isfinite(frame.head.pos.y) &&
        std::isfinite(frame.head.pos.z) && headOrientationValid));
    writes.Write(L"HeadPosition",eyeBase+aim.bodyRotation.Rotate(headRelative));
    auto relativeHead=frame.head;
    relativeHead.rot=headOrientationValid?(referenceInverse*frame.head.rot).Normalized():kf2vr::Quat{};
    const auto localHead=kf2vr::ToUnreal(relativeHead);
    writes.Write(L"NativeHeadRotation",RotationFromQuat((aim.bodyRotation*localHead.rot).Normalized()));
    writes.Write(L"BodyRotation",RotationFromQuat(aim.bodyRotation));
    writes.Write(L"NativeConnection",handReplayRequested?2:1);
    writes.Write(L"NativeDepthSupported",1);
    writes.Write(L"NativeValidMask",valid); writes.Write(L"NativeGripMask",grips);
    writes.Write(L"NativeTriggerMask",triggers);
    writes.Write(L"NativeGripActiveMask",gripActive);
    writes.Write(L"NativeTriggerActiveMask",triggerActive);
    const auto buttons=adapter::MapHandWeaponButtons(frame,valid);
    writes.Write(L"NativeButtonActiveMask",buttons.activeMask);
    writes.Write(L"NativeButtonMask",buttons.pressedMask);
    // Independent controls receive physical X/Y/B/A without the prototype's
    // right-grip + X flashlight chord consuming the other hand's lower button.
    int physicalButtons=0,physicalActive=0;
    const auto physicalButton=[&](int bit, bool active, bool pressed) {
        if (active) { physicalActive|=bit; if (pressed) physicalButtons|=bit; }
    };
    physicalButton(1,(valid&1) && frame.handLeft.primaryActive,frame.handLeft.primaryPressed);
    physicalButton(2,(valid&1) && frame.handLeft.secondaryActive,frame.handLeft.secondaryPressed);
    physicalButton(4,(valid&2) && frame.handRight.secondaryActive,frame.handRight.secondaryPressed);
    physicalButton(8,(valid&2) && frame.handRight.primaryActive,frame.handRight.primaryPressed);
    writes.Write(L"NativePhysicalButtonMask",physicalButtons);
    writes.Write(L"NativePhysicalButtonActiveMask",physicalActive);
    int stickActive=0;
    const auto writeStick=[&](const auto& hand,int index,const wchar_t* x,const wchar_t* y) {
        const bool active=(valid&(1<<index)) && hand.stickActive && std::isfinite(hand.stickX) && std::isfinite(hand.stickY);
        if (active) stickActive|=1<<index;
        writes.Write(x,active?std::clamp(hand.stickX,-1.f,1.f):0.f);
        writes.Write(y,active?std::clamp(hand.stickY,-1.f,1.f):0.f);
    };
    writeStick(frame.handLeft,0,L"LeftStickX",L"LeftStickY");
    writeStick(frame.handRight,1,L"RightStickX",L"RightStickY");
    writes.Write(L"NativeStickActiveMask",stickActive);
    const int clickActive=((valid&1) && frame.handLeft.stickClickActive?1:0) |
        ((valid&2) && frame.handRight.stickClickActive?2:0);
    const int clickMask=(frame.handLeft.stickPressed?1:0) | (frame.handRight.stickPressed?2:0);
    writes.Write(L"NativeStickClickActiveMask",clickActive);
    writes.Write(L"NativeStickClickMask",clickMask&clickActive);
    const int hapticMask=script.Read<int>(bridge,L"NativeHapticMask");
    const int handHapticMask=script.Read<int>(bridge,L"NativeHandHapticMask");
    // Drain both request lanes even during replay/menu suppression. Old
    // contact feedback must not fire when tracking or gameplay resumes.
    writes.Write(L"NativeHapticMask",0);
    writes.Write(L"NativeHandHapticMask",0);
    if (!handReplayRequested && !demo->menuVisible && ((hapticMask|handHapticMask)&valid&3)) {
        const auto pulses=adapter::ResolveScriptHaptics(valid,hapticMask,
            {script.Read<float>(bridge,L"NativeHapticStrength"),script.Read<float>(bridge,L"NativeHapticDuration")},
            handHapticMask,
            {script.Read<float>(bridge,L"NativeLeftHapticStrength"),script.Read<float>(bridge,L"NativeLeftHapticDuration")},
            {script.Read<float>(bridge,L"NativeRightHapticStrength"),script.Read<float>(bridge,L"NativeRightHapticDuration")});
        for (unsigned hand=0;hand<pulses.size();++hand)
            if (pulses[hand].amplitude>0.f && pulses[hand].duration>0.f)
                demo->backend.RequestHaptic(hand,pulses[hand].amplitude,pulses[hand].duration);
    }
    if (const int bell=script.Read<int>(bridge,L"NativeBellRequest")) {
        writes.Write(L"NativeBellRequest",0);
        if (!handReplayRequested) adapter::PlayRingsideBell(bell);
    }
    const auto owningHand=script.Read<int>(bridge,L"WeaponHand");
    adapter::SpatialHudSettings hudSettings;
    hudSettings.followMode=script.Read<int>(bridge,L"TopHudFollowMode");
    hudSettings.distance=script.Read<float>(bridge,L"TopHudDistance");
    hudSettings.height=script.Read<float>(bridge,L"TopHudHeight");
    hudSettings.scale=script.Read<float>(bridge,L"TopHudScale");
    hudSettings.yawDeadZoneDegrees=script.Read<float>(bridge,L"TopHudYawDeadZoneDegrees");
    hudSettings.pitchDeadZoneDegrees=script.Read<float>(bridge,L"TopHudPitchDeadZoneDegrees");
    hudSettings.translationDeadZone=script.Read<float>(bridge,L"TopHudTranslationDeadZone");
    hudSettings.detailLookDegrees=script.Read<float>(bridge,L"TopHudDetailLookDegrees");
    demo->hud.Update(frame,script.Read<int>(bridge,L"PreferredWeaponHand"),script.Read<int>(bridge,L"HudWeaponMask"),!demo->menuVisible,
        script.Read<int>(bridge,L"NativeHudSuppressMask"),script.Read<int>(bridge,L"NativeSelectorCapture")!=0,hudSettings);
    constexpr const wchar_t* hudPositions[]{L"HudStatusPosition",L"HudLeftAmmoPosition",L"HudRightAmmoPosition",L"HudSessionPosition",L"HudAlertPosition"};
    constexpr const wchar_t* hudRotations[]{L"HudStatusRotation",L"HudLeftAmmoRotation",L"HudRightAmmoRotation",L"HudSessionRotation",L"HudAlertRotation"};
    constexpr const wchar_t* hudSizes[]{L"HudStatusSize",L"HudLeftAmmoSize",L"HudRightAmmoSize",L"HudSessionSize",L"HudAlertSize"};
    int hudMask=0;
    for (unsigned i=0;i<5;++i) {
        const auto& p=demo->hud.Panels()[i];
        if (!p.valid) continue;
        auto pose=frame.head;
        pose.pos=referenceInverse.Rotate(p.center-aim.reference.pos);
        pose.rot=referenceInverse*p.rotation;
        const auto local=kf2vr::ToUnreal(pose);
        const kf2vr::Vec3 size{p.width*kf2vr::kProvisionalUnrealUnitsPerMetre,
            p.height*kf2vr::kProvisionalUnrealUnitsPerMetre,0};
        if (writes.Write(hudPositions[i],eyeBase+aim.bodyRotation.Rotate(local.pos)) &&
            writes.Write(hudRotations[i],RotationFromQuat(aim.bodyRotation*local.rot)) &&
            writes.Write(hudSizes[i],size)) hudMask|=1<<i;
    }
    writes.Write(L"NativeHudMask",hudMask);
    writes.Write(L"NativeHudDetail",demo->hud.DetailVisible()?1:0);
    if (!commitWrites()) return 0;
    script.Invoke(bridge,script.FindFunction(bridge,L"RecordHUDSample"),nullptr);
    SupplyLockTargets(bridge);
    demo->handsValid=owningHand>=0 && owningHand<2 && (valid&(1<<owningHand))!=0 &&
        script.Read<int>(bridge,L"NativeWeaponReady")!=0;
    return valid ? frame.poseSampleId : 0;
}
// Seeker Six / HRG Locust keep their lock list in a protected script array
// that only the stock flat DrawHUD reads. Copy it into the bridge's public
// LockTarget slots so the VR HUD can mark the locked Zeds in the world.
void SupplyLockTargets(void* bridge) {
    auto& script=demo->script;
    constexpr const wchar_t* slots[]{L"LockTarget0",L"LockTarget1",L"LockTarget2",L"LockTarget3",L"LockTarget4",L"LockTarget5"};
    struct ScriptArray { void** data; std::int32_t count,max; };
    void* weapon=script.Read<void*>(bridge,L"LockSource");
    int count=0;
    if (weapon && (script.IsClass(weapon,L"KFWeap_RocketLauncher_Seeker6") || script.IsClass(weapon,L"KFWeap_HRG_Locust"))) {
        const auto offset=script.FieldOffset(adapter::GameScript::ObjectClass(weapon),script.Intern(L"LockedTargets"));
        const auto list=offset ? adapter::GameScript::At<ScriptArray>(weapon,offset) : ScriptArray{};
        if (list.data && list.count>0 && list.count<=64 &&
            adapter::GameScript::Accessible(list.data,sizeof(void*)*list.count)) {
            for (int i=0;i<list.count && count<6;++i) {
                void* pawn=adapter::GameScript::At<void*>(list.data,sizeof(void*)*i);
                if (pawn && script.IsClass(pawn,L"Pawn")) script.Write(bridge,slots[count++],pawn);
            }
        }
    }
    for (int i=count;i<6;++i) script.Write(bridge,slots[i],static_cast<void*>(nullptr));
    script.Write(bridge,L"NativeLockCount",count);
}
bool LocalComfortActive() {
    if (!demo || GetCurrentThreadId()!=worldDrawThread.load(std::memory_order_acquire) ||
        !demo->controlledPawn || !demo->controlledController) return false;
    if (stereoRequested) {
        if (!demo->ready || demo->failed || demo->failureRequested.load(std::memory_order_acquire) ||
            !GameOwnsXr()) return false;
    } else if (!handReplayRequested) return false;
    pinned::LocalWorldSnapshot world{};
    return LocalWorld(lastLocalPlayer,world) &&
        world.controller==reinterpret_cast<uintptr_t>(demo->controlledController) &&
        demo->script.Read<void*>(demo->controlledController,L"Pawn")==demo->controlledPawn;
}
void ForwardProcessInternal(void* object,void* stack,void* result) {
    adapter::timing::VmBodySample sample;
    adapter::timing::Scope timing(adapter::timing::ScriptBody);
    originalProcessInternal(object,stack,result);
}
void HookProcessInternal(void* object,void* stack,void* result) {
    adapter::timing::VmSampleScope sample;
    adapter::timing::Scope timing(adapter::timing::ScriptDispatch);
    // Reuse only within this invocation. Each At/ObjectName validates memory;
    // rereading both for session, portal and weapon dispatch doubled that work
    // for virtually every VM call. No identity survives a callback or GC.
    void* function=nullptr;
    adapter::GameScript::Name name=0;
    if (demo && (stereoRequested || handReplayRequested)) {
        // This callback originates in GameViewportClient.Tick, before a pawn
        // exists. Keep lookup thread-local until its viewport/world validate.
        static thread_local adapter::GameScript sessionLookup(gameBase);
        static thread_local const auto sessionName=sessionLookup.Intern(L"NativeSessionUpdate");
        if (fastVmIdentity) {
            if (!adapter::ReadVmEntryIdentity(stack,function,name)) {
                ForwardProcessInternal(object,stack,result);return;
            }
        } else {
            function=adapter::GameScript::At<void*>(stack,0x14);
            name=adapter::GameScript::ObjectName(function);
        }
        if (name==sessionName &&
            sessionLookup.IsClass(object,L"VRSessionUI") &&
            sessionLookup.FindFunction(object,L"NativeSessionUpdate")==function) {
            UpdateSession(object);
            ForwardProcessInternal(object,stack,result); return;
        }
    }
    const bool worldThread=GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire);
    if (!demo || !worldThread || !demo->controlledController) {
        ForwardProcessInternal(object,stack,result); return;
    }
    auto& script=demo->script;
    if (!reuseVmIdentity || !function) {
        function=adapter::GameScript::At<void*>(stack,0x14);
        name=adapter::GameScript::ObjectName(function);
    }
    adapter::promo::Log::PhysicalScope promoPhysical(promoLog,script,object,name);
    static thread_local const auto commandoHudName=script.Intern(L"DrawSpecialPerkHUD");
    if (stereoRequested && name==commandoHudName &&
        adapter::SuppressCommandoHud(script,object,function,demo->handsBridge,demo->controlledController)) return;
    static thread_local const auto lockIconName=script.Intern(L"DrawTargetingIcon");
    if (stereoRequested && name==lockIconName && LocalComfortActive() &&
        adapter::SuppressLockOnIcon(script,object,function,adapter::GameScript::At<void*>(stack,0x2c),
                                    demo->handsBridge,demo->controlledController)) return;
    // Coordinated local test hook: exact owned callback, existing validated
    // world/game thread only. No property writes or general console dispatch.
    static thread_local const auto localTestName=script.Intern(L"NativeLocalTestPoll");
    if (name==localTestName && script.IsClass(object,L"VRLocalTestControl") &&
        script.FindFunction(object,L"NativeLocalTestPoll")==function) {
        localTestControl.Poll(script,object);
        ForwardProcessInternal(object,stack,result);return;
    }
    static thread_local const auto motionName=script.Intern(L"NativeMotionUpdate");
    if (name==motionName && script.IsClass(object,L"KF2VRNetHandsBridge") &&
        script.Read<void*>(object,L"PC")==demo->controlledController &&
        script.FindFunction(object,L"NativeMotionUpdate")==function) {
        adapter::AppliedHeadAim origin{};
        pinned::NativeRotator facing{};
        const bool originValid=ReadRotation(demo->controlledController,facing) &&
            demo->headAim.RenderState(reinterpret_cast<uintptr_t>(demo->controlledController),facing,origin);
        motionRuntime.Update(script,object,demo->controlledController,demo->frame,
            origin.reference,origin.bodyRotation,originValid,stereoRequested,handReplayRequested,
            demo->sampleTick?GetTickCount64()-demo->sampleTick:UINT64_MAX);
        if(script.Read<int>(object,L"MotionPlayback") && script.Read<int>(object,L"MotionNetwork"))
            Log("MotionNetwork sample=%d clip_time=%.6f clock=%.6f paused=%d",script.Read<int>(object,L"MotionSampleIndex"),
                script.Read<float>(object,L"MotionClipSeconds"),script.Read<float>(object,L"MotionClockSeconds"),script.Read<int>(object,L"MotionPaused"));
        ForwardProcessInternal(object,stack,result);return;
    }

    const auto positionName=*reinterpret_cast<const std::uint64_t*>(gameBase+adapter::build::Rva(0x22340d8));
    using Vm=adapter::VmCallbackFilter;
    using Callback=Vm::Callback;
    static thread_local Vm callbackFilter;
    const auto callback=callbackFilter.Lookup(name,positionName,[&](const wchar_t* text) { return script.Intern(text); });
    if (callback==Callback::Unrelated) {
        ForwardProcessInternal(object,stack,result); return;
    }
    if (callback==Callback::AddCameraLensEffect && (hideBileLens || hideBloodLens)) {
        // The only parameter is the lens emitter class.
        auto* lensLocals=adapter::GameScript::At<void*>(stack,0x2c);
        void* lens=lensLocals ? adapter::GameScript::At<void*>(lensLocals,0) : nullptr;
        bool bile=false,blood=false;
        if (lens && adapter::GameScript::ObjectName(adapter::GameScript::ObjectClass(lens))==script.Intern(L"Class")) {
            const auto puke=script.Intern(L"KFCameraLensEmit_Puke"),light=script.Intern(L"KFCameraLensEmit_Puke_Light");
            const auto bloodBase=script.Intern(L"KFCameraLensEmit_BloodBase"),gorge=script.Intern(L"KFCameraLensEmit_BloodGorge");
            void* type=lens;
            for (unsigned depth=0;type && depth<64 && !bile && !blood;++depth,type=adapter::GameScript::SuperStruct(type)) {
                const auto name=adapter::GameScript::ObjectName(type);
                bile=hideBileLens && (name==puke || name==light);
                blood=hideBloodLens && (name==bloodBase || name==gorge);
            }
        }
        if (bile) {
            if (Interesting(++bileLensSkipped)) Log("Bloat bile lens effect skipped count=%llu",
                static_cast<unsigned long long>(bileLensSkipped));
            return;
        }
        if (blood) {
            if (Interesting(++bloodLensSkipped)) Log("Hit blood lens effect skipped count=%llu",
                static_cast<unsigned long long>(bloodLensSkipped));
            return;
        }
    }
    if (portalRequested && callback==Callback::NativePortalShotsUpdate &&
        script.IsClass(object,L"VRWeap_PortalGun") &&
        script.FindFunction(object,L"NativePortalShotsUpdate")==function)
        portalHitscan.Refresh(lastLocalPlayer,object);
    if (portalRequested && callback==Callback::CalcWeaponFire && portalHitscan.Route(object,stack,result)) return;
    if (portalRequested && callback==Callback::HitWall && portalHitscan.ProjectileWall(object,stack)) return;
    const auto groups=Vm::Groups(callback);
    auto* locals=adapter::GameScript::At<void*>(stack,0x2c);
    adapter::promo::Log::DamageScope promoDamage(promoLog,script,
        callback==Callback::TakeDamage?object:nullptr,function);
    if (callback==Callback::NativeHandsUpdate) promoLog.LocalPlayer(script,demo->controlledController);
    if (callback==Callback::FireAmmunition &&
        adapter::MagazineFeedBlocksShot(script,demo->handsBridge,demo->controlledPawn,object,function)) return;
    if (callback==Callback::NativeMagazineFeedEvent &&
        adapter::RouteMagazineFeedEvent(script,demo->handsBridge,demo->controlledPawn,object,function,locals,result)) return;
    if (callback==Callback::RenderDisplay && demo->handsBridge) {
        const bool panel=script.IsClass(object,L"VRHUDPanel");
        const bool selector=!panel && script.IsClass(object,L"VRHandSelector");
        if(panel || selector) {
            const auto canvas=adapter::GameScript::At<void*>(locals,0);
            const auto width=script.Read<float>(canvas,L"ClipX"),height=script.Read<float>(canvas,L"ClipY");
            const void* owner=nullptr;const void* expected=nullptr;int index=-1,slot=-1;
            if(panel) {
                index=slot=script.Read<int>(object,L"PanelIndex");
                owner=script.Read<void*>(object,L"DisplayOwner");
                expected=script.Read<void*>(demo->handsBridge,L"SpatialHUD");
            } else {
                const auto inventory=script.Read<void*>(demo->handsBridge,L"HandInventory");
                expected=script.Read<void*>(inventory,L"Input");
                index=script.Read<int>(object,L"Hand");
                owner=script.Read<void*>(object,L"InputOwner");
                if(index>=0 && index<static_cast<int>(adapter::HudTextAlpha::SelectorCount))
                    slot=static_cast<int>(adapter::HudTextAlpha::PanelCount)+index;
            }
            // The panel's clear is already queued and its draws follow this
            // callback, so registration lands between them on the render side.
            renderQueue.Enqueue([=] {
                hudTextAlpha.allowRecent=renderQueue.Threaded();
                const bool registered=panel ? hudTextAlpha.RegisterPanel(index,owner,expected,width,height) :
                    hudTextAlpha.RegisterSelector(index,owner,expected,width,height);
                if(selectorDiagnostics && !panel && selectorRegistrations++<16)
                    Log("KF2VR_SELECTOR_REGISTER hand=%d owner=%p expected=%p canvas=%.0fx%.0f registered=%d",
                        index,owner,expected,width,height,registered);
                if (Interesting(++hudAlphaTargets)) Log("HUD text alpha target=%llu registered=%d kind=%s slot=%d reason=%s",
                    static_cast<unsigned long long>(hudAlphaTargets),registered,panel?"panel":"selector",slot,hudTextAlpha.lastReason);
                if (hudTextAlpha.lastFallback && hudAlphaFallbacks++<12)
                    Log("HUD text alpha fallback registration kind=%s slot=%d reason=%s threaded=%d",
                        panel?"panel":"selector",slot,hudTextAlpha.lastReason,renderQueue.Threaded()?1:0);
            });
        }
    }
    const bool walkBob=object==demo->controlledPawn && callback==Callback::UpdateWalkBob && LocalComfortActive();
    // KFPlayerInput adds these forced yaw/pitch deltas after raw player input.
    // Leave those out parameters untouched: physical head motion and intended
    // stick/mouse turns still flow through normal UpdateRotation, as do grab
    // movement restrictions, damage and release. Friction instead scales the
    // stick turn by up to half whenever the head view crosses a zed, which
    // reads as stutter; skipping it leaves CurrTurn/CurrLookUp as the stick set
    // them. Scope this to the local VR input object, including when a
    // weapon/hand pose is temporarily absent.
    const bool forcedLook=callback==Callback::ApplyForceLookAtPawn ||
        callback==Callback::ApplyAutoTarget || callback==Callback::ApplyTargetAdhesion ||
        callback==Callback::ApplyTargetFriction;
    if (forcedLook && object==script.Read<void*>(demo->controlledController,L"PlayerInput") && LocalComfortActive()) {
        if (Interesting(++demo->forcedLookSuppressions)) Log("VRComfort forcedLookSuppressed=%llu",
            static_cast<unsigned long long>(demo->forcedLookSuppressions));
        return;
    }
    const bool processView=callback==Callback::ProcessViewRotation;
    const bool cameraEffect=processView || callback==Callback::PlayCameraShake ||
        callback==Callback::ClientPlayCameraAnim || callback==Callback::PlayCameraAnim ||
        callback==Callback::ShakeView || callback==Callback::ViewShake ||
        callback==Callback::LandingShake;
    if (cameraEffect && LocalComfortActive()) {
        auto* camera=script.Read<void*>(demo->controlledController,L"PlayerCamera");
        const bool specialMove=script.IsClass(object,L"KFSpecialMove") &&
            script.Read<void*>(object,L"KFPOwner")==demo->controlledPawn;
        const bool localWeapon=script.IsClass(object,L"KFWeapon") &&
            script.Read<void*>(object,L"Instigator")==demo->controlledPawn;
        const bool suppress=(object==camera && (processView || callback==Callback::PlayCameraShake)) ||
            (specialMove && (processView || callback==Callback::PlayCameraAnim)) ||
            (localWeapon && (callback==Callback::PlayCameraAnim || callback==Callback::ShakeView)) ||
            (object==demo->controlledController && (callback==Callback::ClientPlayCameraAnim ||
                callback==Callback::ViewShake || callback==Callback::LandingShake));
        if (suppress) {
            // Block visual effects at their local destination. The caller still
            // runs damage, grab/release, animation notifies and force feedback.
            if (result && callback==Callback::PlayCameraAnim) {
                void* noAnimation=nullptr; std::memcpy(result,&noAnimation,sizeof(noAnimation));
            }
            if (result && callback==Callback::LandingShake) {
                const std::int32_t noShake=0; std::memcpy(result,&noShake,sizeof(noShake));
            }
            if (Interesting(++demo->cameraEffectSuppressions)) Log("VRComfort cameraEffectSuppressed=%llu",
                static_cast<unsigned long long>(demo->cameraEffectSuppressions));
            return;
        }
    }
    // KFPlayerController calls native WeaponProcessViewRotation and then the
    // scripted Engine.PlayerController super with its modified DeltaRot. Keep
    // all native recoil/buffer/timer work, but give the super only the incoming
    // intentional input. Zero recoil scales alone miss buffer saturation and
    // suppression recoil. This scope is independent of hand/weapon readiness.
    bool viewScope=false;
    if (processView && object==demo->controlledController && LocalComfortActive()) {
        const auto deltaOffset=script.FieldOffset(function,script.Intern(L"DeltaRot"));
        auto* deltaAddress=locals ? static_cast<std::byte*>(locals)+deltaOffset : nullptr;
        if (deltaOffset && Readable(deltaAddress,sizeof(pinned::NativeRotator))) {
            pinned::NativeRotator delta{};
            std::memcpy(&delta,deltaAddress,sizeof(delta));
            if (demo->viewRotationScope) {
                std::memcpy(deltaAddress,&demo->intendedViewDelta,sizeof(delta));
                if (std::memcmp(&delta,&demo->intendedViewDelta,sizeof(delta)) &&
                    Interesting(++demo->recoilViewSuppressions)) Log("VRComfort recoilViewSuppressed=%llu",
                        static_cast<unsigned long long>(demo->recoilViewSuppressions));
            } else demo->intendedViewDelta=delta;
            ++demo->viewRotationScope;
            viewScope=true;
        }
    }
    if (callback==Callback::NativeHandsUpdate && script.IsClass(object,L"VRHandsBridge") &&
        !script.IsClass(object,L"VRWeaponPresenter")) SupplyHands(object);
    // Pending fire belongs to the exact registered actor, even when tracking
    // is lost: cancellation must still clear its state. This opt-in registry
    // is currently created only by the standalone dual-wield feasibility probe.
    if ((groups & Vm::PendingFire) && adapter::RouteItemPendingFire(script,demo->handsBridge,demo->controlledPawn,
                                      object,function,locals,result)) return;
    if (((groups & Vm::Lifecycle) && adapter::RouteManagedWeaponLifecycle(script,demo->handsBridge,demo->controlledPawn,object,function,locals)) ||
        ((groups & Vm::Sprint) && adapter::RouteManagedSprint(script,demo->handsBridge,demo->controlledPawn,object,function,locals)) ||
        ((groups & Vm::Melee) && adapter::RouteManagedMelee(script,demo->handsBridge,demo->controlledPawn,object,function,locals,result))) return;
    // Medic acquisition has its own camera-based trace, separate from the
    // actual shot hooks. Dispatch the local timer with the held item's pose;
    // the helper retains stock eligibility, cadence and lock state callbacks.
    if (demo->handsBridge && callback==Callback::CheckTargetLock && script.IsClass(object,L"KFWeap_MedicBase")) {
        void* presenter=nullptr;
        const bool managed=adapter::ResolveItemPresenter(script,demo->handsBridge,demo->controlledPawn,object,presenter);
        if (managed && !presenter) return;
        if (!managed && demo->handsValid && object==demo->heldWeapon) presenter=demo->handsBridge;
        struct MedicLockParameters { void* weapon; } parameters{object};
        if (presenter && script.Invoke(presenter,script.FindFunction(presenter,L"UpdateMedicTargetLock"),&parameters)) return;
    }
    // The stock RPG custom shot keeps its projectile and backblast explosion;
    // only the camera-derived pose is replaced by its tracked exhaust socket.
    if (demo->handsBridge && callback==Callback::GetBackBlastLocationAndRotation &&
        script.IsClass(object,L"KFWeap_RocketLauncher_RPG7")) {
        void* presenter=nullptr;
        const bool managed=adapter::ResolveItemPresenter(script,demo->handsBridge,demo->controlledPawn,object,presenter);
        if (!managed && demo->handsValid && object==demo->heldWeapon) presenter=demo->handsBridge;
        if (presenter && adapter::RouteRPGBackBlast(script,presenter,object,function,stack)) return;
    }
    const bool melee=demo->handsValid && (callback==Callback::GetMeleeAimRotation || callback==Callback::GetMeleeStartTraceLocation) &&
        object==script.Read<void*>(demo->heldWeapon,L"MeleeAttackHelper");
    const bool aiming=demo->handsValid && ((object==demo->controlledController && callback==Callback::GetAdjustedAimFor) ||
        (melee && callback==Callback::GetMeleeAimRotation));
    // Gun animation and recoil still run. A flat-screen camera shake must not
    // rotate the player's HMD when they fire, reload or use the syringe.
    if (demo->handsValid && object==demo->heldWeapon &&
        (callback==Callback::ShakeView || callback==Callback::EnableIronSightsDoF)) return;
    adapter::WeaponAimStack::Scope itemAimScope(demo->itemAim);
    bool rejectShot=false;
    if (groups & Vm::BeginAim) adapter::BeginItemAim(script,demo->itemAim,itemAimScope,demo->handsBridge,demo->controlledPawn,
                         object,function,locals,rejectShot);
    if (rejectShot) return;
    adapter::WeaponHandlingStack::Scope handlingScope(demo->weaponHandling,script);
    if (groups & Vm::Handling) adapter::BeginWeaponHandling(script,demo->weaponHandling,handlingScope,demo->handsBridge,
                                demo->controlledPawn,demo->controlledController,object,function);
    adapter::WeaponEffectsScope effectsScope(script);
    if (groups & Vm::Effects) effectsScope.Enter(demo->handsBridge,demo->controlledPawn,object,function,locals);
    // Innermost, so stock perk code sees the acting item and its grip while
    // the outer item scopes still own aim, handling and effect receipts.
    adapter::PerkScope perkScope(script);
    if (groups & Vm::Perk) adapter::EnterLocalPerk(script,perkScope,demo->handsBridge,demo->controlledPawn,
                            object,function,locals);
    if (aiming) ++demo->aimScope;
    // KFWeapon.PlayWeaponAnimation calls SetAnim/PlayAnim, which can issue a
    // time-zero sound before the ordinary reload update. Let script restore
    // its previous instance-only notify flags before the stock clip changes.
    // Arming belongs to the reload owner's fully validated session, not here.
    // Query the gate in script: Unreal bools share packed storage, so reading
    // bInteractiveReloads/bReloadAudioOwned as native integers is not valid.
    struct ReloadAnimationParameters { void* W; adapter::GameScript::Name Sequence; } reloadParameters{object,0};
    if (callback==Callback::PlayWeaponAnimation && demo->handsBridge && demo->controlledPawn &&
        script.IsClass(object,L"KFWeapon") && script.Read<void*>(object,L"Instigator")==demo->controlledPawn &&
        script.FindFunction(object,L"PlayWeaponAnimation")==function &&
        script.Read<void*>(demo->handsBridge,L"PC")==demo->controlledController &&
        script.Read<void*>(demo->handsBridge,L"Human")==demo->controlledPawn) {
        struct ReloadGateParameters { std::int32_t ReturnValue=0; } gateParameters;
        auto* gate=script.FindFunction(demo->handsBridge,L"ReloadAudioHookGate");
        adapter::ScriptField gateResult;
        if (adapter::FindScriptField(gate,script.Intern(L"ReturnValue"),gateResult) &&
            gateResult.offset==0 && gateResult.size==sizeof(gateParameters) &&
            script.Invoke(demo->handsBridge,gate,&gateParameters) && gateParameters.ReturnValue==1) {
            adapter::ReadScriptLocal(function,locals,script.Intern(L"Sequence"),reloadParameters.Sequence);
            // An unreadable sequence still passes None to Before for cleanup;
            // no replacement clip is armed. Cleanup also runs when a menu,
            // replay or a newly disabled feature prevents new ownership.
            script.Invoke(demo->handsBridge,script.FindFunction(demo->handsBridge,L"BeforeReloadAnimation"),&reloadParameters);
        }
    }
    const bool portalEffects=portalRequested && callback==Callback::WeaponFired && portalHitscan.Effects(object,stack);
    if (!portalEffects) ForwardProcessInternal(object,stack,result);
    // Kismet HandleTeleport and Teleporter.Accept replace the controller's
    // rotation through ClientSetRotation. Remote relocation also does so in
    // ClientSetLocation, even without a requested destination-facing update.
    // Repair only that explicit overwrite boundary after stock moves the pawn;
    // comfort teleport, stick turns, recenter and ordinary head ticks bypass it.
    if ((callback==Callback::ClientSetRotation || callback==Callback::ClientSetLocation) &&
        object==demo->controlledController && LocalComfortActive() &&
        script.FindFunction(object,callback==Callback::ClientSetRotation ? L"ClientSetRotation" : L"ClientSetLocation")==function &&
        script.IsClass(demo->controlledPawn,L"KFPawn_Human") &&
        !script.IsClass(demo->controlledPawn,L"KFPawn_Customization") &&
        script.Read<int>(demo->controlledPawn,L"Health")>0) {
        pinned::NativeRotator destination{},level{},actual{};
        if (ReadRotation(object,destination) &&
            demo->headAim.WorldUpTransition(reinterpret_cast<uintptr_t>(object),destination,level)) {
            demo->renderPairLease={};
            const auto setRotation=reinterpret_cast<pinned::ActorSetRotationFn>(gameBase+adapter::build::Rva(pinned::kActorSetRotationRva));
            if (!setRotation(object,&level) || !ReadRotation(object,actual) ||
                actual.pitch!=level.pitch || actual.yaw!=level.yaw || actual.roll!=level.roll) {
                demo->headAim.Suspend(); demo->failed=true; demo->gamepad.Cancel();
                Log("HeadAim failed: map transition rotation rejected");
            }
        }
    }
    if (callback==Callback::ScoreDamage)
        promoLog.Score(script,object,function,locals,demo->controlledController);
    if (callback==Callback::ScoreDamage)
        adapter::ForwardSoloDamagePopup(script,demo->handsBridge,demo->controlledController,
            demo->controlledPawn,object,function,locals);
    if (callback==Callback::FireAmmunition)
        adapter::CompleteMagazineShot(script,demo->handsBridge,demo->controlledPawn,object,function);
    if (!handReplayRequested && !demo->menuVisible && callback==Callback::HandleRecoil) {
        const auto* shot=demo->itemAim.Current();
        if (shot && shot->weapon==object && shot->managed && shot->ready) {
            int support=-1;
            const auto hand=adapter::ManagedRecoilHand(script,demo->handsBridge,demo->controlledPawn,object,function,&support);
            if (hand>=0 && hand<=1) {
                const auto pulse=adapter::RecoilHapticsFor(static_cast<float>(script.Read<int>(object,L"maxRecoilPitch")),support>=0);
                demo->backend.RequestHaptic(static_cast<unsigned>(hand),pulse.primary.amplitude,pulse.primary.duration);
                if (support>=0) demo->backend.RequestHaptic(static_cast<unsigned>(support),pulse.support.amplitude,pulse.support.duration);
                // Kill/decapitation confirmation goes to the hand that last fired.
                script.Write(demo->handsBridge,L"NativeStrikeMask",(1<<hand)|(support>=0?1<<support:0));
            }
        }
    }
    if (viewScope) --demo->viewRotationScope;
    if (callback==Callback::UpdateCamera && demo->handsBridge &&
        object==script.Read<void*>(demo->controlledController,L"PlayerCamera") && LocalComfortActive()) {
        script.Invoke(demo->handsBridge,script.FindFunction(demo->handsBridge,L"EnforceCameraComfort"),nullptr);
    }
    if (callback==Callback::UpdateCamera && demo->session && stereoRequested && demo->ready && !demo->failed &&
        object==script.Read<void*>(demo->controlledController,L"PlayerCamera")) {
        pinned::LocalWorldSnapshot cameraWorld{};
        if (LocalWorld(lastLocalPlayer,cameraWorld) &&
            cameraWorld.controller==reinterpret_cast<uintptr_t>(demo->controlledController))
            script.Invoke(demo->session,script.FindFunction(demo->session,L"EnforceCameraComfort"),nullptr);
    }
    if (walkBob) {
        // KFPawn.UpdateEyeHeight retains stair/crouch/ceiling smoothing, then
        // calls UpdateWalkBob. Clear only its synthetic walking displacement
        // before GetPawnViewLocation consumes it; never remove pawn movement
        // or headset translation. bWeaponBob alone does not stop camera bob.
        if (script.Write(object,L"WalkBob",kf2vr::Vec3{}) && Interesting(++demo->walkBobSuppressions))
            Log("VRComfort walkBobSuppressed=%llu",static_cast<unsigned long long>(demo->walkBobSuppressions));
    }
    if (aiming) --demo->aimScope;
    if (demo->handsBridge && demo->controlledPawn && callback==Callback::SetPosition &&
        adapter::GameScript::At<void*>(locals,0)==demo->controlledPawn) {
        demo->heldWeapon=object;
        if (!handReplayRequested) SupplyHands(demo->handsBridge);
        script.Invoke(demo->handsBridge,script.FindFunction(demo->handsBridge,L"PlaceWeapon"),nullptr);
        script.Invoke(demo->handsBridge,script.FindFunction(demo->handsBridge,L"UpdateSpatialHUD"),nullptr);
    }
    if ((groups & Vm::FinishAim) && adapter::FinishItemAim(script,demo->itemAim,demo->handsBridge,demo->controlledPawn,
                              object,function,locals,result)) return;
    if (!demo->handsValid || !demo->handsBridge) return;
    if (object==demo->heldWeapon && callback==Callback::GetMuzzleLoc && result) {
        const auto location=script.Read<kf2vr::Vec3>(demo->handsBridge,L"FireLocation");
        std::memcpy(result,&location,sizeof(location));
    }
    // The stock function has already spawned this projectile and run its Init,
    // so the object return is the finished shot. Script decides whether its
    // world-Z toss belongs on a tracked, laser-aimed weapon.
    if (callback==Callback::SpawnProjectile && result && script.IsClass(object,L"KFWeapon")) {
        auto* projectile=*static_cast<void**>(result);
        if (script.IsClass(projectile,L"KFProjectile"))
            adapter::ClearProjectileToss(script,demo->handsBridge,object,projectile);
    }
    if (object==demo->controlledPawn && callback==Callback::GetWeaponStartTraceLocation && result) {
        const auto location=script.Read<kf2vr::Vec3>(demo->handsBridge,L"FireLocation");
        std::memcpy(result,&location,sizeof(location));
    }
    if (melee && callback==Callback::GetMeleeStartTraceLocation && result) {
        const auto hand=script.Read<int>(demo->handsBridge,L"WeaponHand");
        const auto location=script.Read<kf2vr::Vec3>(demo->handsBridge,hand==0?L"LeftPosition":L"RightPosition");
        std::memcpy(result,&location,sizeof(location));
    }
    if (demo->aimScope && object==demo->controlledPawn && callback==Callback::GetBaseAimRotation && result) {
        const auto rotation=script.Read<adapter::pinned::NativeRotator>(demo->handsBridge,L"FireRotation");
        std::memcpy(result,&rotation,sizeof(rotation));
        if (networkRequested) script.Write(demo->controlledController,L"NativeAimCalls",
            script.Read<int>(demo->controlledController,L"NativeAimCalls")+1);
        if (Interesting(++demo->aimObservations)) Log("HandAim sample=%llu pitch=%d yaw=%d cameraYaw=%d",
            static_cast<unsigned long long>(demo->aimObservations),rotation.pitch,rotation.yaw,
            adapter::GameScript::At<adapter::pinned::NativeRotator>(demo->controlledController,pinned::kActorRotation).yaw);
    }
}
void HookWeaponViewRotation(void* weapon,void* controller,float delta,pinned::NativeRotator* rotation) {
    if (demo && GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire) &&
        adapter::SuppressManagedRecoil(demo->script,demo->handsBridge,demo->controlledPawn,weapon,controller)) return;
    originalWeaponViewRotation(weapon,controller,delta,rotation);
}
void HookTraceStart(void* object,void* stack,void* result) {
    originalTraceStart(object,stack,result);
    if (demo && GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire) &&
        adapter::RouteItemTraceOrigin(demo->script,demo->itemAim,demo->handsBridge,
                                     demo->controlledPawn,object,result)) return;
    if (demo && demo->handsValid && demo->handsBridge && object==demo->heldWeapon && result &&
        GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire)) {
        const auto location=demo->script.Read<kf2vr::Vec3>(demo->handsBridge,L"FireLocation");
        std::memcpy(result,&location,sizeof(location));
        if (networkRequested) demo->script.Write(demo->controlledController,L"NativeTraceCalls",
            demo->script.Read<int>(demo->controlledController,L"NativeTraceCalls")+1);
    }
}
void HookPhysicalStart(void* object,void* stack,void* result) {
    // Engine Weapon.execGetPhysicalFireStartLoc, RVA47e3c0: consume its
    // optional vector normally, then replace the FVector return. Shotgun
    // pellets and Zed-time pistol projectiles must leave the held muzzle too.
    originalPhysicalStart(object,stack,result);
    if (demo && GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire) &&
        adapter::RouteItemTraceOrigin(demo->script,demo->itemAim,demo->handsBridge,
                                     demo->controlledPawn,object,result)) return;
    if (demo && demo->handsValid && object==demo->heldWeapon && result &&
        GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire)) {
        const auto location=demo->script.Read<kf2vr::Vec3>(demo->handsBridge,L"FireLocation");
        std::memcpy(result,&location,sizeof(location));
    }
}
void EnsureEyeResolution() {
    auto* viewport=lastLocalViewport;
    if (!Readable(viewport,0xbc)) return;
    unsigned width=ViewOutput(EyeOutputWidth());
    unsigned height=ViewOutput(EyeOutputHeight());
    // DLSS renders each eye at its mode's input size; the output keeps the
    // render-scale size. A failed DLSS returns here to ordinary sizing.
    if (dlss.Active()) {
        width=adapter::DlssRenderExtent(width,dlss.Mode());
        height=adapter::DlssRenderExtent(height,dlss.Mode());
    }
    if (singlePass) width*=2; // Both eyes side by side in one target.
    if (QuadActive()) height*=2; // Their inner views below them.
    demo->stereo.SetSplitSubmit(singlePass && singlePassSplit,&SplitBeforeEye,&SplitAfterEye);
    demo->stereo.SetSeparateRightState(singlePass && !singlePassSplit && singlePassSeparateState);
    if (!width || !height) return;
    unsigned currentWidth=0,currentHeight=0;
    std::memcpy(&currentWidth,static_cast<std::byte*>(viewport)+0xb4,4);
    std::memcpy(&currentHeight,static_cast<std::byte*>(viewport)+0xb8,4);
    if (currentWidth==width && currentHeight==height) return;
    // Resize before the engine constructs this frame's Canvas. Inside Draw,
    // that Canvas still owns the old backbuffer and DXGI rejects ResizeBuffers.
    // FWindowsViewport's RHI helper also resizes shared scene targets, without
    // the desktop work-area clamp in its outer window-resize function.
    using ResizeRhi=void(*)(void*,unsigned,unsigned,std::int32_t,std::int32_t,std::int32_t);
    const auto resize=reinterpret_cast<ResizeRhi>(gameBase+adapter::build::Rva(0xd1ef30));
    resize(static_cast<std::byte*>(viewport)-8,width,height,0,0,0);
    DXGI_SWAP_CHAIN_DESC actual{};
    auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
    if (!swapchain || FAILED(swapchain->GetDesc(&actual)) ||
        actual.BufferDesc.Width!=width || actual.BufferDesc.Height!=height) {
        Log("Eye resize failed requested=%ux%u actual=%ux%u",width,height,actual.BufferDesc.Width,actual.BufferDesc.Height);
        resize(static_cast<std::byte*>(viewport)-8,currentWidth,currentHeight,0,0,0);
        demo->failed=true; demo->gamepad.Cancel(); return;
    }
    Log("Eye render target resized=%ux%u runtimeRecommended=%d eyeRenderPercent=%u xrOutput=%ux%u dlss=%s desktop window unchanged",
        width,height,eyeRenderPercent==100,eyeRenderPercent,demo->backend.RecommendedWidth(),demo->backend.RecommendedHeight(),
        dlss.Active()?adapter::DlssModeName(dlss.Mode()):"Off");
}
bool RefreshMenuState();
void PumpNativeInput(float delta,bool neutral=false) {
    if (!lastLocalViewport || !Readable(lastLocalViewport,0x4c) || !std::isfinite(delta) || delta<0) return;
    void* client=nullptr;
    std::memcpy(&client,static_cast<std::byte*>(lastLocalViewport)+0x44,sizeof(client));
    if (!Readable(client,sizeof(void*))) return;
    auto** table=*reinterpret_cast<void***>(client);
    if (!Readable(table,0x40)) return;
    // Exact stock WinDrv dispatch at D1BAA5 and D1C27x: FName is 8 bytes
    // by value; float axis/delta time and gamepad flag follow on the stack.
    using AxisFn=std::int32_t(*)(void*,void*,std::int32_t,std::uint64_t,float,float,std::int32_t);
    using KeyFn=std::int32_t(*)(void*,void*,std::int32_t,std::uint64_t,std::int32_t,float,std::int32_t);
    const auto axis=reinterpret_cast<AxisFn>(table[0x38/8]);
    const auto key=reinterpret_cast<KeyFn>(table[0x28/8]);
    static void* isolationProbedController=nullptr;
    static bool isolationCharPending=false, isolationAxesUnchanged=false;
    static int isolationCharBaseline=0, isolationBlockedKeys=0, isolationBlockedAxes=0;
    static ULONGLONG isolationCharDeadline=0;
    if (isolationCharPending && demo->controlledController==isolationProbedController) {
        auto& script=demo->script;
        void* scriptViewport=lastLocalPlayer?script.Read<void*>(lastLocalPlayer,L"ViewportClient"):nullptr;
        void* gate=scriptViewport?script.Read<void*>(scriptViewport,L"DiagnosticInputGate"):nullptr;
        const int blockedChars=gate?script.Read<int>(gate,L"BlockedChars")-isolationCharBaseline:0;
        if (blockedChars>0 || GetTickCount64()>=isolationCharDeadline) {
            const bool passed=isolationBlockedKeys==6 && isolationBlockedAxes==2 && blockedChars==1 && isolationAxesUnchanged;
            Log("ReplayInputIsolationProbe passed=%d blockedKeys=%d blockedAxes=%d blockedChars=%d stockAxesUnchanged=%d",passed,isolationBlockedKeys,isolationBlockedAxes,blockedChars,isolationAxesUnchanged);
            isolationCharPending=false;
        }
    }
    if (handReplayRequested && !neutral && demo->controlledPawn && demo->controlledController &&
        isolationProbedController!=demo->controlledController &&
        wcsstr(GetCommandLineW(),L"-kf2vr-input-isolation-probe")) {
        auto& script=demo->script;
        void* scriptViewport=lastLocalPlayer?script.Read<void*>(lastLocalPlayer,L"ViewportClient"):nullptr;
        void* gate=scriptViewport?script.Read<void*>(scriptViewport,L"DiagnosticInputGate"):nullptr;
        void* input=script.Read<void*>(demo->controlledController,L"PlayerInput");
        const HWND probeWindow=replayProbeWindow.load();
        DWORD probeOwner=0;
        if (probeWindow) GetWindowThreadProcessId(probeWindow,&probeOwner);
        if (gate && input && IsWindow(probeWindow) && probeOwner==GetCurrentProcessId()) {
            isolationProbedController=demo->controlledController;
            const int keys=script.Read<int>(gate,L"BlockedKeys"), axes=script.Read<int>(gate,L"BlockedAxes"), chars=script.Read<int>(gate,L"BlockedChars");
            constexpr const wchar_t* names[]{L"aTurn",L"aLookUp",L"aForward",L"aStrafe"};
            std::array<float,4> before{};
            for (int i=0;i<4;++i) before[i]=script.Read<float>(input,names[i]);
            axis(client,lastLocalViewport,0,script.Intern(L"MouseX"),500.f,delta,0);
            axis(client,lastLocalViewport,0,script.Intern(L"MouseY"),500.f,delta,0);
            for (auto name:{L"W",L"LeftMouseButton",L"Tilde"}) {
                key(client,lastLocalViewport,0,script.Intern(name),0,1.f,0);
                key(client,lastLocalViewport,0,script.Intern(name),1,1.f,0);
            }
            bool unchanged=true;
            for (int i=0;i<4;++i) unchanged=unchanged && before[i]==script.Read<float>(input,names[i]);
            isolationBlockedKeys=script.Read<int>(gate,L"BlockedKeys")-keys;
            isolationBlockedAxes=script.Read<int>(gate,L"BlockedAxes")-axes;
            isolationAxesUnchanged=unchanged;
            isolationCharBaseline=chars;
            isolationCharDeadline=GetTickCount64()+2000;
            // Exercise the actual owned window character route, without an
            // unverified native vtable slot or global input/focus changes.
            isolationCharPending=true;
            const bool posted=PostMessageW(probeWindow,WM_CHAR,L'w',1)!=0;
            Log("ReplayInputIsolationChar posted=%d hwnd=%p owner_pid=%lu",posted,probeWindow,probeOwner);
        }
    }
    if (client!=demo->nativeInputClient) { demo->nativeKeys={}; demo->nativeInputClient=client; }
    // Input runs before Draw updates menuVisible. Query the live session too,
    // including its native shell and scoreboard, before consuming this sample.
    const bool menuInput=RefreshMenuState() || demo->menuVisible ||
        (demo->handsBridge && demo->script.Read<int>(demo->handsBridge,L"NativeMenuInputBlocked")==1);
    if (menuInput!=demo->menuInputBlocked) {
        // Clear held stock keys on open and require a physical release after
        // close, even when both transitions happen between viewport draws.
        demo->gamepad.Cancel();
        if (demo->handsBridge) demo->script.Invoke(demo->handsBridge,
            demo->script.FindFunction(demo->handsBridge,L"ReleaseControls"),nullptr);
        demo->menuInputBlocked=menuInput;
    }
    XINPUT_STATE state{};
    if (!neutral) demo->gamepad.GetState(0,&state);
    auto& pad=state.Gamepad;
    // Session menus consume Start on their own tick, never as a stock key.
    if (demo->session) pad.wButtons &= ~XINPUT_GAMEPAD_START;
    if (menuInput) {
        // Modal menus own trigger/pointer input; only the menu button remains.
        const WORD menuButton=pad.wButtons&XINPUT_GAMEPAD_START;
        pad={}; pad.wButtons=menuButton;
    }
    const bool independentHands=demo->handsBridge && demo->script.Read<int>(demo->handsBridge,L"NativeIndependentHands")==1;
    if (demo->handsBridge && (independentHands || demo->script.Read<int>(demo->handsBridge,L"NativeControlsEnabled"))) {
        // The hand bridge owns weapon actions. Keep locomotion, use, jump and
        // bash on the stock input path; never emit a second trigger/grenade.
        adapter::RemoveScriptWeaponActions(pad);
        if (independentHands) {
            pad.wButtons &= ~(XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB);
            // The latched selector owns hand/trigger actions, not thumbsticks.
            // Modal session menus are still blocked by the live-input gate.
            const int movementHand=demo->script.Read<int>(demo->handsBridge,L"MovementHand")==1?1:0;
            const auto motion=adapter::MapIndependentLocomotion(
                !neutral && !menuInput && demo->sampleTick && GetTickCount64()-demo->sampleTick<=250,
                demo->script.Read<int>(demo->handsBridge,L"NativeValidMask"),movementHand,
                demo->script.Read<float>(demo->handsBridge,L"NativeMoveX"),
                demo->script.Read<float>(demo->handsBridge,L"NativeMoveY"),
                demo->script.Read<float>(demo->handsBridge,L"NativeTurnX"));
            pad.sThumbLX=static_cast<SHORT>(std::lround(motion.x*32767.f));
            pad.sThumbLY=static_cast<SHORT>(std::lround(motion.y*32767.f));
            pad.sThumbRX=static_cast<SHORT>(std::lround(motion.turn*32767.f));

        }
    }
    // Apply recorded stick intent after both legacy and independent-hand
    // mappings: the latter otherwise replaces it with the absent XR axis.
    // Live XR never reads this explicit no-headset diagnostic input.
    if (networkRequested && handReplayRequested && !neutral && !menuInput && demo->handsBridge) {
        const auto intent=demo->script.Read<float>(demo->controlledController,L"NativeDiagnosticMoveY");
        if (std::isfinite(intent)) pad.sThumbLY=static_cast<SHORT>(std::clamp(intent,-1.f,1.f)*32767.f);
    }
    demo->turnAxis=pad.sThumbRX/32767.f;
    if (demo->session) {
        if (demo->script.Read<int>(demo->session,L"NativeSnapTurn")) pad.sThumbRX=0;
        else {
            const auto speed=demo->script.Read<float>(demo->session,L"SmoothTurnScale");
            pad.sThumbRX=static_cast<SHORT>(std::lround(kf2vr::adapter::ScaleSmoothTurnAxis(pad.sThumbRX/32767.f,speed)*32767.f));
        }
    }
    const float values[]{pad.sThumbLX/32767.f,pad.sThumbLY/32767.f,pad.sThumbRX/32767.f,0.f,
        pad.bLeftTrigger/255.f,pad.bRightTrigger/255.f};
    unsigned accepted=0;
    for (unsigned i=0;i<6 && (!demo->menuVisible || neutral);++i) {
        std::uint64_t name=0;
        std::memcpy(&name,reinterpret_cast<void*>(gameBase+adapter::build::Rva(0x2219338)+i*8),sizeof(name));
        accepted+=axis(client,lastLocalViewport,0,name,values[i],delta,1)!=0;
    }
    if (networkRequested && handReplayRequested && accepted && std::abs(values[1])>.1f)
        demo->script.Write(demo->controlledController,L"NativeMovementDispatches",
            demo->script.Read<int>(demo->controlledController,L"NativeMovementDispatches")+1);
    constexpr uintptr_t keyRvas[]{0x22193d0,0x22193d8,0x22193e0,0x22193e8,0x22193f0,0x22193f8,
        0x22193a0,0x22193a8,0x22193c8,0x2219400,0x2219408};
    constexpr WORD masks[]{XINPUT_GAMEPAD_A,XINPUT_GAMEPAD_B,XINPUT_GAMEPAD_X,XINPUT_GAMEPAD_Y,
        XINPUT_GAMEPAD_LEFT_SHOULDER,XINPUT_GAMEPAD_RIGHT_SHOULDER,XINPUT_GAMEPAD_LEFT_THUMB,
        XINPUT_GAMEPAD_RIGHT_THUMB,XINPUT_GAMEPAD_START};
    for (unsigned i=0;i<demo->nativeKeys.size();++i) {
        const bool down=i<9 ? (pad.wButtons&masks[i])!=0 : (i==9?pad.bLeftTrigger:pad.bRightTrigger)>30;
        if (down!=demo->nativeKeys[i]) {
            std::uint64_t name=0;
            std::memcpy(&name,reinterpret_cast<void*>(gameBase+adapter::build::Rva(keyRvas[i])),sizeof(name));
            key(client,lastLocalViewport,0,name,down?0:1,1.f,1);
            demo->nativeKeys[i]=down;
        }
    }
    if (Interesting(++demo->nativeInputTicks)) Log("NativeGamepad tick=%llu axesAccepted=%u left=%.3f,%.3f right=%.3f buttons=%x neutral=%d",
        static_cast<unsigned long long>(demo->nativeInputTicks),accepted,values[0],values[1],values[2],pad.wButtons,neutral);
}
bool RefreshMenuState() {
    auto* owner=MenuOwner();
    if (!owner || demo->script.Read<void*>(owner,L"PC")!=demo->controlledController) return false;
    pinned::LocalWorldSnapshot world{};
    if (!LocalWorld(lastLocalPlayer,world) || reinterpret_cast<void*>(world.controller)!=demo->controlledController) return false;
    auto& script=demo->script;
    return script.Invoke(owner,script.FindFunction(owner,L"RefreshMenuState"),nullptr) &&
        script.Read<int>(owner,L"NativeMenuContextValid")==1 &&
        script.Read<int>(owner,L"NativeMenuActive")==1;
}
thread_local void* focusFrameBridge=nullptr;
thread_local void* focusFrameController=nullptr;
adapter::focus::Decision DecideInventoryFocus(void* tickingWorld,void* info,float delta) noexcept {
    focusFrameBridge=nullptr; focusFrameController=nullptr;
    if (!demo || !demo->ready || demo->failed || demo->failureRequested.load(std::memory_order_acquire) ||
        !GameOwnsXr() || !std::isfinite(delta) || delta<=0 || !demo->handsBridge || !demo->controlledPawn) return {};
    pinned::LocalWorldSnapshot world{};
    auto& script=demo->script;
    if (!LocalWorld(lastLocalPlayer,world) || world.world!=reinterpret_cast<uintptr_t>(tickingWorld) ||
        world.worldInfo!=reinterpret_cast<uintptr_t>(info) ||
        world.controller!=reinterpret_cast<uintptr_t>(demo->controlledController) ||
        script.Read<void*>(demo->controlledController,L"Pawn")!=demo->controlledPawn ||
        script.Read<void*>(demo->handsBridge,L"PC")!=demo->controlledController ||
        script.Read<void*>(demo->handsBridge,L"Human")!=demo->controlledPawn) return {};
    // Refuse an unverified world-clock layout before preparing compensation.
    for (const auto& field:std::array<std::pair<const wchar_t*,std::uint32_t>,5>{{
        {L"TimeDilation",0x5dc},{L"TimeSeconds",0x5e4},{L"RealTimeSeconds",0x5e8},
        {L"AudioTimeSeconds",0x5ec},{L"DeltaSeconds",0x5f0}}}) {
        adapter::ScriptField reflected{};
        if (!adapter::FindScriptField(adapter::GameScript::ObjectClass(info),script.Intern(field.first),reflected) ||
            reflected.offset!=field.second || reflected.size!=sizeof(float)) return {};
    }
    if (!demo->sampleTick || GetTickCount64()-demo->sampleTick>250 ||
        demo->frame.state!=xr::SessionState::Focused || !demo->frame.actionsSynced ||
        !demo->frame.headPoseValid || !demo->frame.headPoseTracked || RefreshMenuState()) return {};
    focusFrameBridge=demo->handsBridge; focusFrameController=demo->controlledController;
    if (!script.Invoke(focusFrameBridge,script.FindFunction(focusFrameBridge,L"PrepareInventoryFocus"),nullptr)) {
        focusFrameBridge=nullptr; focusFrameController=nullptr; return {};
    }
    return {script.Read<float>(focusFrameBridge,L"NativeFocusScale"),focusFrameController};
}
void FinishInventoryFocus() noexcept {
    auto* bridge=focusFrameBridge; auto* controller=focusFrameController;
    focusFrameBridge=nullptr; focusFrameController=nullptr;
    // Never restore compensation through a successor's bridge after travel.
    if (demo && bridge && demo->handsBridge==bridge && demo->controlledController==controller &&
        demo->script.Read<void*>(bridge,L"PC")==controller)
        demo->script.Invoke(bridge,demo->script.FindFunction(bridge,L"FinishInventoryFocus"),nullptr);
}
void HookGetMousePosition(void* viewport,menuNative::Point* point) {
    if (GameOwnsXr() && demo->menuCursorActive && viewport==demo->menuCursorViewport && point) {
        *point=demo->menuCursor; ++demo->menuCursorReads; return;
    }
    originalGetMousePosition(viewport,point);
    if (!point || !GameOwnsXr() || viewport!=lastLocalViewport || !Readable(viewport,menuNative::WindowsViewportHwnd+sizeof(HWND))) return;
    auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
    DXGI_SWAP_CHAIN_DESC desc{};
    if (!swapchain || FAILED(swapchain->GetDesc(&desc))) return;
    const HWND hwnd=adapter::GameScript::At<HWND>(viewport,menuNative::WindowsViewportHwnd);
    RECT client{};
    if (!hwnd || hwnd!=desc.OutputWindow || !GetClientRect(hwnd,&client)) return;
    const auto width=adapter::GameScript::At<unsigned>(viewport,0xb4);
    const auto height=adapter::GameScript::At<unsigned>(viewport,0xb8);
    if (width!=desc.BufferDesc.Width || height!=desc.BufferDesc.Height || width>16384 || height>16384) return;
    menuNative::Point mapped;
    if (adapter::MapDesktopMenuPoint(*point,client.right-client.left,client.bottom-client.top,
        static_cast<int>(width),static_cast<int>(height),mapped)) *point=mapped;
}
struct GameMenuSink final : adapter::MenuInputSink {
    void* interaction=nullptr;
    void* engine=nullptr;
    void* viewport=nullptr;
    menuNative::InputKeyFn key=nullptr;
    menuNative::InputAxisFn axis=nullptr;
    const char* refusal="none";
    bool Refuse(const char* reason) { refusal=reason; return false; }
    bool Resolve() {
        auto& script=demo->script;
        // UGameViewportClient and its FViewportClient interface are different
        // subobjects. Reflection starts from the real LocalPlayer UObject.
        auto* client=script.Read<void*>(lastLocalPlayer,L"ViewportClient");
        interaction=script.Read<void*>(client,L"ScaleformInteraction");
        if (!script.IsClass(interaction,L"GFxInteraction")) return Refuse("gfx-interaction");
        auto* table=adapter::GameScript::At<void*>(interaction,0);
        key=adapter::GameScript::At<menuNative::InputKeyFn>(table,menuNative::GfxInputKeySlot);
        axis=adapter::GameScript::At<menuNative::InputAxisFn>(table,menuNative::GfxInputAxisSlot);
        const auto focus=adapter::GameScript::At<menuNative::FocusMovieFn>(table,menuNative::GfxGetFocusMovieSlot);
        if (reinterpret_cast<uintptr_t>(key)!=gameBase+adapter::build::Rva(menuNative::GfxInputKeyRva) ||
            reinterpret_cast<uintptr_t>(axis)!=gameBase+adapter::build::Rva(menuNative::GfxInputAxisRva) ||
            reinterpret_cast<uintptr_t>(focus)!=gameBase+adapter::build::Rva(menuNative::GfxGetFocusMovieRva)) return Refuse("gfx-interface");
        auto* movie=script.Read<void*>(demo->controlledController,L"MyGFxManager");
        if (demo->session && script.Read<int>(demo->session,L"NativeScoreboardActive"))
            movie=script.Read<void*>(script.Read<void*>(demo->controlledController,L"MyGFxHUD"),L"GfxScoreBoardPlayer");
        if (!movie || focus(interaction,0)!=movie) return Refuse("gfx-focus-movie");
        engine=adapter::GameScript::At<void*>(reinterpret_cast<void*>(gameBase+adapter::build::Rva(menuNative::GfxEngineGlobalRva)),0);
        if (!Readable(engine,menuNative::EngineMousePosition+sizeof(menuNative::Point))) return Refuse("gfx-engine");
        viewport=adapter::GameScript::At<void*>(engine,menuNative::EngineViewport);
        DXGI_SWAP_CHAIN_DESC desc{};
        auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
        if (!swapchain || FAILED(swapchain->GetDesc(&desc)) ||
            adapter::GameScript::At<HWND>(viewport,menuNative::WindowsViewportHwnd)!=desc.OutputWindow)
            return Refuse("gfx-viewport-owner");
        return true;
    }
    bool Move(int x,int y) override {
        if (!Resolve()) return false;
        demo->menuCursor={x,y}; demo->menuCursorViewport=viewport;
        auto& cache=*reinterpret_cast<menuNative::Point*>(static_cast<std::byte*>(engine)+menuNative::EngineMousePosition);
        adapter::ScopedMenuCursor cursor(demo->menuCursorActive,cache,demo->menuCursor);
        const auto reads=demo->menuCursorReads;
        // The non-gamepad branch reads both coordinates through GetMousePos,
        // updates GFx's cache, and dispatches a real mouse move to the movie.
        const bool accepted=axis(interaction,0,demo->script.Intern(L"MouseX"),0.f,0.f,0)!=0;
        const auto observed=adapter::GameScript::At<menuNative::Point>(engine,menuNative::EngineMousePosition);
        const bool matched=demo->menuCursorReads>reads && observed.x==x && observed.y==y;
        if (!matched || Interesting(demo->frame.poseSampleId)) Log("SpatialMenu virtualCursor=%d,%d matched=%d accepted=%d desktopWarp=0",x,y,matched,accepted);
        return accepted && matched ? true : Refuse(matched ? "gfx-move-unaccepted" : "gfx-cursor-receipt");
    }
    bool Button(bool down) override {
        if (!Resolve()) return false;
        if (viewport!=demo->menuCursorViewport) return Refuse("gfx-button-cursor-owner");
        auto& cache=*reinterpret_cast<menuNative::Point*>(static_cast<std::byte*>(engine)+menuNative::EngineMousePosition);
        adapter::ScopedMenuCursor cursor(demo->menuCursorActive,cache,demo->menuCursor);
        const bool accepted=key(interaction,0,demo->script.Intern(L"LeftMouseButton"),down?0:1,down?1.f:0.f,0)!=0;
        Log("SpatialMenu buttonDown=%d accepted=%d gfxOnly=1 sample=%llu",down,accepted,
            static_cast<unsigned long long>(demo->frame.poseSampleId));
        return accepted;
    }
    bool Wheel(int steps) override {
        if (!Resolve() || (steps!=1 && steps!=-1)) return false;
        if (viewport!=demo->menuCursorViewport) return Refuse("gfx-wheel-cursor-owner");
        auto& cache=*reinterpret_cast<menuNative::Point*>(static_cast<std::byte*>(engine)+menuNative::EngineMousePosition);
        adapter::ScopedMenuCursor cursor(demo->menuCursorActive,cache,demo->menuCursor);
        const auto name=demo->script.Intern(steps>0 ? L"MouseScrollUp" : L"MouseScrollDown");
        const bool accepted=key(interaction,0,name,0,1.f,0)!=0;
        key(interaction,0,name,1,0.f,0);
        Log("SpatialMenu scroll=%d accepted=%d gfxOnly=1",steps,accepted);
        return accepted;
    }
    bool Cancel() override {
        if (!Resolve()) return false;
        // Mouse-up carries its own coordinates. Set those outside BEFORE up,
        // without sending an out-of-bounds drag move that could snap a slider
        // to its endpoint. Hover is cleared only after the button is released.
        const menuNative::Point outside{-10000,-10000};
        demo->menuCursor=outside; demo->menuCursorViewport=viewport;
        const bool released=Button(false);
        if (released) Move(outside.x,outside.y);
        return released;
    }
};
void CancelMenuPointer() {
    if (demo->session) {
        demo->script.Write(demo->session,L"NativePointerCancelled",1);
        demo->script.Invoke(demo->session,demo->script.FindFunction(demo->session,L"UpdatePointer"),nullptr);
    }
    GameMenuSink sink;
    if (demo->menuInput.Cancel(sink) && demo->menuCursorViewport && demo->menuCursor.x!=-10000)
        sink.Move(-10000,-10000);
    demo->menuCursorActive=false;
}
bool MenuWindowFocused() {
    DXGI_SWAP_CHAIN_DESC desc{};
    auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
    return swapchain && SUCCEEDED(swapchain->GetDesc(&desc)) && desc.OutputWindow==GetForegroundWindow();
}
void PumpMenuPointer() {
    const auto& pointer=demo->menu.Pointer();
    // XR focus owns controller interaction. The desktop window may be behind
    // SteamVR/Codex while the runtime still grants this application focus.
    // GFx dispatch stays on the verified local movie/viewport and never sends
    // OS mouse input or falls through to gameplay.
    if (!pointer.hit || pointer.cancelled || !RefreshMenuState()) {
        CancelMenuPointer(); demo->menu.DisarmInput(); return;
    }
    auto& script=demo->script;
    if (demo->session) {
        script.Write(demo->session,L"NativePointerU",pointer.u);
        script.Write(demo->session,L"NativePointerV",pointer.v);
        script.Write(demo->session,L"NativePointerPressed",int(pointer.pressed));
        script.Write(demo->session,L"NativePointerReleased",int(pointer.released));
        script.Write(demo->session,L"NativePointerCancelled",0);
        // A stock slider/button keeps its capture when dragged over Resume.
        script.Write(demo->session,L"NativeStockPointerHeld",int(demo->menuInput.Held()));
        script.Invoke(demo->session,script.FindFunction(demo->session,L"UpdatePointer"),nullptr);
        if (script.Read<int>(demo->session,L"NativeShellActive")) return;
        if (script.Read<int>(demo->session,L"NativePointerConsumed")) {
            // The Resume footer belongs to the session, not the stock movie.
            // Release any old GFx capture without cancelling this new button.
            GameMenuSink sink;
            demo->menuInput.Cancel(sink);
            if (demo->menuCursorViewport && demo->menuCursor.x!=-10000) sink.Move(-10000,-10000);
            demo->menuCursorActive=false;
            return;
        }
    }
    auto* owner=MenuOwner();
    if (!script.Invoke(owner,script.FindFunction(owner,L"PrepareMenuInput"),nullptr)) {
        CancelMenuPointer(); demo->menu.DisarmInput();
        if (Interesting(++demo->menuInputRefusals)) Log("SpatialMenu input refused: reason=script-prepare triggerDisarmed=1");
        return;
    }
    GameMenuSink sink;
    if (!demo->menuInput.Update(pointer,static_cast<int>(demo->width),static_cast<int>(demo->height),true,sink)) {
        demo->menu.DisarmInput();
        if (Interesting(++demo->menuInputRefusals)) Log("SpatialMenu input refused: reason=%s triggerDisarmed=1 beamRetained=1",sink.refusal);
    }
}
bool BeginDemoFrame(xr::FrameState& frame);
void RunDeferredGameWork();
// Render side: end a begun XR frame with zero layers and drop the eye atlas.
bool DiscardRenderFrame() {
    demo->gpuTiming.End(demo->backend.Context(),false);
    bool ended=true;
    if (demo->render.xrPending) { ended=demo->backend.EndFrame(); demo->render.xrPending=false; }
    if (demo->ready) demo->blit.OnResize();
    demo->eyeAtlasView.Reset(); demo->eyeAtlas.Reset();
    demo->render.packet.atlasReady=false;
    return ended;
}
// CPU time this thread actually ran since the previous call, in ms. Thread
// cycle time is TSC-based on current Windows, so the TSC rate over the same
// interval converts it; blocking waits are excluded, spin-waits are not.
double ThreadCpuMs(std::array<double,3>& last) {
    ULONG64 cycles=0;
    QueryThreadCycleTime(GetCurrentThread(),&cycles);
    const double tsc=static_cast<double>(__rdtsc()),now=adapter::timing::Now();
    const double ms=last[1] && tsc>last[1] && now>last[2] ?
        (static_cast<double>(cycles)-last[0])*(now-last[2])/(tsc-last[1]) : 0;
    last={static_cast<double>(cycles),tsc,now};
    return ms;
}
// Threaded rendering: the present-side FrameTiming is the render thread's, so
// the game thread logs its own window at each frame's XR request.
void GameThreadFrame() {
    if (!adapter::timing::enabled) return;
    using namespace adapter::timing;
    auto& t=Current();t.Advance();++t.presents;
    const auto elapsed=t.last-t.since;
    if (elapsed<5000) return;
    static std::array<double,3> cpu{};
    Log("GameThreadTiming revision=1 elapsedMs=%.3f frames=%llu cpuMs=%.3f otherMs=%.3f controllerMs=%.3f simulationMs=%.3f leftMs=%.3f rightMs=%.3f worldMs=%.3f renderWaitMs=%.3f viewSetupMs=%.3f sceneSetupMs=%.3f viewportSetupMs=%.3f",
        elapsed,static_cast<unsigned long long>(t.presents),ThreadCpuMs(cpu),t.milliseconds[Other],t.milliseconds[Controller],
        t.milliseconds[Simulation],t.milliseconds[LeftView],t.milliseconds[RightView],t.milliseconds[WorldScene],
        t.milliseconds[XrBegin],t.milliseconds[ViewSetup],t.milliseconds[SceneSetup],t.milliseconds[ViewportSetup]);
    t.milliseconds={};t.calls={};t.presents=0;t.since=t.last;
}
// Begin the XR frame this draw renders. Every XR frame call belongs to the
// render side: under -onethread this runs inline; otherwise the game waits
// while the render thread drains the previous frame and the runtime's wait.
bool AcquireFrame(std::string& error) {
    struct Request {
        HANDLE done=nullptr;
        bool ok=false;
        xr::FrameState frame;
        std::string error;
        ~Request() { if (done) CloseHandle(done); }
    };
    auto request=std::make_shared<Request>();
    const bool queued=renderQueue.Threaded();
    if (queued && !(request->done=CreateEventW(nullptr,TRUE,FALSE,nullptr))) { error="frame request event"; return false; }
    renderQueue.Enqueue([request] {
        auto& render=demo->render;
        if (render.xrPending) {
            // A begun frame whose draw never reached Present.
            demo->gpuTiming.End(demo->backend.Context(),false);
            const bool ended=demo->backend.EndFrame();
            render.xrPending=false;
            Log("XR unpresented frame ended sample=%llu ended=%d zeroLayers=1",
                static_cast<unsigned long long>(render.begunSample),ended);
        }
        auto& frame=request->done ? request->frame : demo->frame;
        request->ok=BeginDemoFrame(frame);
        if (request->ok) { render.xrPending=true; render.begunSample=frame.poseSampleId; }
        else request->error=demo->backend.LastError();
        if (request->done) SetEvent(request->done);
    });
    if (queued) {
        adapter::timing::Scope timing(adapter::timing::XrBegin);
        if (WaitForSingleObject(request->done,2000)!=WAIT_OBJECT_0) {
            Log("XR frame request timed out; this draw stays mono and unsubmitted");
            return false;
        }
        if (request->ok) demo->frame=request->frame;
    }
    if (queued) GameThreadFrame();
    error=request->error;
    return request->ok;
}
bool PrepareOwnerAfterMovie() {
    std::uint64_t ticket=0;
    // UE3 draws the world while its loading movie still owns presentation.
    // Let that stock draw finish the delayed movie-stop lifecycle before XR
    // resumes; a momentary gap between movie Presents is not completion.
    auto* engine=demo->script.Read<void*>(demo->session,L"SessionEngine");
    const bool loadingMovie=engine &&
        demo->script.Read<double>(engine,L"LoadingMovieStartTime")>0.0;
    const auto action=demo->presentHandoff.Action(ticket,loadingMovie);
    if (action==adapter::PresentHandoff::OwnerAction::Continue) return true;
    if (action==adapter::PresentHandoff::OwnerAction::Wait) return false;
    if (action==adapter::PresentHandoff::OwnerAction::UnsafeOverlap) {
        if (!demo->failureRequested.exchange(true,std::memory_order_acq_rel))
            Log("Stereo failed: movie Present overlapped active owner rendering; stop requested");
        return false;
    }
    adapter::PresentOwnerScope ownerWork(demo->presentHandoff);
    if (!ownerWork) return false;
    // Called only inside an owner scope after the movie's engine Present has
    // returned. No XR image is rendered until owner Present, so a pending
    // pre-load frame can be balanced with zero layers, never reused as an atlas.
    demo->gamepad.Cancel();
    CancelMenuPointer(); demo->menu.CancelInput();
    demo->sessionMenuInput.Reset(); demo->snapTurn.Reset();
    demo->sampleTick=0; demo->renderPairLease={}; demo->renderWorldViewOffset={};
    demo->pending=false; demo->atlasReady=false; demo->menuFrame=false; demo->eyePass=-1;
    if (demo->ready) {
        ++demo->resizeGeneration;
        renderQueue.Enqueue([ticket] {
            const bool discarded=demo->render.xrPending;
            if (!DiscardRenderFrame()) {
                demo->failed=true;
                Log("XR movie frame cancellation failed: %s",demo->backend.LastError().c_str());
            } else Log("XR movie handoff resumed generation=%llu discardedPending=%d ownerOnly=1 freshFrameRequired=1",
                static_cast<unsigned long long>(ticket),discarded);
        });
        if (demo->failed) return false;
    } else Log("XR movie handoff resumed generation=%llu discardedPending=0 ownerOnly=1 freshFrameRequired=1",
        static_cast<unsigned long long>(ticket));
    demo->presentHandoff.Complete(ticket);
    const auto plateFrames=demo->backend.StaticQuadFrames();
    if (plateFrames!=demo->loadingPlateLogged) {
        Log("LoadingPlate movie frames=%llu failures=%llu",static_cast<unsigned long long>(plateFrames),
            static_cast<unsigned long long>(demo->backend.StaticQuadFailures()));
        demo->loadingPlateLogged=plateFrames;
    }
    return true;
}
// Whether an owner frame with no world should carry the loading plate: before
// the local world is admitted (startup, the network handshake), across travel
// and while UE3's loading movie owns presentation. An in-match Present with no
// world family keeps zero layers so a stock menu is never covered.
bool ShowLoadingPlate() {
    if (!demo->loadingPlate.load(std::memory_order_acquire)) return false;
    if (demo->travelling.load(std::memory_order_acquire) || !demo->controlledController) return true;
    auto* engine=demo->session ? demo->script.Read<void*>(demo->session,L"SessionEngine") : nullptr;
    return engine && demo->script.Read<double>(engine,L"LoadingMovieStartTime")>0.0;
}
void UpdateSession(void* session) {
    auto& script=demo->script;
    script.Initialise(gameBase);
    auto* viewport=script.Read<void*>(session,L"Viewport");
    if (!script.IsClass(viewport,L"VRGameViewportClient") || script.Read<void*>(viewport,L"VRSession")!=session) return;
    const DWORD thread=GetCurrentThreadId();
    DWORD expected=0;
    worldDrawThread.compare_exchange_strong(expected,thread,std::memory_order_acq_rel);
    if (worldDrawThread.load(std::memory_order_acquire)!=thread) return;
    demo->session=session; demo->sessionRegistered.store(true,std::memory_order_release);
    if (!PrepareOwnerAfterMovie()) return;
    if (script.Read<int>(session,L"NativeTravelPending")) {
        if (!demo->travelling.exchange(true,std::memory_order_acq_rel)) {
            promoLog.BeginTravel();
            CancelMenuPointer(); demo->gamepad.Cancel(); demo->sessionMenuInput.Reset(); demo->snapTurn.Reset();
            demo->menu.Reset(); demo->headAim.Reset(); demo->renderPairLease={};
            demo->handsBridge=nullptr; demo->heldWeapon=nullptr; demo->handsValid=false;
            demo->controlledPawn=nullptr; demo->controlledController=nullptr;
            Log("SessionTravel world references released replay=%d",handReplayRequested);
            // Dismiss the last projected scene before a blocking engine load.
            // The runtime keeps tracking; never show a frozen game camera.
            if (demo->ready) {
                demo->pending=false; demo->atlasReady=false; ++demo->resizeGeneration;
                renderQueue.Enqueue([] {
                    DiscardRenderFrame();
                    xr::FrameState dismissal;
                    if (BeginDemoFrame(threadedRender ? dismissal : demo->frame))
                        demo->backend.EndFrame(demo->loadingPlate.load(std::memory_order_acquire));
                });
            }
        }
        return;
    }
    auto* pc=script.Read<void*>(session,L"PC");
    auto* player=script.Read<void*>(pc,L"Player");
    pinned::LocalWorldSnapshot world{};
    if (!script.IsClass(player,L"LocalPlayer") || script.Read<void*>(player,L"ViewportClient")!=viewport ||
        !LocalWorld(player,world) || reinterpret_cast<void*>(world.controller)!=pc) return;
    lastLocalPlayer=player;
    demo->controlledController=pc;
    if (demo->travelling.exchange(false,std::memory_order_acq_rel)) {
        DXGI_SWAP_CHAIN_DESC desc{};
        auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
        if (swapchain && SUCCEEDED(swapchain->GetDesc(&desc))) {
            demo->width=desc.BufferDesc.Width; demo->height=desc.BufferDesc.Height;
        }
    }
    script.Write(session,L"NativeConnection",demo->ready && !demo->failed ? 1 : 0);
    if (!demo->ready || demo->failed || !GameOwnsXr()) return;
    script.Invoke(session,script.FindFunction(session,L"EnforceRenderSettings"),nullptr);
    const int requestedPercent=script.Read<int>(session,L"EyeRenderPercent");
    if (requestedPercent>=50 && requestedPercent<=100) eyeRenderPercent=static_cast<unsigned>(requestedPercent);
    EnsureEyeResolution();
    if (demo->failed) return;
    script.Write(session,L"NativeEyeRenderPercent",static_cast<int>(eyeRenderPercent));
    script.Write(session,L"NativeEyeWidth",static_cast<int>(adapter::ScaledEyeExtent(demo->backend.RecommendedWidth(),eyeRenderPercent)));
    script.Write(session,L"NativeEyeHeight",static_cast<int>(adapter::ScaledEyeExtent(demo->backend.RecommendedHeight(),eyeRenderPercent)));
    const bool fresh=demo->sampleTick && GetTickCount64()-demo->sampleTick<=250 &&
        demo->frame.state==xr::SessionState::Focused && demo->frame.actionsSynced &&
        demo->frame.headPoseValid && demo->frame.headPoseTracked;
    script.Write(session,L"NativeHeadTracked",int(fresh));
    if (!fresh) { CancelMenuPointer(); demo->sessionMenuInput.Reset(); demo->snapTurn.Reset(); return; }
    if (demo->sessionInputSample==demo->frame.poseSampleId) return;
    demo->sessionInputSample=demo->frame.poseSampleId;
    const auto& left=demo->frame.handLeft;
    const auto& right=demo->frame.handRight;
    const bool menuDown=(left.menuActive && left.menuPressed) || (right.menuActive && right.menuPressed);
    const bool chordActive=left.stickClickActive && right.stickClickActive && left.stickActive && right.stickActive &&
        left.aimPoseTracked && right.aimPoseTracked && left.triggerActive && right.triggerActive;
    const bool chord=chordActive && left.stickPressed && right.stickPressed && left.triggerAxis<.1f && right.triggerAxis<.1f &&
        std::abs(left.stickX)<.2f && std::abs(left.stickY)<.2f && std::abs(right.stickX)<.2f && std::abs(right.stickY)<.2f;
    const bool padHold=right.menuHoldActive && right.menuHoldPressed && right.triggerAxis<.1f;
    if (demo->sessionMenuInput.Update(fresh,left.menuActive || right.menuActive,menuDown,chordActive,chord,demo->frame.predictedDisplayTime,
            right.menuHoldActive,padHold)) {
        CancelMenuPointer(); demo->menu.Recenter(); script.Write(session,L"NativeToggleRequested",1);
        return;
    }
    if (demo->menuVisible) PumpMenuPointer();
}
std::int32_t HookControllerTick(void* controller,float delta,std::int32_t tickType) {
    RunDeferredGameWork();
    if (GameOwnsXr() && !PrepareOwnerAfterMovie()) {
        demo->gamepad.Cancel();
        return originalControllerTick(controller,delta,tickType);
    }
    delta=adapter::focus::ControllerDelta(controller,delta);
    adapter::timing::Scope timing(adapter::timing::Controller);
    adapter::AppliedHeadAim beforeTurn{};
    bool pivotTurn=false;
    if (demo && GetCurrentThreadId()==worldDrawThread.load(std::memory_order_acquire)) {
        pinned::LocalWorldSnapshot world{};
        if (LocalWorld(lastLocalPlayer,world) && reinterpret_cast<uintptr_t>(controller)==world.controller) {
            demo->script.Initialise(gameBase);
            const auto nextPawn=demo->script.Read<void*>(controller,L"Pawn");
            if (controller!=demo->controlledController || nextPawn!=demo->controlledPawn) {
                demo->renderPairLease={};
                CancelMenuPointer(); demo->menu.Reset(); demo->menuVisible=false; demo->hud.Reset();
                // A different controller belongs to a new world/session. Its
                // predecessor's script actors may already have been collected;
                // their Destroyed handlers own cleanup, so only forget them.
                if (demo->handsBridge && controller==demo->controlledController) {
                    demo->script.Write(demo->handsBridge,L"NativeHudMask",0);
                    demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"SuspendSpatialHUD"),nullptr);
                }
                demo->menuInput.Reset(); demo->menuCursorActive=false; demo->menuTarget=nullptr;
                demo->handsBridge=nullptr; demo->heldWeapon=nullptr; demo->handsValid=false;
                // Unpossession on death keeps the current head reference. A
                // new pawn or controller starts a new gameplay calibration.
                if (controller!=demo->controlledController || nextPawn) demo->headAim.Reset();
            }
            demo->controlledController=controller;
            demo->controlledPawn=nextPawn;
            if (networkRequested && handReplayRequested && demo->handsBridge) PumpNativeInput(delta);
        }
    }
    if (GameOwnsXr() && demo->ready && !demo->failed && !demo->failureRequested.load(std::memory_order_acquire)) {
        pinned::LocalWorldSnapshot world{};
        if (LocalWorld(lastLocalPlayer,world) && reinterpret_cast<uintptr_t>(controller)==world.controller) {
            demo->script.Initialise(gameBase);
            demo->controlledPawn=demo->script.Read<void*>(controller,L"Pawn");
            // GSA can restore desktop graphics after our isolated INI was
            // loaded. Correct/read back the VR settings before any Canvas
            // holds the backbuffer, then restore the runtime eye dimensions.
            if (MenuOwner()) {
                auto& script=demo->script;
                script.Invoke(MenuOwner(),script.FindFunction(MenuOwner(),L"EnforceRenderSettings"),nullptr);
            }
            EnsureEyeResolution();
            if (demo->failed) return originalControllerTick(controller,delta,tickType);
            // A completed eye pair may be older than the input deadline.
            // Release cached stock axes/buttons before dispatching this tick;
            // cancelling only afterward leaves one stale movement tick queued.
            const bool staleInput=!demo->sampleTick || GetTickCount64()-demo->sampleTick>250;
            if (staleInput) demo->gamepad.Cancel();
            PumpNativeInput(delta,staleInput);
            // Menus still need head/reference maintenance for their stereo
            // world backdrop, including recentering. PumpNativeInput already
            // leaves only the menu button active; room movement stays gated.
            pinned::NativeRotator current{};
            if (!demo->sampleTick || GetTickCount64()-demo->sampleTick>250 || !ReadRotation(controller,current)) {
                // A load hitch or diagnostic PNG readback can exceed 250 ms.
                // Neutralize stale input, but keep the calibrated body and
                // applied HMD deltas so the next sample cannot tilt/recenter
                // the world. Pawn/controller changes above explicitly reset.
                if (demo->headAim.Suspend()) Log("HeadAim suspended staleSample=1 referencePreserved=1");
                demo->gamepad.Cancel();
            } else {
                const auto setRotation=reinterpret_cast<pinned::ActorSetRotationFn>(gameBase+adapter::build::Rva(pinned::kActorSetRotationRva));
                const bool explicitRecenter=(MenuOwner() && demo->script.Read<int>(MenuOwner(),L"NativeRecenterRequested")) ||
                    (demo->handsBridge && demo->script.Read<int>(demo->handsBridge,L"NativeRecenterRequested"));
                if ((demo->headAim.SpaceChanged(demo->frame) || explicitRecenter) &&
                    demo->frame.headPoseValid && demo->frame.headPoseTracked && demo->frame.state==xr::SessionState::Focused) {
                    // Preserve virtual facing, discard the old HMD pitch and
                    // calibrate current physical height at the pawn's eye.
                    const pinned::NativeRotator level{0,current.yaw,0};
                    if (!setRotation(controller,&level) || !ReadRotation(controller,current)) {
                        demo->failed=true; demo->gamepad.Cancel();
                        return originalControllerTick(controller,delta,tickType);
                    }
                    demo->headAim.Reset();
                    demo->menu.Reset();
                    if (demo->handsBridge) demo->script.Write(demo->handsBridge,L"NativeRecenterRequested",0);
                    if (demo->session) demo->script.Write(demo->session,L"NativeRecenterRequested",0);
                    Log("RoomScale recentered epoch=%llu stage=%d",static_cast<unsigned long long>(demo->frame.referenceSpaceEpoch),int(demo->backend.Info().stageSpace));
                }
                adapter::HeadAimRequest request{};
                const auto status=demo->headAim.Prepare(world.controller,current,demo->frame,request);
                // Floor match needs absolute heights, so only a STAGE space;
                // the bridge publishes 0 for seated play. Its explicit seated
                // eye offset also works in LOCAL space and moves head/hands
                // through the same reference, without recapturing physical height.
                demo->headAim.SetFloorEye(demo->backend.Info().stageSpace && demo->handsBridge ?
                    demo->script.Read<float>(demo->handsBridge,L"NativeFloorEyeHeight") : 0.f,
                    demo->handsBridge ? demo->script.Read<float>(demo->handsBridge,L"NativeSeatedEyeOffset") : 0.f);
                if (status==adapter::HeadAimStatus::ReferenceEstablished) {
                    if (demo->handsBridge) demo->script.Write(demo->handsBridge,L"NativeCalibrationEpoch",
                        demo->script.Read<int>(demo->handsBridge,L"NativeCalibrationEpoch")+1);
                    // Spawn/respawn may retain the previous pawn's tracked
                    // pitch. Never calibrate that into the new body's gravity.
                    if (current.pitch || current.roll) {
                        const pinned::NativeRotator level{0,current.yaw,0};
                        if (!setRotation(controller,&level) || !ReadRotation(controller,current)) {
                            demo->headAim.Reset(); demo->failed=true; demo->gamepad.Cancel();
                            Log("HeadAim failed: neutral body rotation rejected");
                        }
                    }
                    Log("HeadAim reference sample=%llu controller=%p",static_cast<unsigned long long>(demo->frame.poseSampleId),controller);
                } else if (status==adapter::HeadAimStatus::RotationRequested) {
                    pinned::NativeRotator actual{};
                    if (!setRotation(controller,&request.rotation) || !ReadRotation(controller,actual) || !demo->headAim.Commit(request,actual)) {
                        demo->headAim.Reset(); demo->failed=true; demo->gamepad.Cancel();
                        Log("HeadAim failed: stock rotation update/readback rejected");
                    } else if (Interesting(request.poseSampleId)) Log("HeadAim applied sample=%llu pitch=%d yaw=%d priorFrameSample=1",
                        static_cast<unsigned long long>(request.poseSampleId),actual.pitch,actual.yaw);
                }
                if (!demo->menuVisible && !demo->failed && ReadRotation(controller,current) &&
                    demo->headAim.RenderState(world.controller,current,beforeTurn)) {
                    if (demo->handsBridge) {
                        const auto requested=adapter::RoomMovementRequest(beforeTurn,demo->frame,delta);
                        if (requested.LengthSq()>0) {
                            auto& script=demo->script;
                            script.Write(demo->handsBridge,L"RoomMoveRequested",requested);
                            script.Write(demo->handsBridge,L"RoomMoveAccepted",kf2vr::Vec3{});
                            script.Invoke(demo->handsBridge,script.FindFunction(demo->handsBridge,L"ApplyRoomMovement"),nullptr);
                            const auto accepted=script.Read<kf2vr::Vec3>(demo->handsBridge,L"RoomMoveAccepted");
                            demo->headAim.ConsumeRoomMovement(accepted,beforeTurn);
                            if (Interesting(++demo->roomMovementTicks)) Log("RoomScale move=%llu requested=%.3f,%.3f accepted=%.3f,%.3f",
                                static_cast<unsigned long long>(demo->roomMovementTicks),requested.x,requested.y,accepted.x,accepted.y);
                        }
                    }
                    pivotTurn=ReadRotation(controller,current) && demo->headAim.RenderState(world.controller,current,beforeTurn);
                }
            }
        } else if (world.controller==reinterpret_cast<uintptr_t>(controller) || !world.controller) {
            demo->headAim.Reset(); demo->gamepad.Cancel();
        }
    }
    if (GameOwnsXr() && demo->session && controller==demo->controlledController) {
        const bool allowed=pivotTurn && !demo->menuVisible && demo->sampleTick && GetTickCount64()-demo->sampleTick<=250 &&
            demo->frame.state==xr::SessionState::Focused && demo->script.Read<int>(demo->session,L"NativeSnapTurn");
        const int turn=demo->snapTurn.Update(demo->turnAxis,allowed,demo->script.Read<float>(demo->session,L"SnapTurnDegrees"));
        pinned::NativeRotator current{};
        if (turn && ReadRotation(controller,current)) {
            current.yaw+=turn;
            reinterpret_cast<pinned::ActorSetRotationFn>(gameBase+adapter::build::Rva(pinned::kActorSetRotationRva))(controller,&current);
        }
    }
    // Preserve the original simulation, input, recoil and camera update path.
    const auto result=[&] {
        adapter::timing::Scope simulation(adapter::timing::Simulation);
        return originalControllerTick(controller,delta,tickType);
    }();
    if (pivotTurn) {
        pinned::NativeRotator current{};
        adapter::AppliedHeadAim afterTurn{};
        if (ReadRotation(controller,current) &&
            demo->headAim.RenderState(reinterpret_cast<uintptr_t>(controller),current,afterTurn))
            demo->headAim.PivotTurn(demo->frame,beforeTurn,afterTurn);
    }
    return result;
}
void HookPortalRender(void* probe,void* renderer) {
    adapter::timing::Scope timing(adapter::timing::PortalCapture);
    portalCapture.Render(probe,renderer);
}
kf2vr::portal::CaptureMatrix* HookPortalClip(kf2vr::portal::CaptureMatrix* out,
    const kf2vr::portal::CaptureMatrix* projection,const kf2vr::portal::CapturePlane* plane) {
    return portalCapture.Clip(out,projection,plane);
}
void SubmitEye(void* canvas,void* family) {
    if (benchmarkFile && renderPassReadbackVerified && demo && demo->eyePass>=0 && demo->eyePass<2)
        demo->renderPasses[demo->eyePass]=adapter::ReadRenderPassSettings(gameBase);
    // Portal captures, when a pair is open, render inside this submission.
    adapter::timing::Scope world(adapter::timing::drilldownEnabled && demo ?
        (demo->eyePass==1?adapter::timing::RightScene:adapter::timing::LeftScene):adapter::timing::WorldScene);
    originalSubmit(canvas,family);
}
// Benchmarks render one fixed, level view with neutral controllers so headset,
// controller or desk movement cannot change the workload. Tracking, focus and
// visibility are still live and still invalidate the capture when lost.
void FreezeBenchmarkView(xr::FrameState& frame) {
    auto& fixed=demo->benchmarkView;
    if (!demo->benchmarkViewFrozen) {
        if (!frame.viewsValid || !frame.headPoseValid || !frame.headPoseTracked) return;
        const kf2vr::HeadInTracking level{kf2vr::Quat{},frame.head.pos};
        const auto rebase=[&](const auto& pose) { return pose.Then(frame.head.Inverse()).Then(level); };
        fixed=frame;
        fixed.head=level;
        fixed.eyeLeft.pose=rebase(frame.eyeLeft.pose);
        fixed.eyeRight.pose=rebase(frame.eyeRight.pose);
        // Same neutral hands as the offline hand fixture, placed from the level head.
        const auto place=[&](auto& hand,const kf2vr::Vec3& offset) {
            hand.grip.pos=level.pos+offset;hand.aim.pos=hand.grip.pos;hand.aim.rot={};
        };
        place(fixed.handLeft,{-.2f,-.25f,-.65f});
        place(fixed.handRight,{.2f,-.25f,-.25f});
        fixed.handLeft.grip.rot=kf2vr::Quat::FromAxisAngle({0,0,1},1.5707963f);
        fixed.handRight.grip.rot=kf2vr::Quat::FromAxisAngle({0,0,1},-1.5707963f);
        demo->benchmarkViewFrozen=true;
        Log("BenchmarkView frozen head=%.3f,%.3f,%.3f",level.pos.x,level.pos.y,level.pos.z);
    }
    frame.head=fixed.head;
    frame.eyeLeft.pose=fixed.eyeLeft.pose;frame.eyeRight.pose=fixed.eyeRight.pose;
    frame.eyeLeft.fov=fixed.eyeLeft.fov;frame.eyeRight.fov=fixed.eyeRight.fov;
    const auto hold=[](auto& live,const auto& still) {
        const bool valid=live.poseValid,tracked=live.poseTracked,aimValid=live.aimPoseValid,aimTracked=live.aimPoseTracked;
        live=still;
        live.poseValid=valid;live.poseTracked=tracked;live.aimPoseValid=aimValid;live.aimPoseTracked=aimTracked;
        live.triggerAxis=live.gripAxis=live.stickX=live.stickY=0;
        live.primaryPressed=live.secondaryPressed=live.stickPressed=live.menuPressed=false;
    };
    hold(frame.handLeft,fixed.handLeft);hold(frame.handRight,fixed.handRight);
}
bool BeginDemoFrame(xr::FrameState& frame) {
    adapter::timing::Scope timing(adapter::timing::XrBegin);
    if (!demo->backend.BeginFrame(frame)) return false;
    if (benchmarkFile) FreezeBenchmarkView(frame);
    return true;
}
void PrepareQuad(xr::FrameState& inner);
void HookSubmit(void* canvas,void* family) {
    adapter::timing::Scope timing(adapter::timing::SceneSetup);
    // The scene's own depth clears run wherever its draw executes; bracket them
    // in command order so a nested submission restores the outer state.
    struct DepthScope {
        DepthScope() { renderQueue.Enqueue([] {
            foregroundDepthStack.push_back(std::move(foregroundDepth)); foregroundDepth.Begin(false); }); }
        ~DepthScope() { renderQueue.Enqueue([] {
            foregroundDepth=std::move(foregroundDepthStack.back()); foregroundDepthStack.pop_back(); }); }
    } depthScope;
    const auto keepWorldDepth=[](bool keep) {
        keepWorldDepthRequested=keep;
        renderQueue.Enqueue([keep] { foregroundDepth.Begin(keep); });
    };
    const auto count=++families;
    if (Interesting(count)) Log("SubmitScene count=%llu canvas=%p family=%p caller_rva=%llx",count,canvas,family,
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress())-gameBase));
    // The UI-only menu pass owns no world view. Its two background eye passes
    // below use the same coherent XR frame as the anchored menu and beam.
    if (GameOwnsXr() && demo->menuFrame && demo->eyePass<0) {
        if (MenuOwner() && demo->script.Read<int>(MenuOwner(),L"NativeMenuRenderStage")==2 &&
            reinterpret_cast<uintptr_t>(_ReturnAddress())-gameBase==adapter::build::Rva(0x677831)) {
            demo->atlasReady=false;
            Log("SpatialMenu image refused unexpected world submission");
            return;
        }
        originalSubmit(canvas,family); return;
    }
    const bool localScene=demo && lastLocalFamily==family &&
        reinterpret_cast<uintptr_t>(_ReturnAddress())-gameBase==adapter::build::Rva(0x677831);
    bool presentationFinalized=false;
    // reuseLeft: the right eye of an accepted pair keeps the left eye's
    // placement. Nothing ticks between the eyes and FinishRenderPair has
    // proven the same pose sample, camera, hands and display time.
    const auto finalizePresentation=[&](bool reuseLeft=false) {
        if (presentationFinalized || !localScene || !demo->handsBridge || !LocalComfortActive()) return;
        presentationFinalized=true;
        if (reuseLeft) {
            keepWorldDepth(demo->script.Read<int>(demo->handsBridge,L"NativeKeepWorldDepth")!=0);
            return;
        }
        // Actor timers and skeletal evaluation can advance after SetPosition.
        // Stereo must acquire its current XR frame BEFORE this final placement:
        // placing here before BeginFrame gave the left eye the preceding hand
        // pose while the right eye and both cameras used the new one.
        // Independent presentation also owns empty hands and items held only
        // in the other hand. Legacy primary-weapon readiness cannot gate it.
        const bool independentHands=demo->script.Read<int>(demo->handsBridge,L"NativeIndependentHands")==1;
        if (demo->handsValid || independentHands) {
            const auto suppliedSample=handReplayRequested ? 0 : SupplyHands(demo->handsBridge);
            demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"PlaceWeapon"),nullptr);
            demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"UpdateSpatialHUD"),nullptr);
            // Script has hidden the spare magazine and published its pop scale
            // by now. Composed bones only survive to submission if they are
            // written after this final placement, never during the VM tick.
            ApplyReloadMeshPop(demo->script,demo->handsBridge,demo->heldWeapon);
            if (stereoRequested && Interesting(demo->frame.poseSampleId))
                Log("TrackedPresentation sample=%llu eye=%d suppliedSample=%llu xrPending=%d",
                    static_cast<unsigned long long>(demo->frame.poseSampleId),demo->eyePass,
                    static_cast<unsigned long long>(suppliedSample),demo->pending);
        }
        // Keep world depth even when input tracking is temporarily unavailable.
        keepWorldDepth(demo->script.Read<int>(demo->handsBridge,L"NativeKeepWorldDepth")!=0);
    };
    if (stereoRequested && demo && lastLocalFamily==family &&
        reinterpret_cast<uintptr_t>(_ReturnAddress())-gameBase==adapter::build::Rva(0x677831)) {
        lastLocalFamily=nullptr;
        const DWORD owner=demo->ownerThread.load(std::memory_order_acquire);
        if (owner && !GameOwnsXr()) {
            RequestThreadFailure("world scene submission");
        } else if (owner) {
            if (!PrepareOwnerAfterMovie()) {
                originalSubmit(canvas,family); return;
            }
            // All non-atomic DemoRuntime fields below are owner-thread-only.
            if (demo->failureRequested.load(std::memory_order_acquire)) demo->failed=true;
            if (demo->ready && !demo->failed) {
                pinned::LocalWorldSnapshot world{};
                const bool local=LocalWorld(lastLocalPlayer,world);
                if (!local) {
                    demo->renderPairLease={};
                    demo->gamepad.Cancel();
                    demo->stereo.ResetReference();
                    if (!networkRequested && (world.status==pinned::LocalWorldStatus::NetworkMode || world.status==pinned::LocalWorldStatus::NetworkDriver)) {
                        Log("Stereo refused: standalone world required mode=%u netDriver=%p",world.netMode,reinterpret_cast<void*>(world.netDriver));
                        demo->failed=true;
                    } else if (Interesting(count)) Log("Stereo waiting for local world status=%d",static_cast<int>(world.status));
                    finalizePresentation();
                    originalSubmit(canvas,family);
                    return;
                }
                std::string beginError;
                if (!threadedRender && demo->render.xrPending && demo->eyePass!=1 && !demo->menuFrame) {
                    Log("Stereo refused: previous frame did not reach Present");
                    demo->gamepad.Cancel();
                    demo->failed=true;
                } else if (demo->pending || AcquireFrame(beginError)) {
                    if (demo->eyePass!=1) { demo->sampleTick=GetTickCount64(); demo->pairPresented=false; }
                    demo->pending=true; demo->atlasReady=false;
                    std::string error;
                    const auto generation=demo->resizeGeneration.load();
                    adapter::AppliedHeadAim applied{};
                    pinned::NativeRotator rotation{};
                    bool aimReady=!demo->headAim.SpaceChanged(demo->frame) &&
                        ReadRotation(reinterpret_cast<void*>(world.controller),rotation);
                    if (aimReady) aimReady=demo->eyePass==1 ?
                        demo->headAim.FinishRenderPair(world.controller,rotation,demo->frame,demo->renderPairLease,applied) :
                        demo->headAim.BeginRenderPair(world.controller,rotation,demo->frame,
                            GetTickCount64()-demo->sampleTick,demo->renderPairLease,applied);
                    if (aimReady) {
                        adapter::BoundRoomView(applied,demo->frame,demo->leanMetres);
                        finalizePresentation(demo->eyePass==1 && demo->pairPresented && !perEyePresentation);
                        if (demo->eyePass!=1) demo->pairPresented=presentationFinalized;
                    }
                    if (demo->eyePass!=1) {
                        // Presentation only: neither CameraCache nor pawn/hand
                        // poses move. Capture once so a late right eye cannot
                        // receive a different utility offset from its left eye.
                        demo->renderWorldViewOffset={};
                        if (aimReady && demo->session &&
                            demo->script.Read<int>(demo->session,L"NativeConnection")==1 &&
                            demo->script.Read<int>(demo->session,L"NativeTravelPending")==0 &&
                            demo->script.Read<int>(demo->session,L"NativeShellActive")==0 &&
                            demo->script.Read<int>(demo->session,L"NativeSelfViewActive")==1) {
                            const auto offset=demo->script.Read<kf2vr::Vec3>(demo->session,L"NativeSelfViewOffset");
                            if (adapter::IsValidWorldViewOffset(offset)) demo->renderWorldViewOffset=offset;
                        } else if (aimReady && networkRequested && world.netMode==3 &&
                            world.controller==reinterpret_cast<uintptr_t>(demo->controlledController) &&
                            demo->script.Read<int>(demo->controlledController,L"NativeSelfViewActive")==1) {
                            const auto offset=demo->script.Read<kf2vr::Vec3>(
                                demo->controlledController,L"NativeSelfViewOffset");
                            if (adapter::IsValidWorldViewOffset(offset)) demo->renderWorldViewOffset=offset;
                        }
                    }
                    demo->stereo.SetSingleViewDiagnostic(!singlePass,demo->eyePass==1?1:0);
                    // DLSS: both eyes of a pair share one jitter phase.
                    if (dlss.Active()) {
                        if (demo->eyePass!=1) {
                            const unsigned output=ViewOutput(EyeOutputWidth());
                            dlssJitter=adapter::DlssJitterForPhase(++dlssPhase,
                                singlePass ? demo->width.load()/2 : demo->width.load(),output);
                        }
                        demo->stereo.SetJitter(dlssJitter.x,dlssJitter.y);
                    } else { dlssJitter={}; demo->stereo.SetJitter(0,0); }
                    if (demo->gpuTimingReady && demo->eyePass==0 && !demo->menuFrame && aimReady &&
                        demo->frame.shouldRender && demo->frame.viewsValid && demo->frame.poseSampleId%30==0) {
                        renderQueue.Enqueue([sample=demo->frame.poseSampleId,width=demo->width.load(),height=demo->height.load()] {
                            if (!demo->gpuTiming.Begin(demo->backend.Context())) return;
                            demo->gpuTimingSample=sample;demo->gpuTimingWidth=width;demo->gpuTimingHeight=height;
                        });
                    }
                    if (singlePass && singlePassOcclusion && !rightEyeLateState.load(std::memory_order_relaxed))
                        rightEyeLateState.store(adapter::AllocateRightEyeViewState(gameBase),std::memory_order_release);
                    quadFrame={};
                    demo->stereo.SetSharedOrigin(sharedDrawsEnabled);
                    xr::FrameState inner{};
                    if (QuadActive() && aimReady && demo->frame.shouldRender && demo->frame.viewsValid) PrepareQuad(inner);
                    if (aimReady && demo->frame.shouldRender && demo->frame.viewsValid &&
                        demo->stereo.SubmitStereoPair(family,demo->frame,SubmitEye,canvas,gameBase,error,&applied,
                            demo->renderWorldViewOffset,quadFrame.active ? &inner : nullptr)) {
                        // Resize can be reentrant inside engine submission. It
                        // already ended that frame; never revive its old atlas.
                        demo->atlasReady=demo->pending && generation==demo->resizeGeneration;
                        // The presentation lease can finish a slow pair, but
                        // cannot renew its captured controller sample as input.
                        if (demo->atlasReady && demo->sampleTick && GetTickCount64()-demo->sampleTick<=250)
                            demo->gamepad.SetFrame(demo->frame,static_cast<double>(demo->sampleTick)*.001);
                        else demo->gamepad.Cancel();
                        if (singleViewDiagnostic && Interesting(demo->frame.poseSampleId)) Log("StereoPair sample=%llu eyeCount=1 oneSubmit=1 atlasReady=%d",
                            static_cast<unsigned long long>(demo->frame.poseSampleId),demo->atlasReady);
                        return; // The engine already submitted once, even if resized.
                    }
                    demo->gamepad.Cancel();
                    if (!error.empty()) { Log("Stereo view fallback: %s",error.c_str()); demo->failed=true; }
                } else {
                    demo->gamepad.Cancel();
                    if (!beginError.empty()) {
                        Log("XR BeginFrame failed: %s",beginError.c_str()); demo->failed=true;
                    }
                }
            }
        }
    }
    finalizePresentation();
    originalSubmit(canvas,family);
}
// The headset atlas both eyes' finished images are copied into.
bool EnsureEyeAtlas(const D3D11_TEXTURE2D_DESC& sourceDesc,unsigned eyeWidth,unsigned eyeHeight,DXGI_FORMAT storageFormat,DXGI_FORMAT viewFormat) {
    D3D11_TEXTURE2D_DESC atlasDesc{};
    if (demo->eyeAtlas) demo->eyeAtlas->GetDesc(&atlasDesc);
    if (demo->eyeAtlas && demo->eyeAtlasView && atlasDesc.Width==eyeWidth*2 && atlasDesc.Height==eyeHeight && atlasDesc.Format==storageFormat)
        return true;
    atlasDesc=sourceDesc; atlasDesc.Width=eyeWidth*2; atlasDesc.Height=eyeHeight; atlasDesc.MipLevels=1; atlasDesc.ArraySize=1;
    atlasDesc.Format=storageFormat; atlasDesc.SampleDesc={1,0};
    atlasDesc.Usage=D3D11_USAGE_DEFAULT; atlasDesc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    atlasDesc.CPUAccessFlags=0; atlasDesc.MiscFlags=0;
    ComPtr<ID3D11Texture2D> atlas;
    ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(demo->backend.Device()->CreateTexture2D(&atlasDesc,nullptr,&atlas))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format=viewFormat; srv.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D; srv.Texture2D.MipLevels=1;
    if (FAILED(demo->backend.Device()->CreateShaderResourceView(atlas.Get(),&srv,&view))) return false;
    demo->eyeAtlasView=view;
    demo->eyeAtlas=atlas;
    return true;
}
bool SnapshotEye(unsigned eye,const adapter::DlssEyeInput& dlssInput={},unsigned dlssWidth=0,unsigned dlssHeight=0,
                 unsigned sourceX=0,unsigned sourceWidth=0,ID3D11Texture2D* eyeDepth=nullptr) {
    adapter::timing::Scope timing(adapter::timing::EyeCopy);
    if (!demo->ready) return false; // Queued before a stop that released the device.
    auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
    ComPtr<ID3D11Texture2D> source;
    if (!swapchain || FAILED(swapchain->GetBuffer(0,IID_PPV_ARGS(&source)))) return false;
    D3D11_TEXTURE2D_DESC sourceDesc{}; source->GetDesc(&sourceDesc);
    if (eye>1 || sourceDesc.SampleDesc.Count!=1 || !sourceDesc.Width || !sourceDesc.Height || sourceDesc.Width>8192) return false;
    // A sequential eye pass fills the target; a single-pass pair holds both eyes.
    if (!sourceWidth) { sourceX=0; sourceWidth=sourceDesc.Width; }
    if (sourceX>sourceDesc.Width || sourceWidth>sourceDesc.Width-sourceX) return false;
    const D3D11_BOX sourceBox{sourceX,0,0,sourceX+sourceWidth,sourceDesc.Height,1};
    // Own a shader-readable atlas so XR can sample the two completed copies
    // directly. The pixels retain the existing display-encoded sRGB policy;
    // typeless storage permits the explicit sRGB view without another copy.
    DXGI_FORMAT storageFormat=DXGI_FORMAT_UNKNOWN, viewFormat=DXGI_FORMAT_UNKNOWN;
    switch (sourceDesc.Format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        storageFormat=DXGI_FORMAT_R8G8B8A8_TYPELESS; viewFormat=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        storageFormat=DXGI_FORMAT_B8G8R8A8_TYPELESS; viewFormat=DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; break;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        storageFormat=DXGI_FORMAT_B8G8R8X8_TYPELESS; viewFormat=DXGI_FORMAT_B8G8R8X8_UNORM_SRGB; break;
    default: return false;
    }
    // DLSS writes each eye at the output size; otherwise the eye is copied as rendered.
    ID3D11Texture2D* depth=eyeDepth ? eyeDepth : demo->render.sceneDepth.Get();
    const bool upscale=dlssInput.valid && dlssWidth && dlssHeight && dlss.Active() && depth &&
        dlssWidth<=8192 && dlssHeight<=8192;
    if (dlssInput.valid && dlss.Active() && !depth && Interesting(++dlssSkips))
        Log("DLSS skipped=%llu: scene depth target not observed",static_cast<unsigned long long>(dlssSkips));
    const unsigned eyeWidth=upscale ? dlssWidth : sourceWidth, eyeHeight=upscale ? dlssHeight : sourceDesc.Height;
    if (!EnsureEyeAtlas(sourceDesc,eyeWidth,eyeHeight,storageFormat,viewFormat)) return false;
    if (upscale) {
        auto& output=demo->render.dlssOutput[eye];
        D3D11_TEXTURE2D_DESC outputDesc{};
        if (output) output->GetDesc(&outputDesc);
        DXGI_FORMAT unorm=storageFormat==DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        if (storageFormat==DXGI_FORMAT_B8G8R8X8_TYPELESS) unorm=DXGI_FORMAT_UNKNOWN; // No typed UAV store.
        if (unorm!=DXGI_FORMAT_UNKNOWN && (!output || outputDesc.Width!=dlssWidth || outputDesc.Height!=dlssHeight || outputDesc.Format!=unorm)) {
            outputDesc={}; outputDesc.Width=dlssWidth; outputDesc.Height=dlssHeight; outputDesc.MipLevels=1; outputDesc.ArraySize=1;
            outputDesc.Format=unorm; outputDesc.SampleDesc={1,0}; outputDesc.Usage=D3D11_USAGE_DEFAULT;
            outputDesc.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
            output.Reset();
            if (FAILED(demo->backend.Device()->CreateTexture2D(&outputDesc,nullptr,&output))) output.Reset();
        }
        std::string error;
        if (unorm==DXGI_FORMAT_UNKNOWN) error="eye image format has no DLSS output format";
        else if (!output) error="DLSS output texture could not be created";
        if (error.empty() && dlss.Evaluate(demo->backend.Device(),demo->backend.Context(),eye,source.Get(),
                depth,output.Get(),dlssInput,error)) {
            demo->backend.Context()->CopySubresourceRegion(demo->eyeAtlas.Get(),0,eye*dlssWidth,0,0,output.Get(),0,nullptr);
            if (eye==1 && Interesting(++dlssFrames))
                Log("DLSS frames=%llu mode=%s render=%ux%u output=%ux%u jitter=%.3f,%.3f",static_cast<unsigned long long>(dlssFrames),
                    adapter::DlssModeName(dlss.Mode()),dlssInput.renderWidth,dlssInput.renderHeight,dlssWidth,dlssHeight,
                    dlssInput.jitter.x,dlssInput.jitter.y);
            return SUCCEEDED(demo->backend.Device()->GetDeviceRemovedReason());
        }
        if (Interesting(++dlssFailures)) Log("DLSS evaluate failed=%llu active=%d: %s",static_cast<unsigned long long>(dlssFailures),
            dlss.Active()?1:0,error.c_str());
        // This eye still needs an image: show it as rendered in the output-size
        // atlas (top-left); the game thread returns to ordinary sizing if DLSS failed.
        if (sourceWidth>dlssWidth || sourceDesc.Height>dlssHeight) return false;
        demo->backend.Context()->CopySubresourceRegion(demo->eyeAtlas.Get(),0,eye*dlssWidth,0,0,source.Get(),0,&sourceBox);
        return SUCCEEDED(demo->backend.Device()->GetDeviceRemovedReason());
    }
    demo->backend.Context()->CopySubresourceRegion(demo->eyeAtlas.Get(),0,eye*sourceWidth,0,0,source.Get(),0,&sourceBox);
    return SUCCEEDED(demo->backend.Device()->GetDeviceRemovedReason());
}
// The copy follows the eye's own draw commands; Present checks the result.
void QueueEyeSnapshot(unsigned eye) {
    // DLSS input is this eye's own submission: unjittered matrices, the pair's
    // jitter and the rendered rectangle, captured on the game thread.
    adapter::DlssEyeInput input;
    unsigned outputWidth=0,outputHeight=0;
    const auto& rect=demo->stereo.LastAtlas().left;
    if (dlss.Active() && demo->stereo.LastSubmittedValid() && rect.x==0 && rect.y==0 && rect.width && rect.height) {
        input.view=demo->stereo.LastSubmitted().view;
        input.projection=demo->stereo.LastSubmitted().projection;
        input.jitter=dlssJitter;
        input.renderWidth=rect.width; input.renderHeight=rect.height;
        input.valid=true;
        outputWidth=adapter::ScaledEyeExtent(demo->backend.RecommendedWidth(),eyeRenderPercent);
        outputHeight=adapter::ScaledEyeExtent(demo->backend.RecommendedHeight(),eyeRenderPercent);
    }
    renderQueue.Enqueue([eye,input,outputWidth,outputHeight] {
        demo->render.eyeCopied[eye]=SnapshotEye(eye,input,outputWidth,outputHeight);
        if (!demo->render.eyeCopied[eye]) Log("Eye snapshot failed: %s",eye?"right":"left");
    });
}
// Single-pass split submission: each eye's renderer starts its own foreground
// depth preservation and leaves its depth behind for DLSS, because the next
// eye's renderer clears the shared depth target.
void CopyEyeDepth(unsigned eye) {
    auto& depth=demo->render.sceneDepth;
    if (!demo->ready || !depth || eye>1) return;
    D3D11_TEXTURE2D_DESC d{}; depth->GetDesc(&d);
    auto& copy=demo->render.eyeDepth[eye];
    D3D11_TEXTURE2D_DESC c{}; if (copy) copy->GetDesc(&c);
    if (!copy || c.Width!=d.Width || c.Height!=d.Height || c.Format!=d.Format) {
        c=d; c.BindFlags=D3D11_BIND_SHADER_RESOURCE; c.CPUAccessFlags=0; c.MiscFlags=0; c.Usage=D3D11_USAGE_DEFAULT;
        if (d.Format==DXGI_FORMAT_D24_UNORM_S8_UINT) c.Format=DXGI_FORMAT_R24G8_TYPELESS;
        copy.Reset();
        if (FAILED(demo->backend.Device()->CreateTexture2D(&c,nullptr,&copy))) { copy.Reset(); return; }
    }
    demo->backend.Context()->CopyResource(copy.Get(),depth.Get());
}
void SplitBeforeEye(unsigned eye) {
    if (eye==1) renderQueue.Enqueue([keep=keepWorldDepthRequested] { foregroundDepth.Begin(keep); });
}
void SplitAfterEye(unsigned eye) {
    if (dlss.Active()) renderQueue.Enqueue([eye] { CopyEyeDepth(eye); });
}
// Game thread: where each eye looks in its own tangents this frame, through
// the blink policy: raw (held) and smoothed. Safe to ask twice in one frame.
struct PairGaze { bool rawValid=false, smoothValid=false; adapter::foveation::EyeGaze raw[2]{}, smooth[2]{}; };
adapter::foveation::EyeField FieldOf(const xr::FovRadians& a) {
    return {std::tan(a.angleLeft),std::tan(a.angleRight),std::tan(a.angleUp),std::tan(a.angleDown)};
}
PairGaze UpdatePairGaze(const xr::FrameState& f) {
    PairGaze out;
    const bool posed=f.headPoseValid && f.eyeLeft.poseValid && f.eyeRight.poseValid;
    adapter::foveation::EyeGaze sample{};
    const bool sampled=f.gazeValid && posed &&
        adapter::foveation::DirectionToTangents(f.gazeInHead.x,f.gazeInHead.y,f.gazeInHead.z,sample);
    const auto policy=adapter::foveation::UpdatePolicy(gazePolicy,gazePolicyConfig,sampled,sample.tx,sample.ty,
        static_cast<double>(GetTickCount64()));
    const kf2vr::Quat eyeRot[2]{f.eyeLeft.pose.rot,f.eyeRight.pose.rot};
    // A head-frame tangent point into one eye's own tangents.
    const auto intoEye=[&](adapter::foveation::EyeGaze g, int e, adapter::foveation::EyeGaze& eye) {
        const float n=1.f/std::sqrt(g.tx*g.tx+g.ty*g.ty+1.f);
        const kf2vr::Vec3 inTracking=f.head.rot.Rotate(kf2vr::Vec3{g.tx*n,g.ty*n,-n});
        const kf2vr::Vec3 d=eyeRot[e].Conjugate().Rotate(inTracking);
        return adapter::foveation::DirectionToTangents(d.x,d.y,d.z,eye);
    };
    out.rawValid=posed && policy.rawValid && intoEye(policy.raw,0,out.raw[0]) && intoEye(policy.raw,1,out.raw[1]);
    out.smoothValid=posed && policy.smoothValid && intoEye(policy.smooth,0,out.smooth[0]) && intoEye(policy.smooth,1,out.smooth[1]);
    return out;
}
// Render thread: one finished quad view, from its rectangle of the game's
// target into its own texture (through DLSS when on).
bool QuadStore(adapter::QuadViews::Layer layer,unsigned eye,const adapter::DlssEyeInput& input,unsigned viewWidth,unsigned viewHeight,
               const adapter::EyeRect& from) {
    if (!demo->ready) return false;
    auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
    ComPtr<ID3D11Texture2D> source;
    if (!swapchain || FAILED(swapchain->GetBuffer(0,IID_PPV_ARGS(&source)))) return false;
    D3D11_TEXTURE2D_DESC d{}; source->GetDesc(&d);
    if (d.SampleDesc.Count!=1 || !from.width || !from.height || from.x+from.width>d.Width || from.y+from.height>d.Height) return false;
    DXGI_FORMAT unorm=DXGI_FORMAT_UNKNOWN;
    switch (d.Format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: unorm=DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: unorm=DXGI_FORMAT_B8G8R8A8_UNORM; break;
    default: QuadFail("the eye image format is not supported"); return false;
    }
    std::string error;
    auto* depth=demo->render.sceneDepth.Get();
    if (input.valid && dlss.Active() && depth) {
        auto* target=quadViews.Target(demo->backend.Device(),layer,eye,viewWidth,viewHeight,unorm,error);
        if (target && dlss.Evaluate(demo->backend.Device(),demo->backend.Context(),layer*2u+eye,source.Get(),depth,target,input,error)) {
            quadViews.MarkReady(layer,eye);
            return true;
        }
        if (Interesting(++dlssFailures)) Log("DLSS quad view evaluate failed=%llu active=%d: %s",
            static_cast<unsigned long long>(dlssFailures),dlss.Active()?1:0,error.c_str());
        error.clear();
    }
    auto* target=quadViews.Target(demo->backend.Device(),layer,eye,from.width,from.height,unorm,error);
    if (!target) { QuadFail(error); return false; }
    const D3D11_BOX box{from.x,from.y,0,from.x+from.width,from.y+from.height,1};
    demo->backend.Context()->CopySubresourceRegion(target,0,0,0,0,source.Get(),0,&box);
    quadViews.MarkReady(layer,eye);
    return true;
}
// Render thread: the eye's two views blended into its half of the headset atlas.
bool QuadFinish(unsigned eye,const QuadFrame& frame) {
    if (!demo->ready) return false;
    std::string error;
    auto* image=quadViews.Compose(demo->backend.Device(),demo->backend.Context(),eye,
        frame.window[eye],frame.outputWidth,frame.outputHeight,
        quadFeather,error);
    if (!image) { QuadFail(error); return false; }
    D3D11_TEXTURE2D_DESC d{}; image->GetDesc(&d);
    const bool rgba=d.Format==DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!EnsureEyeAtlas(d,frame.outputWidth,frame.outputHeight,rgba ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_B8G8R8A8_TYPELESS,
            rgba ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) { QuadFail("the headset atlas could not be made"); return false; }
    demo->backend.Context()->CopySubresourceRegion(demo->eyeAtlas.Get(),0,eye*frame.outputWidth,0,0,image,0,nullptr);
    if (eye==1) quadComposed.fetch_add(1);
    return SUCCEEDED(demo->backend.Device()->GetDeviceRemovedReason());
}
// Game thread: the DLSS inputs of the two eyes just submitted, or of their
// inner views.
std::array<adapter::DlssEyeInput,2> PairDlssInputs(bool inner=false) {
    std::array<adapter::DlssEyeInput,2> inputs{};
    const auto& atlas=inner ? demo->stereo.LastInnerAtlas() : demo->stereo.LastAtlas();
    const auto& views=inner ? demo->stereo.LastInner() : demo->stereo.LastPair();
    const unsigned eyeWidth=atlas.left.width;
    if (dlss.Active() && (inner ? demo->stereo.LastInnerValid() : demo->stereo.LastPairValid()) && atlas.left.x==0 && eyeWidth &&
        atlas.right.x==eyeWidth && atlas.right.y==atlas.left.y && atlas.right.width==eyeWidth && atlas.left.height) {
        for (unsigned eye=0;eye<2;++eye) {
            auto& input=inputs[eye];
            input.view=views[eye].view;
            input.projection=views[eye].projection;
            input.jitter=dlssJitter;
            input.renderX=eye*eyeWidth; input.renderY=atlas.left.y; input.renderWidth=eyeWidth; input.renderHeight=atlas.left.height;
            input.valid=true;
        }
    }
    return inputs;
}
// Game thread, before the submission: place each eye's window on its gaze.
// inner: this frame with each eye's field narrowed to its window.
void PrepareQuad(xr::FrameState& inner) {
    quadFrame.outputWidth=EyeOutputWidth(); quadFrame.outputHeight=EyeOutputHeight();
    const unsigned viewWidth=ViewOutput(quadFrame.outputWidth), viewHeight=ViewOutput(quadFrame.outputHeight);
    unsigned renderWidth=viewWidth, renderHeight=viewHeight;
    if (dlss.Active()) { renderWidth=adapter::DlssRenderExtent(renderWidth,dlss.Mode()); renderHeight=adapter::DlssRenderExtent(renderHeight,dlss.Mode()); }
    // The target still has another size (first frame, a failed resize): draw as usual.
    if (demo->width.load()!=renderWidth*2 || demo->height.load()!=renderHeight*2) return;
    for (auto& state:innerLateStates) {
        if (!state.load(std::memory_order_relaxed)) state.store(adapter::AllocateViewState(gameBase),std::memory_order_release);
        if (!state.load(std::memory_order_relaxed)) { QuadFail("no view state for the inner views"); return; }
    }
    const auto gaze=UpdatePairGaze(demo->frame);
    inner=demo->frame;
    xr::FovRadians* fovs[2]{&inner.eyeLeft.fov,&inner.eyeRight.fov};
    for (int eye=0;eye<2;++eye) {
        const auto field=FieldOf(*fovs[eye]);
        const auto look=adapter::foveation::ClampToField(gaze.smoothValid ? gaze.smooth[eye] : adapter::foveation::EyeGaze{},field);
        float px=0,py=0;
        adapter::foveation::TangentsToPixel(look,{0,0,quadFrame.outputWidth,quadFrame.outputHeight},field,px,py);
        const auto place=adapter::foveation::PlaceCrop(quadPlace[eye],quadFrame.outputWidth,quadFrame.outputHeight,viewWidth,viewHeight,px,py,16,1.f);
        quadFrame.window[eye]={place.ox,place.oy,viewWidth,viewHeight};
        const auto part=adapter::foveation::WindowField(field,place.ox,place.oy,viewWidth,viewHeight,quadFrame.outputWidth,quadFrame.outputHeight);
        fovs[eye]->angleLeft=std::atan(part.tanLeft); fovs[eye]->angleRight=std::atan(part.tanRight);
        fovs[eye]->angleUp=std::atan(part.tanUp); fovs[eye]->angleDown=std::atan(part.tanDown);
    }
    quadFrame.active=true;
    const auto count=quadFrames.fetch_add(1)+1;
    if (Interesting(count) || count%2700==0) Log("QuadViews frames=%llu submits=1 composed=%llu innerHiddenByOuter=%llu view=%ux%u render=%ux%u output=%ux%u window=%d,%d/%d,%d gaze=%d",
        static_cast<unsigned long long>(count),static_cast<unsigned long long>(quadComposed.load()),static_cast<unsigned long long>(quadHidden.load()),
        viewWidth,viewHeight,renderWidth,renderHeight,quadFrame.outputWidth,quadFrame.outputHeight,
        quadFrame.window[0].x,quadFrame.window[0].y,quadFrame.window[1].x,quadFrame.window[1].y,gaze.smoothValid ? 1 : 0);
}
// Game thread, per single-pass pair: each eye's rect and field in the pair's
// target, and where that eye looks. The gaze comes in the head's frame; each
// eye's own orientation (the runtime may cant the eyes) turns it into that
// eye's tangents, the same tangents its projection was built from.
void PublishGazeVrs() {
    dlssGazeValid=false;
    if (!(gazeVrs.Enabled() || eyeMask.Enabled() || dlss.Fovea()) || !demo->stereo.LastPairValid()) return;
    const auto& atlas=demo->stereo.LastAtlas();
    const auto& f=demo->frame;
    if (!f.viewsValid || !atlas.left.width || !atlas.left.height) return;
    adapter::foveation::Eye eyes[2];
    eyes[0].rect={atlas.left.x,atlas.left.y,atlas.left.width,atlas.left.height};
    eyes[1].rect={atlas.right.x,atlas.right.y,atlas.right.width,atlas.right.height};
    eyes[0].field=FieldOf(f.eyeLeft.fov);
    eyes[1].field=FieldOf(f.eyeRight.fov);
    const PairGaze look=UpdatePairGaze(f);
    const bool gaze=look.rawValid;
    if (gaze) for (int e=0;e<2;++e) eyes[e].gaze=look.raw[e];
    // The foveated DLSS crop's centre, in each eye's render pixels.
    if (look.smoothValid) {
        for (int e=0;e<2;++e) {
            const auto g=adapter::foveation::ClampToField(look.smooth[e],eyes[e].field);
            const adapter::foveation::EyeRect local{0,0,eyes[e].rect.width,eyes[e].rect.height};
            adapter::foveation::TangentsToPixel(g,local,eyes[e].field,dlssGazePixel[e][0],dlssGazePixel[e][1]);
        }
        dlssGazeValid=true;
    }
    // The spatial HUD's panels are drawn in the scene: each eye's view of
    // each panel (its bounds, a tenth wider) keeps every pixel.
    adapter::foveation::PixelRect fine[adapter::GazeVrs::kMaxFine];
    unsigned fineCount=0;
    if (f.eyeLeft.poseValid && f.eyeRight.poseValid && !demo->menuVisible) {
        struct EyePose { kf2vr::Vec3 pos; kf2vr::Quat rot; } const eyePose[2]{{f.eyeLeft.pose.pos,f.eyeLeft.pose.rot},{f.eyeRight.pose.pos,f.eyeRight.pose.rot}};
        for (const auto& panel:demo->hud.Panels()) {
            if (!panel.valid || !(panel.width>0) || !(panel.height>0)) continue;
            const float hw=panel.width*.55f, hh=panel.height*.55f;
            const kf2vr::Vec3 corners[4]{{-hw,-hh,0},{hw,-hh,0},{-hw,hh,0},{hw,hh,0}};
            for (int e=0;e<2 && fineCount<adapter::GazeVrs::kMaxFine;++e) {
                float minX=1e9f,minY=1e9f,maxX=-1e9f,maxY=-1e9f;
                bool ahead=true;
                for (const auto& c:corners) {
                    const kf2vr::Vec3 world=panel.center+panel.rotation.Rotate(c);
                    const kf2vr::Vec3 d=eyePose[e].rot.Conjugate().Rotate(world-eyePose[e].pos);
                    adapter::foveation::EyeGaze t{};
                    if (!adapter::foveation::DirectionToTangents(d.x,d.y,d.z,t)) { ahead=false; break; }
                    float px=0,py=0;
                    adapter::foveation::TangentsToPixel(t,eyes[e].rect,eyes[e].field,px,py);
                    minX=std::min(minX,px); maxX=std::max(maxX,px); minY=std::min(minY,py); maxY=std::max(maxY,py);
                }
                if (!ahead) continue;
                const auto& r=eyes[e].rect;
                const float x0=std::max(minX,static_cast<float>(r.x)), x1=std::min(maxX,static_cast<float>(r.x+r.width));
                const float y0=std::max(minY,static_cast<float>(r.y)), y1=std::min(maxY,static_cast<float>(r.y+r.height));
                if (x1>x0 && y1>y0) fine[fineCount++]={x0,y0,x1,y1};
            }
        }
    }
    const unsigned atlasWidth=atlas.right.x+atlas.right.width, atlasHeight=atlas.left.y+atlas.left.height;
    // The lens's own mesh, asked for a few times (the runtime may not have it
    // at the first frame); none: the made-up round lens.
    if (eyeMask.Enabled()) {
        const ULONGLONG now=GetTickCount64();
        if (eyeMaskMeshes[0].empty() && eyeMaskQueries<5 && now>=nextEyeMaskQuery) {
            nextEyeMaskQuery=now+3000;
            ++eyeMaskQueries;
            std::vector<float> mesh[2];
            const bool asked=demo->backend.VisibilityMask(0,mesh[0]) && demo->backend.VisibilityMask(1,mesh[1]);
            Log("EyeMask runtime mesh query=%u extension=%d answered=%d triangles=%zu/%zu",eyeMaskQueries,
                demo->backend.Info().visibilityMaskExtension ? 1 : 0,asked ? 1 : 0,mesh[0].size()/6,mesh[1].size()/6);
            if (asked && !mesh[0].empty() && !mesh[1].empty()) { eyeMaskMeshes[0]=mesh[0]; eyeMaskMeshes[1]=mesh[1]; }
        }
        eyeMask.Publish(eyes,eyeMaskMeshes,atlasWidth,atlasHeight);
        if (gazeVrs.Enabled()) gazeVrs.SetHidden(eyeMask.HiddenRects(),eyeMask.HiddenGeneration());
    }
    if (gazeVrs.Enabled()) gazeVrs.Publish(eyes,gaze,atlasWidth,atlasHeight,fine,fineCount);
    if (++gazeVrsPairs==90 || gazeVrsPairs%2700==0) {
        if (gazeVrs.Enabled()) Log("%s",gazeVrs.Summary().c_str());
        if (eyeMask.Enabled()) Log("%s",eyeMask.Summary().c_str());
        if (dlss.Fovea()) Log("%s gaze=%d",dlss.FoveaSummary().c_str(),dlssGazeValid ? 1 : 0);
    }
}
// Single-pass stereo: both eyes from one submission, side by side.
void QueuePairSnapshot() {
    PublishGazeVrs();
    auto inputs=PairDlssInputs();
    unsigned outputWidth=0,outputHeight=0;
    const unsigned eyeWidth=demo->stereo.LastAtlas().left.width;
    if (inputs[0].valid) {
        for (unsigned eye=0;eye<2;++eye) {
            inputs[eye].gazeValid=dlssGazeValid;
            inputs[eye].gazeX=dlssGazePixel[eye][0]; inputs[eye].gazeY=dlssGazePixel[eye][1];
        }
        outputWidth=EyeOutputWidth();
        outputHeight=EyeOutputHeight();
    }
    QuadFrame quad=quadFrame;
    quad.active=quad.active && demo->stereo.LastInnerValid();
    const auto innerInputs=PairDlssInputs(true);
    const auto outerRects=demo->stereo.LastAtlas(), innerRects=demo->stereo.LastInnerAtlas();
    renderQueue.Enqueue([inputs,innerInputs,outerRects,innerRects,outputWidth,outputHeight,eyeWidth,quad] {
        for (unsigned eye=0;eye<2;++eye) {
            if (quad.active) {
                const auto& w=quad.window[eye];
                demo->render.eyeCopied[eye]=
                    QuadStore(adapter::QuadViews::Inner,eye,innerInputs[eye],w.width,w.height,eye ? innerRects.right : innerRects.left) &&
                    QuadStore(adapter::QuadViews::Outer,eye,inputs[eye],w.width,w.height,eye ? outerRects.right : outerRects.left) &&
                    QuadFinish(eye,quad);
                if (!demo->render.eyeCopied[eye]) Log("Quad views eye snapshot failed: %s",eye?"right":"left");
                continue;
            }
            demo->render.eyeCopied[eye]=SnapshotEye(eye,inputs[eye],outputWidth,outputHeight,eye*eyeWidth,eyeWidth,
                demo->render.eyeDepth[eye].Get());
            if (!demo->render.eyeCopied[eye]) Log("Single-pass eye snapshot failed: %s",eye?"right":"left");
        }
        // Diagnostic: the raw two-eye target and the headset atlas, every 10 s.
        if (eyeCaptureEnabled && eyeCaptures<12 && GetTickCount64()>=nextEyeCapture && demo->ready) {
            nextEyeCapture=GetTickCount64()+10000;
            ++eyeCaptures;
            auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
            ComPtr<ID3D11Texture2D> raw;
            std::string error;
            wchar_t name[64]{};
            if (swapchain && SUCCEEDED(swapchain->GetBuffer(0,IID_PPV_ARGS(&raw)))) {
                swprintf_s(name,L"eyes-%02u-raw.png",eyeCaptures);
                if (!adapter::CaptureTexturePng(demo->backend.Device(),demo->backend.Context(),raw.Get(),
                        eyeCaptureDirectory+name,error)) Log("Eye capture failed: %s",error.c_str());
            }
            if (demo->eyeAtlas) {
                swprintf_s(name,L"eyes-%02u-headset.png",eyeCaptures);
                if (!adapter::CaptureTexturePng(demo->backend.Device(),demo->backend.Context(),demo->eyeAtlas.Get(),
                        eyeCaptureDirectory+name,error)) Log("Eye capture failed: %s",error.c_str());
            }
            Log("Eye capture=%u saved",eyeCaptures);
        }
    });
}
// Hand this frame's game-side state to Present, behind every draw it describes.
void QueueFramePacket(bool needsEyes) {
    FramePacket packet;
    packet.frame=demo->frame;
    packet.atlasReady=demo->atlasReady;
    packet.menuFrame=demo->menuFrame; packet.menuBackdrop=demo->menuBackdrop; packet.needsEyes=needsEyes;
    packet.menuPanel=demo->menu.Panel(); packet.menuPointer=demo->menu.Pointer();
    packet.renderPasses=demo->renderPasses;
    auto& script=demo->script;
    auto& effects=packet.effects;
    if (packet.atlasReady && demo->session && !demo->menuFrame) {
        effects.puke=script.Read<float>(demo->session,L"NativePukeFX");
        effects.fire=script.Read<float>(demo->session,L"NativeFireFX");
        effects.damage=script.Read<float>(demo->session,L"NativeDamageFX");
        effects.blood=script.Read<float>(demo->session,L"NativeBloodFX");
        effects.heal=script.Read<float>(demo->session,L"NativeHealFX");
        effects.energy=script.Read<float>(demo->session,L"NativeEnergyFX");
        effects.rage=script.Read<float>(demo->session,L"NativeRageFX");
        effects.flash=script.Read<float>(demo->session,L"NativeFlashFX");
        effects.blink=script.Read<float>(demo->session,L"NativeBlinkFX");
        effects.nightVision=float(script.Read<int>(demo->session,L"NativeNightVision"));
    }
    if (packet.atlasReady && demo->handsBridge && !demo->menuFrame)
        effects.focus=script.Read<float>(demo->handsBridge,L"NativeFocusFX");
    if (benchmarkFile) {
        packet.benchmarkPhase=demo->handsBridge?script.Read<int>(demo->handsBridge,L"NativeBenchmarkPhase"):0;
        packet.pawnLocation=script.Read<kf2vr::Vec3>(demo->controlledPawn,L"Location");
    }
    demo->pending=false;
    renderQueue.Enqueue([packet] {
        auto& render=demo->render;
        render.packet=packet;
        render.packet.atlasReady=packet.atlasReady && !render.fault &&
            (!packet.needsEyes || (render.eyeCopied[0] && render.eyeCopied[1]));
        render.eyeCopied={}; render.fault=false;
    });
}
struct GameMenuRenderSink final : adapter::MenuRenderSink {
    void* client;
    void* viewport;
    void* canvas;
    void* bridge;
    std::uint64_t generation;
    unsigned worldEyes=0;
    bool drewViewport=false,imageDrawn=false,restored=false;
    GameMenuRenderSink(void* c,void* v,void* drawCanvas) : client(c),viewport(v),canvas(drawCanvas),
        bridge(MenuOwner()),generation(demo->resizeGeneration) {}
    bool Stage(const wchar_t* function,int expected) {
        return bridge && demo->script.Invoke(bridge,demo->script.FindFunction(bridge,function),nullptr) &&
            demo->script.Read<int>(bridge,L"NativeMenuRenderStage")==expected;
    }
    bool BeginWorld() override {
        demo->renderPairLease={};
        return Stage(L"BeginMenuWorldRender",1);
    }
    bool WorldEye(unsigned eye) override {
        // Single-pass stereo draws both backdrop eyes in the left eye's pass.
        if (singlePass && eye==1) return worldEyes==2;
        demo->eyePass=static_cast<int>(eye); demo->atlasReady=false;
        drewViewport=true;
        {
            adapter::timing::Scope timing(eye?adapter::timing::RightView:adapter::timing::LeftView);
            originalViewportDraw(client,viewport,canvas);
        }
        const bool okay=demo->pending && demo->atlasReady && !demo->failed && generation==demo->resizeGeneration;
        if (okay && singlePass) { QueuePairSnapshot(); worldEyes+=2; }
        else if (okay) { QueueEyeSnapshot(eye); ++worldEyes; }
        return okay;
    }
    bool BeginImage() override {
        demo->eyePass=-1;
        if (!Stage(L"BeginMenuImageRender",2)) return false;
        // A disabled-world viewport may retain its previous contents. Clear
        // this owned backbuffer so the menu can never include the right eye's
        // world image as an accidental flat background.
        renderQueue.Enqueue([] {
            if (!demo->ready) return;
            auto* swapchain=demo->ownerSwapchain.load(std::memory_order_acquire);
            ComPtr<ID3D11Texture2D> buffer;
            ComPtr<ID3D11RenderTargetView> target;
            if (!swapchain || FAILED(swapchain->GetBuffer(0,IID_PPV_ARGS(&buffer))) ||
                FAILED(demo->backend.Device()->CreateRenderTargetView(buffer.Get(),nullptr,&target))) {
                demo->render.fault=true; Log("SpatialMenu image clear failed"); return;
            }
            const FLOAT transparent[]{0,0,0,0};
            demo->backend.Context()->ClearRenderTargetView(target.Get(),transparent);
        });
        return true;
    }
    bool Image() override {
        drewViewport=imageDrawn=true;
        originalViewportDraw(client,viewport,canvas);
        return demo->pending && demo->atlasReady && !demo->failed && generation==demo->resizeGeneration;
    }
    bool Restore() noexcept override {
        demo->eyePass=-1;
        restored=Stage(L"EndMenuRender",0);
        return restored;
    }
};
void HookViewportDraw(void* client,void* viewport,void* canvas) {
    adapter::timing::Scope viewportTiming(adapter::timing::ViewportSetup);
    RunDeferredGameWork();
    if (!GameOwnsXr() || !demo->ready || demo->failed || demo->failureRequested.load(std::memory_order_acquire)) {
        originalViewportDraw(client,viewport,canvas); return;
    }
    if (singleViewDiagnostic) {
        // One native submission; Present reads the swapchain backbuffer.
        originalViewportDraw(client,viewport,canvas);
        QueueFramePacket(false); return;
    }
    if (!PrepareOwnerAfterMovie()) {
        originalViewportDraw(client,viewport,canvas); return;
    }
    if (benchmarkFile) demo->renderPasses={};
    if (demo->gpuTimingReady) renderQueue.Enqueue([] {
        double ms=0;
        const auto result=demo->gpuTiming.Poll(demo->backend.Context(),ms);
        if (result==adapter::timing::GpuFrameTiming::Result::Ready)
            Log("GpuTiming sample=%llu stereoSpanMs=%.3f sceneEye=%ux%u includesSubmissionBubbles=1 compositorIncluded=0",
                static_cast<unsigned long long>(demo->gpuTimingSample),ms,demo->gpuTimingWidth,demo->gpuTimingHeight);
        else if (result==adapter::timing::GpuFrameTiming::Result::Error) {
            demo->gpuTimingReady=false;
            Log("GpuTiming disabled: asynchronous query readback failed");
        } else if (result==adapter::timing::GpuFrameTiming::Result::Discarded)
            Log("GpuTiming sample=%llu discarded=1",static_cast<unsigned long long>(demo->gpuTimingSample));
    });
    // Destroyed after the comfort scope ends, as Present used to read it.
    bool needsEyes=false;
    struct PacketScope { bool& needsEyes; ~PacketScope() { QueueFramePacket(needsEyes); } } packetScope{needsEyes};
    struct ComfortScope {
        void* session;
        explicit ComfortScope(void* s):session(s) {
            if (session) demo->script.Invoke(session,demo->script.FindFunction(session,L"BeginComfortFrame"),nullptr);
        }
        ~ComfortScope() {
            if (session) demo->script.Invoke(session,demo->script.FindFunction(session,L"EndComfortFrame"),nullptr);
        }
    } comfort(demo->session);
    const bool menu=RefreshMenuState();
    auto* menuTarget=menu ? demo->script.Read<void*>(MenuOwner(),L"NativeMenuTarget") : nullptr;
    if (menu && demo->menuVisible && menuTarget!=demo->menuTarget) {
        CancelMenuPointer(); demo->menu.CancelInput();
        Log("SpatialMenu content changed: pointer capture cancelled, anchor preserved");
    }
    demo->menuTarget=menuTarget;
    if (menu!=demo->menuVisible) {
        demo->hud.Reset();
        if (demo->handsBridge) {
            demo->script.Write(demo->handsBridge,L"NativeHudMask",0);
            demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"SuspendSpatialHUD"),nullptr);
        }
        CancelMenuPointer(); demo->menu.Reset(); demo->gamepad.Cancel();
        PumpNativeInput(0.f,true);
        if (demo->handsBridge) demo->script.Invoke(demo->handsBridge,
            demo->script.FindFunction(demo->handsBridge,L"ReleaseControls"),nullptr);
        demo->menuVisible=menu;
        if (!menu) demo->menuCursorActive=false;
        // Signal completion only after ReleaseControls. Script opens calibration
        // on the next game tick, never while the render transition owns cleanup.
        if (demo->session) {
            const auto epoch=static_cast<unsigned>(demo->script.Read<int>(demo->session,L"NativeMenuTransitionEpoch"));
            demo->script.Write(demo->session,L"NativeMenuTransitionEpoch",static_cast<int>((epoch+1u)&0x7fffffffu));
        }
        Log("SpatialMenu active=%d distanceMetres=1.5 rightAimRay=1 source=stockMovie stereoWorld=1",menu);
    }
    if (menu) {
        if (!threadedRender && demo->render.xrPending) {
            // Loading may draw the viewport again without an owner Present.
            // Balance the abandoned frame without submitting its old image;
            // keep the stock draw running so delayed loading can complete.
            demo->atlasReady=false;
            const bool ended=demo->backend.EndFrame();
            demo->render.xrPending=false; demo->pending=false; demo->sampleTick=0;
            demo->renderPairLease={}; demo->gamepad.Cancel();
            if (!ended) demo->failed=true;
            Log("SpatialMenu abandoned frame cancelled ended=%d zeroLayers=1",ended);
            originalViewportDraw(client,viewport,canvas); return;
        }
        demo->menuFrame=true;
        demo->menuBackdrop=!demo->session || demo->script.Read<int>(demo->session,L"NativeMenuBackdrop")==1;
        demo->menu.SetCurved(!demo->menuBackdrop);
        const auto generation=demo->resizeGeneration.load();
        if (MenuOwner()) {
            const float dist=demo->script.Read<float>(MenuOwner(),L"SpatialMenuDistance");
            const float height=demo->script.Read<float>(MenuOwner(),L"SpatialMenuHeight");
            const float scale=demo->script.Read<float>(MenuOwner(),L"SpatialMenuScale");
            demo->menu.Configure(dist,height,scale);
            if (demo->script.Read<int>(MenuOwner(),L"NativeRecenterRequested")) {
                demo->menu.Reset();
            }
        }
        std::string beginError;
        if (AcquireFrame(beginError)) {
            demo->pending=true; demo->sampleTick=GetTickCount64();
            const auto& inputFrame=demo->frame;
            demo->atlasReady=demo->menu.Update(inputFrame,true,
                demo->height ? static_cast<float>(demo->width)/demo->height : 0.f,
                demo->session ? demo->script.Read<int>(demo->session,L"NativeMenuHand") : 1);
            demo->gamepad.SetFrame(inputFrame,static_cast<double>(demo->sampleTick)*.001);
            if (!demo->session) {
                PumpNativeInput(static_cast<float>(demo->frame.predictedDisplayPeriod));
                PumpMenuPointer();
            }
            if (Interesting(++demo->menuFrames)) {
                const auto& hand=inputFrame.handRight;
                const auto& pointer=demo->menu.Pointer();
                Log("SpatialMenu pointer sample=%llu xrFocused=%d actions=%d headTracked=%d rightAimValid=%d rightAimTracked=%d triggerActive=%d trigger=%.3f ray=%d hit=%d down=%d desktopFocused=%d desktopFocusRequired=0",
                    static_cast<unsigned long long>(inputFrame.poseSampleId),inputFrame.state==xr::SessionState::Focused,
                    inputFrame.actionsSynced,inputFrame.headPoseTracked,hand.aimPoseValid,hand.aimPoseTracked,
                    hand.triggerActive,hand.triggerAxis,pointer.rayVisible,pointer.hit,pointer.down,MenuWindowFocused());
            }
        } else {
            demo->atlasReady=false; demo->gamepad.Cancel(); CancelMenuPointer();
            if (!beginError.empty()) {
                demo->failed=true; Log("SpatialMenu XR begin failed: %s",beginError.c_str());
            }
        }
        if (demo->atlasReady && demo->pending && generation==demo->resizeGeneration) {
            GameMenuRenderSink sink(client,viewport,canvas);
            needsEyes=demo->menuBackdrop;
            demo->atlasReady=adapter::RenderMenuLayers(sink,demo->menuBackdrop);
            // The manager's root can arrive asynchronously on its first draw.
            // Do not starve that stock initialization while waiting for it.
            if (!sink.drewViewport) originalViewportDraw(client,viewport,canvas);
            if (Interesting(demo->menuFrames)) Log("SpatialMenu layers ready=%d worldEyes=%u menuImage=%d menuImageWorld=0 scopedFlagsRestored=%d",
                demo->atlasReady,sink.worldEyes,sink.imageDrawn,sink.restored);
        } else {
            // Keep the stock movie lifecycle drawing while XR is not visible.
            originalViewportDraw(client,viewport,canvas);
            demo->atlasReady=false;
        }
        return;
    }
    demo->menuFrame=false;
    // Render the entire viewport (world, postprocessing, Canvas and GFx) once
    // per eye, with one native scene view each time. Simulation is not ticked.
    // KF2's simultaneous two-view path loses world lighting in this build.
    const auto generation=demo->resizeGeneration.load();
    demo->renderPairLease={};
    demo->eyePass=0;
    {
        adapter::timing::Scope timing(adapter::timing::LeftView);
        originalViewportDraw(client,viewport,canvas);
    }
    if (!demo->pending || !demo->atlasReady || generation!=demo->resizeGeneration) {
        demo->eyePass=-1; demo->atlasReady=false; return;
    }
    needsEyes=true;
    if (singlePass) {
        // One viewport draw submitted both eyes.
        QueuePairSnapshot();
        demo->eyePass=-1;
        if (Interesting(++singlePassPairs)) Log("StereoPair sample=%llu eyeCount=2 nativeSubmits=1 singlePass=1 pairs=%llu",
            static_cast<unsigned long long>(demo->frame.poseSampleId),static_cast<unsigned long long>(singlePassPairs));
        return;
    }
    QueueEyeSnapshot(0);
    demo->eyePass=1; demo->atlasReady=false;
    {
        adapter::timing::Scope timing(adapter::timing::RightView);
        originalViewportDraw(client,viewport,canvas);
    }
    const bool pair=demo->pending && demo->atlasReady && generation==demo->resizeGeneration;
    if (pair) QueueEyeSnapshot(1);
    demo->eyePass=-1; demo->atlasReady=pair;
    if (!pair) { demo->failed=true; Log("Sequential eye submission failed: right"); }
    else if (Interesting(demo->frame.poseSampleId)) Log("StereoPair sample=%llu eyeCount=2 nativeSubmits=2 atlasReady=1",
        static_cast<unsigned long long>(demo->frame.poseSampleId));
}
DWORD WINAPI HookGetPad(DWORD index,XINPUT_STATE* state) {
    if (index==0 && virtualPadEnabled.load(std::memory_order_acquire)) {
        if (!state) return ERROR_BAD_ARGUMENTS;
        *state={}; // Native callbacks own VR input; avoid duplicate pad events.
        const auto result=ERROR_SUCCESS;
        const auto count=++padPolls;
        if (result==ERROR_SUCCESS && state) {
            const auto& pad=state->Gamepad;
            if (pad.sThumbLX || pad.sThumbLY || pad.sThumbRX || pad.wButtons || pad.bRightTrigger || pad.bLeftTrigger) ++padActivePolls;
            if (Interesting(count)) Log("Gamepad poll=%llu activePolls=%llu left=%d,%d right=%d buttons=%x",
                count,padActivePolls.load(),pad.sThumbLX,pad.sThumbLY,pad.sThumbRX,pad.wButtons);
        }
        return result;
    }
    return originalGetPad(index,state);
}
DWORD WINAPI HookGetPadCaps(DWORD index,DWORD flags,XINPUT_CAPABILITIES* caps) {
    if (index==0 && virtualPadEnabled.load(std::memory_order_acquire)) return demo->gamepad.GetCapabilities(index,flags,caps);
    return originalGetPadCaps(index,flags,caps);
}
// Gameplay half of a stop: menus, HUD, head aim and held stock input.
void StopGameSide() {
    motionRuntime.Shutdown();
    demo->gamepad.Cancel();
    CancelMenuPointer(); demo->menu.Reset(); demo->menuVisible=false; demo->menuFrame=false;
    demo->hud.Reset();
    if (demo->handsBridge) {
        demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"EndMenuRender"),nullptr);
        demo->script.Write(demo->handsBridge,L"NativeHudMask",0);
        demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"SuspendSpatialHUD"),nullptr);
    }
    demo->menuCursorActive=false; demo->menuCursorViewport=nullptr; demo->menuTarget=nullptr;
    demo->headAim.Reset();
    pinned::LocalWorldSnapshot world{};
    if (LocalWorld(lastLocalPlayer,world)) PumpNativeInput(0.f,true);
    demo->pending=false; demo->atlasReady=false;
}
// Owner (render) thread. With threaded rendering the gameplay half is left to
// the game thread's next hook; script must not run on the render thread.
void StopDemoRuntime() {
    if (!demo || GetCurrentThreadId()!=demo->ownerThread.load(std::memory_order_acquire)) return;
    demo->gpuTiming.End(demo->backend.Context(),false);
    if (benchmarkFile) { std::fclose(benchmarkFile);benchmarkFile=nullptr; }
    if (frameDrilldown.file) { std::fclose(frameDrilldown.file);frameDrilldown.file=nullptr; }
    if (frameDrilldown.spans) { std::fclose(frameDrilldown.spans);frameDrilldown.spans=nullptr; }
    if (threadedRender) { demo->gamepad.Cancel(); demo->gameStopRequested.store(true,std::memory_order_release); }
    else StopGameSide();
    if (!demo->ready) return;
    if (demo->render.xrPending) {
        if (!demo->backend.EndFrame()) Log("XR shutdown frame end failed: %s",demo->backend.LastError().c_str());
        demo->render.xrPending=false;
    }
    demo->render.packet.atlasReady=false;
    demo->blit.Shutdown();
    demo->eyeAtlasView.Reset();
    demo->eyeAtlas.Reset();
    demo->render.sceneDepth.Reset(); demo->render.dlssOutput={}; demo->render.eyeDepth={};
    dlss.Shutdown();
    quadViews.Shutdown();
    demo->backend.Shutdown(); demo->ready=false;
    // Keep the virtual pad connected but neutral to balance held input release.
    Log("XR shutdown completed; virtual gamepad neutral; stock scene submission restored");
}
// Game thread: cleanup the render thread could not do itself.
void RunDeferredGameWork() {
    if (!threadedRender || !demo || GetCurrentThreadId()!=worldDrawThread.load(std::memory_order_acquire)) return;
    if (demo->gameStopRequested.exchange(false,std::memory_order_acq_rel)) StopGameSide();
    const auto notices=demo->resizeNotices.load(std::memory_order_acquire);
    if (notices==demo->resizeNoticesSeen) return;
    demo->resizeNoticesSeen=notices;
    CancelMenuPointer(); demo->menu.CancelInput();
    demo->hud.Reset();
    if (demo->handsBridge) {
        demo->script.Write(demo->handsBridge,L"NativeHudMask",0);
        demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"SuspendSpatialHUD"),nullptr);
    }
    demo->pending=false; demo->atlasReady=false;
}
bool AtlasMatchesBackbuffer(const adapter::StereoAtlas& atlas,const D3D11_TEXTURE2D_DESC& buffer) {
    if (singleViewDiagnostic) return atlas.left.x==0 && atlas.left.y==0 && atlas.left.width==buffer.Width && atlas.left.height==buffer.Height;
    if (buffer.Width<2 || (buffer.Width&1) || !buffer.Height || buffer.ArraySize!=1 || buffer.MipLevels!=1) return false;
    const auto half=buffer.Width/2;
    return atlas.left.x==0 && atlas.left.y==0 && atlas.left.width==half && atlas.left.height==buffer.Height &&
        atlas.right.x==half && atlas.right.y==0 && atlas.right.width==half && atlas.right.height==buffer.Height;
}
void PresentDemo(IDXGISwapChain* swapchain) {
    if (!demo || !stereoRequested) return;
    const DWORD current=GetCurrentThreadId();
    DWORD owner=demo->ownerThread.load(std::memory_order_acquire);
    if (!owner && !demo->sessionRegistered.load(std::memory_order_acquire) &&
        playablePath[0] && GetFileAttributesW(playablePath)==INVALID_FILE_ATTRIBUTES) return;
    // Startup/loading movies Present this same swapchain from a temporary
    // thread even with -onethread. Claim XR only after a normal world camera
    // was observed, on that exact game's drawing thread, or with threaded
    // rendering on the render thread that drains the adapter's commands.
    const DWORD drawThread=worldDrawThread.load(std::memory_order_acquire);
    if (!owner && (!drawThread || current!=(threadedRender ? renderQueue.DrainingThread() : drawThread))) return;
    if (owner && current!=owner) {
        // HookPresent handles movie handoff before any owner-only work.
        return;
    }
    DXGI_SWAP_CHAIN_DESC desc{}; DWORD windowOwner=0;
    if (FAILED(swapchain->GetDesc(&desc))) return;
    GetWindowThreadProcessId(desc.OutputWindow,&windowOwner);
    if (windowOwner!=GetCurrentProcessId()) return;
    if (!owner) {
        DWORD unclaimed=0;
        if (!demo->ownerThread.compare_exchange_strong(unclaimed,current,std::memory_order_acq_rel)) return;
        demo->ownerSwapchain.store(swapchain,std::memory_order_release);
        owner=current;
    }
    if (swapchain!=demo->ownerSwapchain.load(std::memory_order_acquire)) return;
    adapter::PresentOwnerScope ownerWork(demo->presentHandoff);
    if (!ownerWork) return;
    // Ownership is established before touching any mutable runtime flag.
    if (stopRequestPath[0] && GetFileAttributesW(stopRequestPath)!=INVALID_FILE_ATTRIBUTES) {
        demo->attempted=true;
        StopDemoRuntime();
        return;
    }
    if (demo->failureRequested.load(std::memory_order_acquire)) {
        demo->attempted=true; demo->failed=true;
        StopDemoRuntime();
        return;
    }
    // Threaded: the game thread discards across movies, ahead of its next draw.
    if (!threadedRender && !PrepareOwnerAfterMovie()) {
        if (demo->failed || demo->failureRequested.load(std::memory_order_acquire)) StopDemoRuntime();
        // The owner is presenting under an active loading movie: keep the plate
        // up rather than leaving the compositor without frames.
        else if (demo->ready.load(std::memory_order_acquire) && demo->loadingPlate.load(std::memory_order_acquire))
            demo->backend.SubmitStaticQuadFrame();
        return;
    }
    if (!demo->attempted) {
        demo->attempted=true;
        demo->width=desc.BufferDesc.Width; demo->height=desc.BufferDesc.Height;
        ComPtr<ID3D11Device> device;
        if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) { Log("Game XR init failed: no D3D11 device"); demo->failed=true; return; }
        xr::D3D11Options options; options.gameDevice=device.Get(); options.preferStageSpace=true; options.applicationName="KF2VR local Support demo";
        options.collectTimings=adapter::timing::enabled;
        if (!demo->backend.Initialise(options)) { Log("Game XR init failed: %s",demo->backend.LastError().c_str()); demo->failed=true; return; }
        if (!demo->blit.Initialise(device.Get(),demo->backend.Context())) { Log("Atlas init failed: %s",demo->blit.LastError().c_str()); demo->backend.Shutdown(); demo->failed=true; return; }
        demo->ready=true;
        {
            const auto plate=adapter::GenerateLoadingPlate(1024,512);
            const bool created=plate.width>0 && demo->backend.CreateStaticQuad(plate.width,plate.height,plate.rgba.data(),1.6f,2.0f);
            demo->loadingPlate.store(created,std::memory_order_release);
            Log("LoadingPlate ready=%d size=%ux%u quad=1.6m@2.0m%s%s",created,plate.width,plate.height,
                created?"":" error=",created?"":demo->backend.LastError().c_str());
        }
        if (adapter::timing::enabled) {
            demo->gpuTimingReady=demo->gpuTiming.Initialise(device.Get());
            Log("GpuTiming available=%d sampleEvery=30 nonblocking=1",demo->gpuTimingReady.load());
        }
        virtualPadEnabled.store(true,std::memory_order_release);
        Log("Game XR ready thread=%lu atlas=%ux%u runtime=%s version=%s system=%s recommendedEye=%ux%u",owner,demo->width.load(),demo->height.load(),
            demo->backend.Info().name.c_str(),demo->backend.Info().version.c_str(),demo->backend.Info().system.c_str(),
            demo->backend.RecommendedWidth(),demo->backend.RecommendedHeight());
        Log("Game XR eye gaze extension=%d headsetSupports=%d",
            demo->backend.Info().eyeGazeExtension,demo->backend.Info().eyeGazeSupported);
    }
    if (!demo->ready) return;
    if (demo->failureRequested.load(std::memory_order_acquire)) demo->failed=true;
    if (demo->render.xrPending) {
        auto& packet=demo->render.packet;
        bool okay=true, captureThisFrame=false;
        std::array<bool,2> captured{};
        const auto submittedBefore=demo->backend.Counters().submitted;
        // A packet describes the frame it was drawn for, never a later begin.
        if (packet.frame.poseSampleId!=demo->render.begunSample) packet.atlasReady=false;
        if (packet.atlasReady && !demo->failed) {
            ComPtr<ID3D11Texture2D> buffer;
            HRESULT getBuffer=S_OK;
            if (singleViewDiagnostic || packet.menuFrame) getBuffer=swapchain->GetBuffer(0,IID_PPV_ARGS(&buffer));
            else { buffer=demo->eyeAtlas; if (!buffer) getBuffer=E_FAIL; }
            if (FAILED(getBuffer)) {
                Log("Game XR backbuffer retrieval failed: HRESULT=%lx",static_cast<unsigned long>(getBuffer));
                okay=false;
            } else {
                D3D11_TEXTURE2D_DESC bufferDesc{}; buffer->GetDesc(&bufferDesc);
                const auto& atlas=demo->stereo.LastAtlas();
                if (singleViewDiagnostic && !AtlasMatchesBackbuffer(atlas,bufferDesc)) {
                    packet.atlasReady=false;
                    demo->gamepad.Cancel();
                    if (Interesting(++demo->atlasDrops)) Log("Atlas extent mismatch: buffer=%ux%u left=%u,%u,%u,%u right=%u,%u,%u,%u; zero-layer frame",
                        bufferDesc.Width,bufferDesc.Height,atlas.left.x,atlas.left.y,atlas.left.width,atlas.left.height,
                        atlas.right.x,atlas.right.y,atlas.right.width,atlas.right.height);
                } else {
                    okay=packet.menuFrame ? (packet.menuBackdrop ? demo->blit.BeginMenuFrame(buffer.Get(),demo->eyeAtlasView.Get()) :
                        demo->blit.BeginFrame(buffer.Get(),true,true)) :
                        (singleViewDiagnostic ? demo->blit.BeginFrame(buffer.Get(),true,true) :
                            demo->blit.BeginFrameView(demo->eyeAtlasView.Get(),true));
                    if (okay) {
                        demo->blit.SetComfortEffects(packet.frame,packet.effects);
                        captureThisFrame=captureRootPath[0] && !demo->captureAttempted && submittedBefore>=120;
                        if (captureThisFrame) demo->captureAttempted=true;
                        okay=demo->backend.RenderEyes([&](const xr::FrameState& sample,const xr::D3D11EyeTarget& target) {
                            const bool rendered=packet.menuFrame ?
                                demo->blit.RenderMenuEye(target,sample,packet.menuPanel,packet.menuPointer) :
                                demo->blit.RenderEye(target);
                            if (!rendered) return false;
                            if (captureThisFrame) {
                                const unsigned eye=target.eye==xr::Eye::Left?0u:1u;
                                std::string captureError;
                                try {
                                    const auto file=std::filesystem::path(captureRootPath)/(eye==0?"left.png":"right.png");
                                    captured[eye]=kf2vr::diagnostics::CaptureTexture(demo->backend.Context(),target.colorTexture,file,captureError,nullptr);
                                } catch (const std::exception& error) { captureError=error.what(); }
                                catch (...) { captureError="unknown diagnostic capture exception"; }
                                Log("GameXRCapture sample=%llu eye=%s success=%d pendingSubmission=1 error=%s",
                                    static_cast<unsigned long long>(sample.poseSampleId),eye==0?"left":"right",captured[eye],captureError.c_str());
                            }
                            return true; // Diagnostic capture failure never cancels rendering.
                        });
                        demo->blit.EndFrame();
                    }
                }
            }
        }
        demo->gpuTiming.End(demo->backend.Context(),okay && packet.atlasReady && !demo->failed && !captureThisFrame);
        const bool ended=demo->backend.EndFrame();
        if (captureThisFrame) {
            const bool submitted=ended && demo->backend.Counters().submitted==submittedBefore+1;
            Log("GameXRCaptureFrame sample=%llu endSucceeded=%d stereoLayerSubmitted=%d left=%d right=%d pairEvidenceValid=%d gpuStallDiagnostic=1",
                static_cast<unsigned long long>(packet.frame.poseSampleId),ended,submitted,captured[0],captured[1],submitted && captured[0] && captured[1]);
        }
        if (!okay || !ended) {
            Log("Game XR frame failed: xr=%s blit=%s",demo->backend.LastError().c_str(),demo->blit.LastError().c_str()); demo->failed=true;
        }
        if (Interesting(packet.frame.poseSampleId)) Log("GameXREnd sample=%llu atlas=%d submitted=%llu",
            static_cast<unsigned long long>(packet.frame.poseSampleId),packet.atlasReady,
            static_cast<unsigned long long>(demo->backend.Counters().submitted));
        if (Interesting(packet.frame.poseSampleId)) Log("GameXRInput sample=%llu focused=%d leftPose=%d stickActive=%d stick=%.3f,%.3f padPolls=%llu activePolls=%llu",
            static_cast<unsigned long long>(packet.frame.poseSampleId),packet.frame.state==xr::SessionState::Focused,
            packet.frame.handLeft.poseValid,packet.frame.handLeft.stickActive,packet.frame.handLeft.stickX,packet.frame.handLeft.stickY,
            padPolls.load(),padActivePolls.load());
        demo->render.xrPending=false; packet.atlasReady=false;
    } else if (!demo->failed && !demo->backend.ShouldQuit()) {
        // Loading screens and menus may not submit a world family. Keep XR
        // events/session timing alive without rendering or advancing gameplay;
        // show the loading plate while there is genuinely nothing to show.
        demo->gamepad.Cancel();
        const bool plate=ShowLoadingPlate();
        xr::FrameState idle;
        if (BeginDemoFrame(idle)) {
            if (!demo->backend.EndFrame(plate)) {
                Log("XR idle frame end failed: %s",demo->backend.LastError().c_str()); demo->failed=true;
            } else if (Interesting(idle.poseSampleId)) {
                Log("GameXRIdle sample=%llu zeroLayers=%d plate=%d",static_cast<unsigned long long>(idle.poseSampleId),!plate,plate);
            }
        } else if (!demo->backend.LastError().empty()) {
            Log("XR idle frame begin failed: %s",demo->backend.LastError().c_str()); demo->failed=true;
        }
    }
    if (demo->failed || demo->backend.ShouldQuit() || demo->failureRequested.load(std::memory_order_acquire)) StopDemoRuntime();
}
HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* swapchain,UINT interval,UINT flags) {
    FollowRenderThread();
    if (gazeVrs.Enabled() && swapchain) {
        // Canvas and the stock HUD draw on the back buffer: always every pixel.
        ComPtr<ID3D11Resource> backBuffer;
        if (SUCCEEDED(swapchain->GetBuffer(0,IID_PPV_ARGS(&backBuffer)))) gazeVrs.SetBackBuffer(backBuffer.Get());
    }
    if (demo && stereoRequested) {
        const auto owner=demo->ownerThread.load(std::memory_order_acquire);
        if (owner && GetCurrentThreadId()!=owner) {
            // UE3 starts its loading movie before NativeTravelPending reaches
            // script. Only atomics and the original engine Present are legal
            // here: skip metadata, screenshots, timers and every XR/D3D helper.
            const bool movie=!(flags&DXGI_PRESENT_TEST) &&
                swapchain==demo->ownerSwapchain.load(std::memory_order_acquire);
            if (movie) demo->presentHandoff.BeginForeign();
            const HRESULT result=originalPresent(swapchain,interval,flags);
            if (movie) demo->presentHandoff.EndForeign();
            // The movie thread is the only presenter while the owner is blocked
            // in LoadMap. A static quad frame needs no D3D or owner state, and
            // the backend skips it whenever the owner holds a begun frame.
            if (movie && demo->ready.load(std::memory_order_acquire) && !demo->failed.load(std::memory_order_acquire) &&
                demo->loadingPlate.load(std::memory_order_acquire)) demo->backend.SubmitStaticQuadFrame();
            return result;
        }
    }
    const auto count=++presents;
    if (Interesting(count) && !(flags&DXGI_PRESENT_TEST)) {
        DXGI_SWAP_CHAIN_DESC desc{};
        ComPtr<ID3D11Device> device;
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC gpu{};
        DWORD windowProcess=0;
        if (SUCCEEDED(swapchain->GetDesc(&desc))) {
            GetWindowThreadProcessId(desc.OutputWindow,&windowProcess);
            if (windowProcess==GetCurrentProcessId()) replayProbeWindow.store(desc.OutputWindow);
        }
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device))) && SUCCEEDED(device.As(&dxgiDevice)) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&gpu))) {
            Log("Present count=%llu swapchain=%p device=%p hwnd=%p owner_pid=%lu size=%ux%u format=%u samples=%u feature=%x luid=%08x:%08x views=%llu families=%llu caller_rva=%llx",
                count,swapchain,device.Get(),desc.OutputWindow,windowProcess,desc.BufferDesc.Width,desc.BufferDesc.Height,
                static_cast<unsigned>(desc.BufferDesc.Format),desc.SampleDesc.Count,static_cast<unsigned>(device->GetFeatureLevel()),
                static_cast<unsigned>(gpu.AdapterLuid.HighPart),gpu.AdapterLuid.LowPart,views.load(),families.load(),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress())-gameBase));
        }
    }
    if (!(flags&DXGI_PRESENT_TEST)) {
        adapter::timing::Scope timing(adapter::timing::XrSubmit);
        PresentDemo(swapchain);
    }
    if (handReplayRequested && demo && captureRootPath[0] && demo->handsBridge &&
        LocalComfortActive()) {
        demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"SampleRenderedHands"),nullptr);
        const auto slot=static_cast<std::uint64_t>(demo->script.Read<int>(demo->handsBridge,L"ReplayCapture"));
        if (presentationCapture.Tick(static_cast<int>(slot),demo->script.Read<int>(demo->handsBridge,L"NativePresentationCapture")!=0))
            Log("Presentation RenderDoc capture requested slot=%llu",static_cast<unsigned long long>(slot));
        // The original three-item replay uses slots below 500; the hunting
        // shotgun uses 700/800; AA12 uses 1100/1200, HUD preview 1400-1403.
        if (slot>demo->handCapture && (slot<900 || (slot>=1100 && slot<1300) || (slot>=1400 && slot<=1403))) {
            demo->handCapture=slot;
            ComPtr<ID3D11Device> captureDevice; ComPtr<ID3D11DeviceContext> captureContext;
            ComPtr<ID3D11Texture2D> buffer; std::string error;
            if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&captureDevice))) &&
                SUCCEEDED(swapchain->GetBuffer(0,IID_PPV_ARGS(&buffer)))) {
                captureDevice->GetImmediateContext(&captureContext);
                const auto path=std::filesystem::path(captureRootPath)/(L"hands-"+std::to_wstring(slot)+L".png");
                Log("HandCapture slot=%llu ok=%d",static_cast<unsigned long long>(slot),
                    kf2vr::diagnostics::CaptureTexture(captureContext.Get(),buffer.Get(),path,error,nullptr));
                // Opt-in watch art fixture: retain the actual owned Canvas target
                // separately from the world image to diagnose missing glyphs.
                if (slot>=886 && slot<=888) {
                    ComPtr<ID3D11Texture2D> watchTexture;
                    auto* resource=hudTextAlpha.PanelResource(0);
                    if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&watchTexture)))) {
                        const auto face=std::filesystem::path(captureRootPath)/(L"watch-face-"+std::to_wstring(slot)+L".png");
                        Log("WatchFaceCapture slot=%llu ok=%d",static_cast<unsigned long long>(slot),
                            kf2vr::diagnostics::CaptureTexture(captureContext.Get(),watchTexture.Get(),face,error,nullptr));
                    }
                }
            }
        }
    }
    HRESULT presentResult;
    if (demo && !(flags&DXGI_PRESENT_TEST) && swapchain==demo->ownerSwapchain.load(std::memory_order_acquire))
        promoMarker.Present(promoLog,swapchain,demo->render.packet.frame.poseSampleId);
    {
        adapter::timing::Scope timing(adapter::timing::DesktopPresent);
        presentResult=originalPresent(swapchain,interval,flags);
    }
    if (benchmarkFile && demo && !(flags&DXGI_PRESENT_TEST) &&
        swapchain==demo->ownerSwapchain.load(std::memory_order_acquire) &&
        GetCurrentThreadId()==demo->ownerThread.load(std::memory_order_acquire)) {
        const double now=adapter::timing::Now();
        const auto submitted=demo->backend.Counters().submitted;
        const auto& packet=demo->render.packet;
        const int phase=packet.benchmarkPhase;
        const auto& f=packet.frame;
        if (!demo->benchmarkInvalid && (phase==2 || phase==4) &&
            (!f.shouldRender || !f.viewsValid || !f.headPoseValid || !f.headPoseTracked ||
             f.state!=xr::SessionState::Focused || packet.menuFrame)) {
            demo->benchmarkInvalid=true;
            std::fflush(benchmarkFile);
            Log("BenchmarkCapture invalid=1 reason=tracking-focus-or-visibility phase=%d",phase);
        }
        const auto& pawn=packet.pawnLocation;
        if (phase>=1 && phase<=4 && demo->benchmarkLastPresent && phase==demo->benchmarkLastPhase)
            std::fprintf(benchmarkFile,"%.3f,%.6f,%d,%llu,%d,%d,%d,%d,%u,%u,%.6f,%.5f,%.5f,%.5f,%.6f,%.6f,%.6f,%.6f,%.3f,%.3f,%.3f,%d,%d,%d,%d\n",
                now,now-demo->benchmarkLastPresent,phase,
                static_cast<unsigned long long>(submitted-demo->benchmarkLastSubmitted),
                f.shouldRender && f.viewsValid && f.headPoseValid,f.state==xr::SessionState::Focused,
                f.headPoseTracked,packet.menuFrame,demo->width.load(),demo->height.load(),f.predictedDisplayPeriod*1000,
                f.head.pos.x,f.head.pos.y,f.head.pos.z,f.head.rot.x,f.head.rot.y,f.head.rot.z,f.head.rot.w,
                pawn.x,pawn.y,pawn.z,packet.renderPasses[0].depthPrepass,
                packet.renderPasses[1].depthPrepass,packet.renderPasses[0].constructorOverride,
                packet.renderPasses[1].constructorOverride);
        if (phase!=demo->benchmarkLastPhase) {
            std::fflush(benchmarkFile);
            Log("BenchmarkCapture phase=%d previous=%d",phase,demo->benchmarkLastPhase);
        }
        demo->benchmarkLastPresent=now;demo->benchmarkLastSubmitted=submitted;demo->benchmarkLastPhase=phase;
    }
    // Always-on pacing for tester logs: one steady_clock read per headset
    // present and one line every 5 s, so "what frame rate did you get" is
    // answered without the opt-in stage timers or GPU queries. Owner-thread
    // only, like the full timers, so plain statics are safe.
    if (verboseLog && !adapter::timing::enabled && !(flags&DXGI_PRESENT_TEST) && stereoRequested && demo &&
        swapchain==demo->ownerSwapchain.load(std::memory_order_acquire) &&
        GetCurrentThreadId()==demo->ownerThread.load(std::memory_order_acquire)) {
        static adapter::timing::Intervals pacing;
        static double previous=0,since=0;
        static std::uint64_t presents=0,over90Total=0;
        const double now=adapter::timing::Now();
        if (!since) since=now;
        if (previous) pacing.Add(now-previous);
        previous=now;++presents;
        if (now-since>=5000) {
            over90Total+=pacing.over90;
            const auto total=pacing.count+pacing.overflow;
            Log("FramePacing mode=lite intervals=%llu overflow=%llu meanMs=%.3f p50Ms=%.3f p95Ms=%.3f p99Ms=%.3f maxMs=%.3f over90=%llu over120=%llu presents=%llu over90Total=%llu runtimePeriodMs=%.3f",
                static_cast<unsigned long long>(pacing.count),static_cast<unsigned long long>(pacing.overflow),
                total ? pacing.total/static_cast<double>(total) : 0,pacing.Percentile(.50),pacing.Percentile(.95),
                pacing.Percentile(.99),pacing.maximum,static_cast<unsigned long long>(pacing.over90),
                static_cast<unsigned long long>(pacing.over120),static_cast<unsigned long long>(presents),
                static_cast<unsigned long long>(over90Total),demo->render.packet.frame.predictedDisplayPeriod*1000);
            pacing={};since=now;
        }
    }
    if (adapter::timing::enabled && !(flags&DXGI_PRESENT_TEST) &&
        (!stereoRequested || (demo && swapchain==demo->ownerSwapchain.load(std::memory_order_acquire) &&
        GetCurrentThreadId()==demo->ownerThread.load(std::memory_order_acquire)))) {
        auto& t=adapter::timing::Current();t.Advance();++t.presents;
        const auto boundary=t.last;
        if(frameDrilldown.file) {
            const auto previousStage=t.active;t.active=adapter::timing::DiagnosticOutput;
            frameDrilldown.Capture(t,demo?demo->benchmarkLastPhase:0);
            if(frameDrilldown.failed) Log("FrameDrilldown invalid=1 reason=write-failed");
            t.Advance();t.active=previousStage;
        }
        if(t.previousPresent) t.intervals.Add(boundary-t.previousPresent);
        t.previousPresent=boundary;
        const auto elapsed=t.last-t.since;
        adapter::timing::Scope diagnosticOutput(adapter::timing::DiagnosticOutput);
        if(elapsed>=5000) {
            using namespace adapter::timing;
            Log("FrameTiming elapsedMs=%.3f presents=%llu otherMs=%.3f controllerMs=%.3f simulationMs=%.3f vmDispatchMs=%.3f vmCalls=%llu vmBodyMs=%.3f leftMs=%.3f rightMs=%.3f portalMs=%.3f worldMs=%.3f xrBeginMs=%.3f xrSubmitMs=%.3f presentMs=%.3f",
                elapsed,t.presents,t.milliseconds[Other],t.milliseconds[Controller],t.milliseconds[Simulation],
                t.milliseconds[ScriptDispatch],t.calls[ScriptDispatch],t.milliseconds[ScriptBody],
                t.milliseconds[LeftView],t.milliseconds[RightView],t.milliseconds[PortalCapture],t.milliseconds[WorldScene],
                t.milliseconds[XrBegin],t.milliseconds[XrSubmit],t.milliseconds[DesktopPresent]);
            auto& intervals=t.intervals;
            Log("FramePacing mode=%s intervals=%llu overflow=%llu meanMs=%.3f p50Ms=%.3f p95Ms=%.3f p99Ms=%.3f maxMs=%.3f over90=%llu over120=%llu eyeCopyMs=%.3f runtimePeriodMs=%.3f lastMenu=%d",
                scriptEnabled?"vm":"coarse",static_cast<unsigned long long>(intervals.count),intervals.overflow,
                intervals.count+intervals.overflow ? intervals.total/static_cast<double>(intervals.count+intervals.overflow) : 0,
                intervals.Percentile(.50),intervals.Percentile(.95),intervals.Percentile(.99),intervals.maximum,
                intervals.over90,intervals.over120,t.milliseconds[EyeCopy],demo?demo->render.packet.frame.predictedDisplayPeriod*1000:0,
                demo?demo->render.packet.menuFrame:0);
            Log("FrameDetail revision=1 presents=%llu viewSetupMs=%.3f sceneSetupMs=%.3f viewportSetupMs=%.3f",
                static_cast<unsigned long long>(t.presents),t.milliseconds[ViewSetup],t.milliseconds[SceneSetup],t.milliseconds[ViewportSetup]);
            static std::array<double,3> presentCpu{};
            Log("ThreadCpu revision=1 presentThreadCpuMs=%.3f threaded=%d",ThreadCpuMs(presentCpu),renderQueue.Threaded() ? 1 : 0);
            if(drilldownEnabled) Log("FrameDrilldown revision=1 worldTickMs=%.3f leftSceneMs=%.3f rightSceneMs=%.3f diagnosticOutputMs=%.3f",
                t.milliseconds[WorldTick],t.milliseconds[LeftScene],t.milliseconds[RightScene],t.milliseconds[DiagnosticOutput]);
            if(demo) {
                const auto& x=demo->backend.Counters();
                Log("XrDetail revision=1 cumulative=1 begun=%llu waitFrameMs=%.3f beginFrameMs=%.3f locateMs=%.3f acquireMs=%.3f waitImageMs=%.3f releaseMs=%.3f endFrameMs=%.3f",
                    static_cast<unsigned long long>(x.begun),x.waitFrameMs,x.beginFrameMs,x.locateMs,x.acquireMs,x.waitImageMs,x.releaseMs,x.endFrameMs);
            }
            if(vmSamplingEnabled) {
                auto& s=VmSamples();
                Log("VmSample revision=1 calls=%llu samples=%llu dispatchMs=%.6f bodyMs=%.6f probability=0.00390625 exclusiveOfOriginalBody=1",
                    static_cast<unsigned long long>(s.calls),static_cast<unsigned long long>(s.samples),s.dispatchMs,s.bodyMs);
                s.ResetTotals();
            }
            if(adapter::scriptFieldCacheEnabled) {
                const auto& c=adapter::CurrentScriptFields();
                Log("MetadataCache revision=1 cumulative=1 hits=%llu misses=%llu invalidations=%llu",
                    static_cast<unsigned long long>(c.hits),static_cast<unsigned long long>(c.misses),
                    static_cast<unsigned long long>(c.invalidations));
            }
            if (adapter::guardedScriptReads)
                Log("GuardedReads revision=1 cumulative=1 faults=%llu",
                    static_cast<unsigned long long>(adapter::guardedReadFaults));
            if (batchHandWrites) {
                const auto& c=adapter::HandWriteCounts();
                Log("HandWriteBatch revision=1 cumulative=1 commits=%llu rangeQueries=%llu writes=%llu failures=%llu",
                    static_cast<unsigned long long>(c.commits),static_cast<unsigned long long>(c.rangeQueries),
                    static_cast<unsigned long long>(c.writes),static_cast<unsigned long long>(c.failures));
            }
            t.milliseconds={};t.calls={};t.presents=0;t.since=t.last;t.intervals={};
        }
    }
    return presentResult;
}
HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* swapchain,UINT count,UINT width,UINT height,DXGI_FORMAT format,UINT flags) {
    Log("ResizeBuffers swapchain=%p size=%ux%u format=%u",swapchain,width,height,static_cast<unsigned>(format));
    bool owned=false,onGame=false;
    if (demo) {
        const DWORD owner=demo->ownerThread.load(std::memory_order_acquire);
        if (owner && swapchain==demo->ownerSwapchain.load(std::memory_order_acquire)) {
            const DWORD current=GetCurrentThreadId();
            onGame=current==worldDrawThread.load(std::memory_order_acquire);
            // Threaded UE3 resizes with its render thread suspended, or from a
            // render thread it has just recreated; either way nothing renders.
            if (current==owner || threadedRender) owned=true;
            else if (!demo->travelling.load(std::memory_order_acquire)) RequestThreadFailure("owned swapchain ResizeBuffers");
        }
    }
    if (owned) {
        demo->gpuTiming.End(demo->backend.Context(),false);
        ++demo->resizeGeneration;
        if (onGame) {
            CancelMenuPointer(); demo->menu.CancelInput();
            demo->hud.Reset();
            if (demo->handsBridge) {
                demo->script.Write(demo->handsBridge,L"NativeHudMask",0);
                demo->script.Invoke(demo->handsBridge,demo->script.FindFunction(demo->handsBridge,L"SuspendSpatialHUD"),nullptr);
            }
            demo->pending=false; demo->atlasReady=false;
        } else demo->resizeNotices.fetch_add(1,std::memory_order_acq_rel);
        demo->blit.OnResize();
        demo->eyeAtlasView.Reset();
        demo->eyeAtlas.Reset();
        dlss.Reset(); demo->render.sceneDepth.Reset(); demo->render.eyeDepth={};
        demo->gamepad.Cancel();
        // A frame built for the old surface can never sample the resized one.
        // No eye image has been rendered before Present, so this ends zero layers.
        if (demo->render.xrPending) {
            if (!demo->backend.EndFrame()) {
                Log("XR resize frame cancellation failed: %s",demo->backend.LastError().c_str()); demo->failed=true;
            }
            demo->render.xrPending=false;
        }
        demo->render.packet.atlasReady=false;
        // Keep the HMD reference: changing window size is not a user recenter.
    }
    const HRESULT result=originalResize(swapchain,count,width,height,format,flags);
    if (owned && SUCCEEDED(result)) {
        DXGI_SWAP_CHAIN_DESC resized{};
        if (SUCCEEDED(swapchain->GetDesc(&resized))) {
            demo->width=resized.BufferDesc.Width; demo->height=resized.BufferDesc.Height;
        }
    }
    Log("ResizeBuffers result=%lx",static_cast<unsigned long>(result));
    return result;
}
void STDMETHODCALLTYPE HookClearDepth(ID3D11DeviceContext* context,ID3D11DepthStencilView* view,UINT flags,FLOAT depth,UINT8 stencil) {
    if (OnRenderCommandThread() && foregroundDepth.Filter(context,view,flags,depth,stencil) &&
        Interesting(++preservedForegroundDepth))
        Log("Foreground world depth preserved count=%llu",static_cast<unsigned long long>(preservedForegroundDepth));
    if (!flags) return;
    originalClearDepth(context,view,flags,depth,stencil);
    if ((flags&D3D11_CLEAR_DEPTH) && eyeMask.Enabled() && context==gameContext && OnRenderCommandThread())
        eyeMask.AfterClear(context,view,depth,nullptr,originalSetTargets,originalDraw);
}
// D3D11 RHIClear (0xcb60e0, RHI slot 0x7b8: rhi, bClearColor, color, bClearDepth,
// depth, bClearStencil, stencil) clears with ClearDepthStencilView only when the
// viewport covers the whole target; otherwise it draws a clear quad. In
// single-pass every eye clear covers half the two-eye target, so the foreground
// depth clear never reached HookClearDepth and DLSS lost world depth: its
// motion vectors treated the world as infinitely far, which is right for head
// rotation only, so the image softened while moving. Eye clears go through the
// same guard here.
using RhiClearFn=void(*)(void*,std::uint32_t,const float*,std::uint32_t,float,std::uint32_t,std::uint32_t);
RhiClearFn originalRhiClear=nullptr;
std::uint64_t preservedEyeDepth=0;
void HookRhiClear(void* rhi,std::uint32_t clearColor,const float* color,std::uint32_t clearDepth,float depth,
                  std::uint32_t clearStencil,std::uint32_t stencil) {
    if (clearDepth && gameContext && OnRenderCommandThread()) {
        ComPtr<ID3D11RenderTargetView> target; ComPtr<ID3D11DepthStencilView> bound;
        gameContext->OMGetRenderTargets(1,&target,&bound);
        UINT flags=D3D11_CLEAR_DEPTH|(clearStencil ? D3D11_CLEAR_STENCIL : 0u);
        const bool kept=bound && foregroundDepth.Filter(gameContext,bound.Get(),flags,depth,static_cast<UINT8>(stencil))
            && !(flags&D3D11_CLEAR_DEPTH);
        if (kept) {
            clearDepth=0;
            if (Interesting(++preservedEyeDepth)) Log("SinglePass eye world depth preserved count=%llu",
                static_cast<unsigned long long>(preservedEyeDepth));
            if (!clearColor && !clearStencil) return;
        }
    }
    // The clear quad covers the viewport: the eye mask goes into the eyes it covered.
    ComPtr<ID3D11DepthStencilView> masked;
    D3D11_VIEWPORT viewport{}; UINT viewports=1;
    if (clearDepth && eyeMask.Enabled() && gameContext && OnRenderCommandThread()) {
        gameContext->OMGetRenderTargets(0,nullptr,&masked);
        gameContext->RSGetViewports(&viewports,&viewport);
    }
    originalRhiClear(rhi,clearColor,color,clearDepth,depth,clearStencil,stencil);
    if (masked && viewports==1)
        eyeMask.AfterClear(gameContext,masked.Get(),depth,&viewport,originalSetTargets,originalDraw);
}
void STDMETHODCALLTYPE HookClearColor(ID3D11DeviceContext* context,ID3D11RenderTargetView* view,const FLOAT* rgba) {
    if (!OnHudRenderThread() && rgba && rgba[0]==0 && rgba[1]==0 && rgba[2]==0 && rgba[3]==0 && view &&
        Interesting(++hudClearsOffThread))
        Log("HUD transparent clear outside render command thread count=%llu thread=%lu executing=%lu draining=%lu",
            static_cast<unsigned long long>(hudClearsOffThread),GetCurrentThreadId(),renderQueue.ExecutingThread(),
            renderQueue.DrainingThread());
    if (OnHudRenderThread()) {
        if (renderQueue.Threaded() && hudTraceClears<24 && rgba) {
            D3D11_TEXTURE2D_DESC d{};
            if (HudSizeTarget(view,d)) {
                ComPtr<ID3D11Resource> r;view->GetResource(&r);
                Log("HUD trace clear=%llu target=%p size=%ux%u format=%u rgba=%.3f,%.3f,%.3f,%.3f",
                    static_cast<unsigned long long>(++hudTraceClears),r.Get(),d.Width,d.Height,d.Format,rgba[0],rgba[1],rgba[2],rgba[3]);
            }
        }
        if(selectorDiagnostics && selectorClears<64) TraceSelectorTarget(context,view,"clear",false,rgba);
        hudTextAlpha.Clear(context,view,rgba);
    }
    originalClearColor(context,view,rgba);
}
// DLSS: remember the depth target bound with the HDR scene colour (world and
// foreground passes) at least as large as the eye image.
void NoteSceneDepth(UINT count,ID3D11RenderTargetView* const* targets,ID3D11DepthStencilView* depth) {
    static ID3D11DepthStencilView* lastView=nullptr;
    if (!depth || count<1 || !targets || !targets[0]) return;
    if (depth==lastView && demo->render.sceneDepth) return;
    ComPtr<ID3D11Resource> colorResource,depthResource;
    targets[0]->GetResource(&colorResource); depth->GetResource(&depthResource);
    ComPtr<ID3D11Texture2D> colorTexture,depthTexture;
    if (FAILED(colorResource.As(&colorTexture)) || FAILED(depthResource.As(&depthTexture))) return;
    D3D11_TEXTURE2D_DESC c{},d{}; colorTexture->GetDesc(&c); depthTexture->GetDesc(&d);
    if (c.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT || c.SampleDesc.Count!=1 || d.SampleDesc.Count!=1) return;
    if (d.Format!=DXGI_FORMAT_R24G8_TYPELESS && d.Format!=DXGI_FORMAT_D24_UNORM_S8_UINT) return;
    if (d.Width<demo->width.load() || d.Height<demo->height.load()) return;
    lastView=depth;
    demo->render.sceneDepth=depthTexture;
}
void STDMETHODCALLTYPE HookSetTargets(ID3D11DeviceContext* context,UINT count,ID3D11RenderTargetView* const* targets,ID3D11DepthStencilView* depth) {
    if (singlePass) gameContext=context;
    if (OnHudRenderThread()) {
        if (renderQueue.Threaded() && hudTraceBinds<24 && count>=1 && targets && targets[0]) {
            D3D11_TEXTURE2D_DESC d{};
            if (HudSizeTarget(targets[0],d)) {
                ComPtr<ID3D11Resource> r;targets[0]->GetResource(&r);
                Log("HUD trace bind=%llu target=%p size=%ux%u format=%u",static_cast<unsigned long long>(++hudTraceBinds),
                    r.Get(),d.Width,d.Height,d.Format);
            }
        }
        hudTextAlpha.Targets(context,count,targets);
        if (hudTextAlpha.boundClaims>hudLoggedClaims && hudLoggedClaims<16) {
            hudLoggedClaims=hudTextAlpha.boundClaims;
            Log("HUD text alpha bind-time registration claims=%llu slot=%u",
                static_cast<unsigned long long>(hudTextAlpha.boundClaims),hudTextAlpha.lastClaimIndex);
        }
        if (demo && dlss.Active()) NoteSceneDepth(count,targets,depth);
    }
    originalSetTargets(context,count,targets,depth);
    // Every bind on the game's context, whichever thread issues it, so the
    // mod's own passes on that context always take the pattern off.
    if (gazeVrs.Enabled() && context==gameContext) gazeVrs.Targets(context,count,targets,depth);
}
void STDMETHODCALLTYPE HookDrawIndexed(ID3D11DeviceContext* context,UINT count,UINT start,INT base) {
    adapter::HudTextAlpha::DrawScope alpha;
    if (OnHudRenderThread()) {
        hudTextAlpha.BeforeDraw(context,alpha);
        if(selectorDiagnostics && selectorDraws<64) {
            ComPtr<ID3D11RenderTargetView> target;context->OMGetRenderTargets(1,&target,nullptr);
            TraceSelectorTarget(context,target.Get(),"draw-indexed",alpha.context!=nullptr);
        }
    }
    if (alpha.context && Interesting(++hudAlphaDraws)) Log("HUD text alpha corrected draw=%llu",static_cast<unsigned long long>(hudAlphaDraws));
    if (leftQueryConstantsPending && leftOcclusionTests.load(std::memory_order_relaxed)) {
        leftQueryConstantsPending=false;
        ID3D11Buffer* bound=nullptr; context->VSGetConstantBuffers(1,1,&bound);
        ComPtr<ID3D11Buffer> constants; constants.Attach(bound);
        D3D11_BUFFER_DESC d{}; if (constants) constants->GetDesc(&d);
        if (constants && d.ByteWidth>=leftQueryConstants.size()) {
            if (d.Usage==D3D11_USAGE_DYNAMIC) {
                D3D11_MAPPED_SUBRESOURCE map{};
                if (SUCCEEDED(context->Map(constants.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&map))) {
                    std::memcpy(map.pData,leftQueryConstants.data(),leftQueryConstants.size()); context->Unmap(constants.Get(),0);
                }
            } else context->UpdateSubresource(constants.Get(),0,nullptr,leftQueryConstants.data(),0,0);
            if (Interesting(++queryConstantWrites)) Log("SinglePass left-eye query constants written count=%llu",
                static_cast<unsigned long long>(queryConstantWrites));
        }
    }
    if (sharedDraws.Active() && context==gameContext) { sharedDraws.Draw([&] { originalDrawIndexed(context,count,start,base); }); return; }
    originalDrawIndexed(context,count,start,base);
}
// KFGame's FBatchedElements quad path (0x8bc6cd) calls RHI slot 0x758.
// The D3D11 DrawPrimitiveUP backend (0xcc1e60) ends at context slot 13,
// Draw, rather than DrawIndexed. Texture tiles need the same owned-target
// alpha repair as indexed glyph/mesh batches; otherwise only opaque marks
// contribute coverage to a transparent selector surface.
void STDMETHODCALLTYPE HookDraw(ID3D11DeviceContext* context,UINT count,UINT start) {
    adapter::HudTextAlpha::DrawScope alpha;
    if(OnHudRenderThread()) {
        hudTextAlpha.BeforeDraw(context,alpha);
        if(selectorDiagnostics && selectorDraws<64) {
            ComPtr<ID3D11RenderTargetView> target;context->OMGetRenderTargets(1,&target,nullptr);
            TraceSelectorTarget(context,target.Get(),"draw",alpha.context!=nullptr);
        }
    }
    if (sharedDraws.Active() && context==gameContext) { sharedDraws.Draw([&] { originalDraw(context,count,start); }); return; }
    originalDraw(context,count,start);
}
using DrawIndexedInstanced=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,UINT,UINT,INT,UINT);
DrawIndexedInstanced originalDrawIndexedInstanced=nullptr;
void STDMETHODCALLTYPE HookDrawIndexedInstanced(ID3D11DeviceContext* context,UINT count,UINT instances,UINT start,INT base,UINT first) {
    if (sharedDraws.Active() && context==gameContext) { sharedDraws.Draw([&] { originalDrawIndexedInstanced(context,count,instances,start,base,first); }); return; }
    originalDrawIndexedInstanced(context,count,instances,start,base,first);
}
using DrawInstanced=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,UINT,UINT,UINT);
DrawInstanced originalDrawInstanced=nullptr;
void STDMETHODCALLTYPE HookDrawInstanced(ID3D11DeviceContext* context,UINT count,UINT instances,UINT start,UINT first) {
    if (sharedDraws.Active() && context==gameContext) { sharedDraws.Draw([&] { originalDrawInstanced(context,count,instances,start,first); }); return; }
    originalDrawInstanced(context,count,instances,start,first);
}
using CreatePixelShaderFn=HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,const void*,SIZE_T,ID3D11ClassLinkage*,ID3D11PixelShader**);
CreatePixelShaderFn originalCreatePixelShader=nullptr;
HRESULT STDMETHODCALLTYPE HookCreatePixelShader(ID3D11Device* device,const void* code,SIZE_T size,ID3D11ClassLinkage* linkage,ID3D11PixelShader** shader) {
    const HRESULT result=originalCreatePixelShader(device,code,size,linkage,shader);
    if (SUCCEEDED(result) && shader && *shader) adapter::SharedDraws::Remember(*shader,code,size);
    return result;
}
using CreateVertexShaderFn=HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*,const void*,SIZE_T,ID3D11ClassLinkage*,ID3D11VertexShader**);
CreateVertexShaderFn originalCreateVertexShader=nullptr;
HRESULT STDMETHODCALLTYPE HookCreateVertexShader(ID3D11Device* device,const void* code,SIZE_T size,ID3D11ClassLinkage* linkage,ID3D11VertexShader** shader) {
    const HRESULT result=originalCreateVertexShader(device,code,size,linkage,shader);
    if (SUCCEEDED(result) && shader && *shader) adapter::SharedDraws::Remember(*shader,code,size);
    return result;
}
// FSceneRenderer lighting for one depth-priority group (KFGame.exe 0x911620):
// renderer, DPG, accumulated result flags. Views TArray: data +0x6c, count
// +0x74; FViewInfo stride 0x1380 (base pass loop, 0x90fbd2).
using RenderLightingFn=void(*)(void*,std::int32_t,std::uint32_t*);
RenderLightingFn originalRenderLighting=nullptr;
void HookRenderLighting(void* renderer,std::int32_t dpg,std::uint32_t* flags) {
    constexpr std::size_t viewsData=0x6c, viewsCount=0x74, viewStride=0x1380;
    if (singlePass && !singlePassStockLighting && renderer && dpg==1) {
        auto* base=static_cast<std::byte*>(renderer);
        std::byte* views=nullptr;std::int32_t count=0;
        std::memcpy(&views,base+viewsData,sizeof(views));std::memcpy(&count,base+viewsCount,sizeof(count));
        if (views && (count==2 || count==4)) {
            // Restore the renderer's own view array on every exit path.
            struct Restore {
                std::byte* base; std::byte* views; std::int32_t count;
                ~Restore() { std::memcpy(base+0x6c,&views,sizeof(views));std::memcpy(base+0x74,&count,sizeof(count)); }
            } restore{base,views,count};
            for (std::int32_t i=0;i<count;++i) {
                std::byte* one=views+static_cast<std::size_t>(i)*viewStride;
                const std::int32_t single=1;
                std::memcpy(base+viewsData,&one,sizeof(one));std::memcpy(base+viewsCount,&single,sizeof(single));
                originalRenderLighting(renderer,dpg,flags);
            }
            if (Interesting(++singlePassLightingSplits))
                Log("SinglePass lighting split count=%llu views=%d",static_cast<unsigned long long>(singlePassLightingSplits),count);
            return;
        }
    }
    originalRenderLighting(renderer,dpg,flags);
}
// FSceneRenderer::InitViews (KFGame.exe 0x909480). With one view and two
// settings gates (0x1fbafec == 0, 0x1ec2388 != 0) KF2 replaces the stock
// UE3 visibility code with its own path (0x3669a0 -> 0x36b210); any other view
// count falls back to the stock path, which mishandles the mod's unlit
// surfaces and flickers the second view. For a single-pass pair, run KF2's own
// path for both views: per view visibility (0x36b490) and setup (0x360a30) and
// the four per-DPG translucency sorts (0x950320), then the family steps once
// (0x904df0, the 0x8f95e0-gated shadow setup 0x949970 over both views, and
// the tail 0x8c2a20 whose result is returned).
using InitViewsFn=std::uint64_t(*)(void*);
InitViewsFn originalInitViews=nullptr;
std::uint64_t singlePassVisibilityPairs=0, singlePassHiZOff=0;
// Render thread: the FViewInfo array of the current stereo renderer (two
// views, or quad views' four: left, right, inner left, inner right), or null.
std::byte* singlePassPairViews=nullptr;
int singlePassViewCount=0;
// DrawDenormalizedQuad (0x8e1bb0): X, Y, SizeX, SizeY, U, V, SizeU, SizeV,
// TargetSizeX, TargetSizeY, TextureSizeX, TextureSizeY, ClipZ. Positions are
// pixels relative to the viewport. Some KF2 passes (SPH fluid gore, the
// directional moonlight) set the viewport to the view rectangle but pass the
// view's own RenderTargetX as X. That only works for a view at x=0: the right
// eye's quads landed just past its viewport and never drew. Such quads are
// moved back while the viewport is exactly the right eye's rectangle.
using QuadFn=void(*)(float,float,float,float,float,float,float,float,
                     std::uint32_t,std::uint32_t,std::uint32_t,std::uint32_t,float);
QuadFn originalQuad=nullptr;
std::uint64_t rightEyeQuadFixes=0;
void HookQuad(float x,float y,float sizeX,float sizeY,float u,float v,float sizeU,float sizeV,
              std::uint32_t targetX,std::uint32_t targetY,std::uint32_t textureX,std::uint32_t textureY,float clipZ) {
    if (std::byte* views=singlePassPairViews; views && gameContext) {
        for (int i=1;i<singlePassViewCount;++i) {
            std::int32_t rx=0,ry=0; std::uint32_t w=0,h=0;
            std::byte* right=views+i*0x1380;
            std::memcpy(&rx,right+0x6c,4);std::memcpy(&ry,right+0x70,4);
            std::memcpy(&w,right+0x74,4);std::memcpy(&h,right+0x78,4);
            if ((rx<=0 && ry<=0) || targetX!=w || targetY!=h || std::fabs(x-static_cast<float>(rx))>=0.5f ||
                (singlePassViewCount>2 && std::fabs(y-static_cast<float>(ry))>=0.5f)) continue;
            D3D11_VIEWPORT viewport{}; UINT viewports=1;
            gameContext->RSGetViewports(&viewports,&viewport);
            if (viewports==1 && std::fabs(viewport.TopLeftX-static_cast<float>(rx))<0.5f &&
                std::fabs(viewport.TopLeftY-static_cast<float>(ry))<0.5f && std::fabs(viewport.Width-static_cast<float>(w))<0.5f) {
                x-=static_cast<float>(rx); y-=static_cast<float>(ry);
                if (Interesting(++rightEyeQuadFixes)) Log("SinglePass right-eye quad moved into its viewport count=%llu",
                    static_cast<unsigned long long>(rightEyeQuadFixes));
                break;
            }
        }
    }
    originalQuad(x,y,sizeX,sizeY,u,v,sizeU,sizeV,targetX,targetY,textureX,textureY,clipZ);
}
// Shadow projection for one light (0x935340: renderer, light, shadow list
// TArray<FProjectedShadowInfo*>*, ...). Whole-scene shadows such as the
// moonlight are fitted to one dependent view (shadow+0xa0) and carry a fade
// per view (FadeAlphas: inline TArray, storage +0x518, heap pointer +0x520,
// count +0x528) sized for that view alone. The projection loop skips views
// other than the dependent one and reads FadeAlphas[view index], so the right
// eye had no moonlight shadows. The eyes are 6 cm apart, so the left eye's
// shadow also covers the right: while it projects, it has no dependent view
// and a two-view fade array (a local buffer) holding the left eye's fade.
using ShadowProjectionFn=std::uint64_t(*)(void*,void*,void*,std::uint64_t,std::uint64_t);
ShadowProjectionFn originalShadowProjection=nullptr;
std::uint64_t sharedEyeShadows=0;
std::uint64_t HookShadowProjection(void* renderer,void* light,void* list,std::uint64_t dpg,std::uint64_t flag) {
    constexpr int kMax=32;
    // Right eye relevance: VisibleLightInfos (view+0x9f8, stride 0xc4) of the
    // light (+0x17c id), ProjectedShadowViewRelevance dwords (+0xb4 data, +0xbc
    // count) indexed by the shadow id (+0xa8); the projection (0x9313f0) needs
    // bit 8 and the DPG bit, which setup left clear for a left-eye shadow.
    struct Other {
        std::byte* info=nullptr; std::uint32_t* relevance=nullptr; std::int32_t relevanceCount=0;
        std::uint32_t oldValue=0; bool swapped=false; std::uint32_t local[64];
    };
    struct Saved {
        std::byte* shadow; void* dependent; float* fades; std::int32_t count; float fade[4];
        std::int32_t id; Other other[3];
    };
    Saved saved[kMax]; int savedCount=0;
    if (std::byte* views=singlePassPairViews; views && list) {
        std::byte** shadows=nullptr; std::int32_t count=0;
        std::memcpy(&shadows,list,sizeof(shadows));std::memcpy(&count,static_cast<std::byte*>(list)+8,sizeof(count));
        for (std::int32_t i=0;shadows && i<count && savedCount<kMax;++i) {
            std::byte* shadow=shadows[i];
            if (!shadow) continue;
            void* dependent=nullptr; float* fades=nullptr; std::int32_t fadeCount=0;
            std::memcpy(&dependent,shadow+0xa0,sizeof(dependent));
            std::memcpy(&fades,shadow+0x520,sizeof(fades));std::memcpy(&fadeCount,shadow+0x528,sizeof(fadeCount));
            if (dependent!=views) continue;
            if (fadeCount<1) continue;
            const float left=(fades ? fades : reinterpret_cast<float*>(shadow+0x518))[0];
            Saved& entry=saved[savedCount++];
            entry.shadow=shadow; entry.dependent=dependent; entry.fades=fades; entry.count=fadeCount; entry.id=-1;
            for (float& f:entry.fade) f=left;
            for (auto& other:entry.other) { other.info=nullptr; other.swapped=false; }
            std::int32_t lightId=-1,id=-1;
            std::memcpy(&lightId,static_cast<std::byte*>(light)+0x17c,sizeof(lightId));
            std::memcpy(&id,shadow+0xa8,sizeof(id));
            entry.id=id;
            std::byte* leftInfos=nullptr; std::int32_t leftInfoCount=0;
            std::memcpy(&leftInfos,views+0x9f8,sizeof(leftInfos));
            std::memcpy(&leftInfoCount,views+0xa00,sizeof(leftInfoCount));
            if (lightId>=0 && id>=0 && leftInfos && lightId<leftInfoCount) {
                std::uint32_t* leftRel=nullptr; std::int32_t leftCount=0;
                std::memcpy(&leftRel,leftInfos+lightId*0xc4+0xb4,sizeof(leftRel));
                std::memcpy(&leftCount,leftInfos+lightId*0xc4+0xbc,sizeof(leftCount));
                for (int v=1;leftRel && id<leftCount && v<singlePassViewCount;++v) {
                    std::byte* infos=nullptr; std::int32_t infoCount=0;
                    std::memcpy(&infos,views+v*0x1380+0x9f8,sizeof(infos));
                    std::memcpy(&infoCount,views+v*0x1380+0xa00,sizeof(infoCount));
                    if (!infos || lightId>=infoCount) continue;
                    Other& other=entry.other[v-1];
                    std::byte* rightInfo=infos+lightId*0xc4;
                    std::uint32_t* rightRel=nullptr; std::int32_t rightCount=0;
                    std::memcpy(&rightRel,rightInfo+0xb4,sizeof(rightRel));std::memcpy(&rightCount,rightInfo+0xbc,sizeof(rightCount));
                    other.info=rightInfo; other.relevance=rightRel; other.relevanceCount=rightCount;
                    if (rightRel && id<rightCount) {
                        other.oldValue=rightRel[id]; rightRel[id]=leftRel[id];
                    } else if (leftCount<=64) {
                        for (std::int32_t k=0;k<leftCount;++k) other.local[k]=rightRel && k<rightCount ? rightRel[k] : 0;
                        other.local[id]=leftRel[id]; other.swapped=true;
                        std::uint32_t* local=other.local;
                        std::memcpy(rightInfo+0xb4,&local,sizeof(local));std::memcpy(rightInfo+0xbc,&leftCount,sizeof(leftCount));
                    } else other.info=nullptr;
                }
            }
            float* fade=entry.fade; const std::int32_t all=singlePassViewCount; void* none=nullptr;
            std::memcpy(shadow+0xa0,&none,sizeof(none));
            std::memcpy(shadow+0x520,&fade,sizeof(fade));
            std::memcpy(shadow+0x528,&all,sizeof(all));
        }
        if (savedCount && Interesting(++sharedEyeShadows))
            Log("SinglePass left-eye shadow projected into both eyes count=%llu shadows=%d",
                static_cast<unsigned long long>(sharedEyeShadows),savedCount);
    }
    struct Restore {
        Saved* saved; int count;
        ~Restore() {
            for (int i=count-1;i>=0;--i) {
                std::byte* shadow=saved[i].shadow;
                std::memcpy(shadow+0xa0,&saved[i].dependent,sizeof(void*));
                std::memcpy(shadow+0x520,&saved[i].fades,sizeof(float*));
                std::memcpy(shadow+0x528,&saved[i].count,sizeof(std::int32_t));
                for (auto& other:saved[i].other) if (other.info) {
                    if (other.swapped) {
                        std::memcpy(other.info+0xb4,&other.relevance,sizeof(std::uint32_t*));
                        std::memcpy(other.info+0xbc,&other.relevanceCount,sizeof(std::int32_t));
                    } else other.relevance[saved[i].id]=other.oldValue;
                }
            }
        }
    } restore{saved,savedCount};
    return originalShadowProjection(renderer,light,list,dpg,flag);
}
// NVIDIA HBAO+ (GFSDK_SSAO). KF2's D3D11 RHI (0xcd03b0: rhi, depth, view
// projection, settings, output) fills GFSDK_SSAO_InputData_D3D11 with the
// input viewport disabled (+0x4c Enable, TopLeftX, TopLeftY, Width, Height,
// MinDepth, MaxDepth), so each eye's call covered the whole two-eye depth
// buffer. In a single-pass pair the eye is identified by its projection
// (input+4, FViewInfo+0xc0) and HBAO+ gets that eye's rectangle. HBAO+ 2.x
// takes the output render target view directly (RenderAO: context, input,
// parameters, output RTV, mask); KF2's output is the R11G11B10 AO target.
// RenderAO is slot 2 of the context at rhi+0x827c0.
using RenderAoFn=std::int32_t(*)(void*,void*,void*,const void*,const void*,std::uint32_t);
RenderAoFn originalRenderAo=nullptr;
std::uint64_t hbaoCalls[3]{}, hbaoLogs=0;
std::int32_t HookRenderAoInner(void* self,void* context,void* input,const void* params,const void* output,std::uint32_t mask);
std::int32_t HookRenderAo(void* self,void* context,void* input,const void* params,const void* output,std::uint32_t mask) {
    return HookRenderAoInner(self,context,input,params,output,mask);
}
// HBAO+ 2.x writes its output across the whole render target whatever the
// input viewport, so in a two-eye target each eye's call overwrote the other
// eye's half. Each eye renders into a scratch copy of the target and only its
// own rectangle is copied back. The output argument is checked as a render
// target view before it is used.
ID3D11RenderTargetView* QueryRenderTargetView(const void* object) {
    ID3D11RenderTargetView* view=nullptr;
    if (!object) return nullptr;
    __try {
        auto* unknown=static_cast<IUnknown*>(const_cast<void*>(object));
        if (FAILED(unknown->QueryInterface(__uuidof(ID3D11RenderTargetView),reinterpret_cast<void**>(&view)))) view=nullptr;
    } __except(EXCEPTION_EXECUTE_HANDLER) { view=nullptr; }
    return view;
}
int hbaoOthersDone=0; std::uint64_t hbaoBothEyes=0;
bool hbaoDepthCopied=false; // This AO pass already copied the whole depth.
ComPtr<ID3D11Texture2D> hbaoScratch; ComPtr<ID3D11RenderTargetView> hbaoScratchView;
ID3D11RenderTargetView* hbaoScratchSource=nullptr; std::uint64_t hbaoIsolated=0;
// HBAO+ sets D3D11 state directly, behind the RHI's state cache. The calls
// this adapter adds run in a private context state, so the game's state
// comes back exactly.
ComPtr<ID3DDeviceContextState> hbaoPrivateState; bool hbaoPrivateStateFailed=false; std::uint64_t hbaoStateSwaps=0;
std::int32_t RenderAoIsolated(void* self,void* context,void* input,const void* params,const void* output,std::uint32_t mask) {
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (context && SUCCEEDED(static_cast<ID3D11DeviceContext*>(context)->QueryInterface(IID_PPV_ARGS(&ctx1)))) {
        if (!hbaoPrivateState && !hbaoPrivateStateFailed) {
            ComPtr<ID3D11Device> device; ctx1->GetDevice(&device);
            ComPtr<ID3D11Device1> device1;
            if (device && SUCCEEDED(device.As(&device1))) {
                const D3D_FEATURE_LEVEL level=(std::min)(device->GetFeatureLevel(),D3D_FEATURE_LEVEL_11_1);
                const UINT flags=(device->GetCreationFlags()&D3D11_CREATE_DEVICE_SINGLETHREADED)
                    ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0u;
                if (FAILED(device1->CreateDeviceContextState(flags,&level,1,D3D11_SDK_VERSION,__uuidof(ID3D11Device),nullptr,&hbaoPrivateState)))
                    hbaoPrivateState.Reset();
            }
            hbaoPrivateStateFailed=!hbaoPrivateState;
            if (hbaoPrivateStateFailed) Log("SinglePass HBAO+ private state unavailable");
        }
        if (hbaoPrivateState) {
            ComPtr<ID3DDeviceContextState> gameState;
            ctx1->SwapDeviceContextState(hbaoPrivateState.Get(),&gameState);
            const auto result=originalRenderAo(self,context,input,params,output,mask);
            ctx1->SwapDeviceContextState(gameState.Get(),nullptr);
            if (Interesting(++hbaoStateSwaps)) Log("SinglePass HBAO+ game state restored count=%llu",static_cast<unsigned long long>(hbaoStateSwaps));
            return result;
        }
    }
    return originalRenderAo(self,context,input,params,output,mask);
}
ComPtr<ID3D11Texture2D> hbaoDepthFull, hbaoDepthEye, hbaoEyeOut;
ComPtr<ID3D11ShaderResourceView> hbaoDepthEyeView; ComPtr<ID3D11RenderTargetView> hbaoEyeOutView;
bool HbaoOffsetEye(void* self,ID3D11DeviceContext* ctx,std::byte* in,const void* params,std::uint32_t mask,
                   ID3D11Texture2D* target,ID3D11RenderTargetView* rtv,const std::int32_t rect[4],std::int32_t& result) {
    ID3D11ShaderResourceView* depthView=nullptr; std::memcpy(&depthView,in+0x68,sizeof(depthView));
    if (!depthView) return false;
    ComPtr<ID3D11Resource> depthResource; depthView->GetResource(&depthResource);
    ComPtr<ID3D11Texture2D> depth; if (!depthResource || FAILED(depthResource.As(&depth))) return false;
    ComPtr<ID3D11Device> device; ctx->GetDevice(&device); if (!device) return false;
    D3D11_TEXTURE2D_DESC dd{}; depth->GetDesc(&dd);
    D3D11_TEXTURE2D_DESC td{}; target->GetDesc(&td);
    const UINT w=static_cast<UINT>(rect[2]), h=static_cast<UINT>(rect[3]);
    if (dd.SampleDesc.Count!=1 || static_cast<UINT>(rect[0])+w>dd.Width || static_cast<UINT>(rect[1])+h>dd.Height) return false;
    const auto plain=[&](D3D11_TEXTURE2D_DESC c,UINT width,UINT height,UINT bind) {
        c.Width=width; c.Height=height; c.MipLevels=1; c.ArraySize=1; c.SampleDesc={1,0};
        c.Usage=D3D11_USAGE_DEFAULT; c.BindFlags=bind; c.CPUAccessFlags=0; c.MiscFlags=0; return c;
    };
    D3D11_TEXTURE2D_DESC have{};
    if (hbaoDepthFull) hbaoDepthFull->GetDesc(&have);
    if (!hbaoDepthFull || have.Width!=dd.Width || have.Height!=dd.Height || have.Format!=dd.Format) {
        hbaoDepthFull.Reset();
        const auto c=plain(dd,dd.Width,dd.Height,D3D11_BIND_SHADER_RESOURCE);
        if (FAILED(device->CreateTexture2D(&c,nullptr,&hbaoDepthFull))) return false;
    }
    have={}; if (hbaoDepthEye) hbaoDepthEye->GetDesc(&have);
    if (!hbaoDepthEye || have.Width!=w || have.Height!=h || have.Format!=dd.Format) {
        hbaoDepthEye.Reset(); hbaoDepthEyeView.Reset();
        const auto c=plain(dd,w,h,D3D11_BIND_SHADER_RESOURCE);
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{}; depthView->GetDesc(&vd);
        if (FAILED(device->CreateTexture2D(&c,nullptr,&hbaoDepthEye))
            || FAILED(device->CreateShaderResourceView(hbaoDepthEye.Get(),&vd,&hbaoDepthEyeView))) { hbaoDepthEye.Reset(); return false; }
    }
    have={}; if (hbaoEyeOut) hbaoEyeOut->GetDesc(&have);
    if (!hbaoEyeOut || have.Width!=w || have.Height!=h || have.Format!=td.Format) {
        hbaoEyeOut.Reset(); hbaoEyeOutView.Reset();
        const auto c=plain(td,w,h,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE);
        D3D11_RENDER_TARGET_VIEW_DESC vd{}; rtv->GetDesc(&vd);
        if (FAILED(device->CreateTexture2D(&c,nullptr,&hbaoEyeOut))
            || FAILED(device->CreateRenderTargetView(hbaoEyeOut.Get(),&vd,&hbaoEyeOutView))) { hbaoEyeOut.Reset(); return false; }
    }
    const D3D11_BOX box{static_cast<UINT>(rect[0]),static_cast<UINT>(rect[1]),0,static_cast<UINT>(rect[0])+w,static_cast<UINT>(rect[1])+h,1};
    const D3D11_BOX origin{0,0,0,w,h,1};
    if (!hbaoDepthCopied) ctx->CopyResource(hbaoDepthFull.Get(),depth.Get());
    hbaoDepthCopied=true;
    ctx->CopySubresourceRegion(hbaoDepthEye.Get(),0,0,0,0,hbaoDepthFull.Get(),0,&box);
    ctx->CopySubresourceRegion(hbaoEyeOut.Get(),0,0,0,0,target,0,&box);
    std::byte saved[0x18]; std::memcpy(saved,in+0x4c,sizeof(saved));
    ID3D11ShaderResourceView* eyeView=hbaoDepthEyeView.Get(); std::memcpy(in+0x68,&eyeView,sizeof(eyeView));
    const std::uint32_t viewport[5]{1,0,0,w,h}; std::memcpy(in+0x4c,viewport,sizeof(viewport));
    result=RenderAoIsolated(self,ctx,in,params,hbaoEyeOutView.Get(),mask);
    std::memcpy(in+0x68,&depthView,sizeof(depthView)); std::memcpy(in+0x4c,saved,sizeof(saved));
    ctx->CopySubresourceRegion(target,0,box.left,box.top,0,hbaoEyeOut.Get(),0,&origin);
    return true;
}
std::int32_t HookRenderAoEye(void* self,void* context,void* input,const void* params,const void* output,std::uint32_t mask,
                             const std::int32_t rect[4]) {
    ComPtr<ID3D11RenderTargetView> checked; checked.Attach(QueryRenderTargetView(output));
    auto* rtv=checked.Get();
    auto* ctx=static_cast<ID3D11DeviceContext*>(context);
    ComPtr<ID3D11Resource> resource; if (rtv) rtv->GetResource(&resource);
    ComPtr<ID3D11Texture2D> target; if (resource) resource.As(&target);
    if (!ctx || !target || rect[2]<=0 || rect[3]<=0) return originalRenderAo(self,context,input,params,output,mask);
    D3D11_TEXTURE2D_DESC d{}; target->GetDesc(&d);
    D3D11_TEXTURE2D_DESC have{}; if (hbaoScratch) hbaoScratch->GetDesc(&have);
    if (!hbaoScratch || have.Width!=d.Width || have.Height!=d.Height || have.Format!=d.Format || hbaoScratchSource!=rtv) {
        ComPtr<ID3D11Device> device; ctx->GetDevice(&device);
        D3D11_TEXTURE2D_DESC c=d; c.MipLevels=1; c.ArraySize=1; c.SampleDesc={1,0}; c.Usage=D3D11_USAGE_DEFAULT;
        c.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE; c.CPUAccessFlags=0; c.MiscFlags=0;
        hbaoScratch.Reset(); hbaoScratchView.Reset(); hbaoScratchSource=nullptr;
        D3D11_RENDER_TARGET_VIEW_DESC vd{}; rtv->GetDesc(&vd);
        if (d.SampleDesc.Count!=1 || !device || FAILED(device->CreateTexture2D(&c,nullptr,&hbaoScratch))
            || FAILED(device->CreateRenderTargetView(hbaoScratch.Get(),&vd,&hbaoScratchView))) {
            hbaoScratch.Reset(); hbaoScratchView.Reset();
            return originalRenderAo(self,context,input,params,output,mask);
        }
        hbaoScratchSource=rtv;
    }
    const D3D11_BOX box{static_cast<UINT>(rect[0]),static_cast<UINT>(rect[1]),0,
        static_cast<UINT>(rect[0]+rect[2]),static_cast<UINT>(rect[1]+rect[3]),1};
    std::int32_t result=0;
    if (rect[0]==0 && rect[1]==0) {
        ctx->CopySubresourceRegion(hbaoScratch.Get(),0,0,0,0,target.Get(),0,&box);
        result=RenderAoIsolated(self,context,input,params,hbaoScratchView.Get(),mask);
        ctx->CopySubresourceRegion(target.Get(),0,box.left,box.top,0,hbaoScratch.Get(),0,&box);
    } else {
        // HBAO+ 2.x only applies its result correctly for a viewport at the
        // origin. An eye elsewhere renders as its own frame: its depth copied
        // to the origin of an eye-sized texture (through a full copy, since a
        // depth-stencil resource cannot be copied in part) and an eye-sized
        // output, then copied into the eye's rectangle.
        if (!HbaoOffsetEye(self,ctx,static_cast<std::byte*>(input),params,mask,target.Get(),rtv,rect,result))
            result=originalRenderAo(self,context,input,params,output,mask);
    }
    if (Interesting(++hbaoIsolated)) Log("SinglePass HBAO+ eye output isolated count=%llu target=%ux%u format=%u",
        static_cast<unsigned long long>(hbaoIsolated),d.Width,d.Height,static_cast<unsigned>(d.Format));
    return result;
}
std::int32_t HookRenderAoInner(void* self,void* context,void* input,const void* params,const void* output,std::uint32_t mask) {
    if (std::byte* views=singlePassPairViews; views && input) {
        auto* in=static_cast<std::byte*>(input);
        int eye=-1;
        for (int i=0;i<singlePassViewCount && eye<0;++i) if (std::memcmp(in+4,views+i*0x1380+0xc0,64)==0) eye=i;
        ++hbaoCalls[eye<0 ? 2 : eye ? 1 : 0];
        if (eye>=0) {
            std::byte* view=views+eye*0x1380;
            std::int32_t rect[4]{}; std::memcpy(rect,view+0x6c,sizeof(rect));
            const std::uint32_t viewport[5]{1,static_cast<std::uint32_t>(rect[0]),static_cast<std::uint32_t>(rect[1]),
                static_cast<std::uint32_t>(rect[2]),static_cast<std::uint32_t>(rect[3])};
            const float depth[2]{0.0f,1.0f};
            std::memcpy(in+0x4c,viewport,sizeof(viewport));std::memcpy(in+0x60,depth,sizeof(depth));
            if (hbaoLogs<8 && Interesting(hbaoCalls[0]+hbaoCalls[1]+hbaoCalls[2])) {
                ++hbaoLogs;
                Log("SinglePass HBAO+ per-eye viewport left=%llu right=%llu unmatched=%llu",
                    static_cast<unsigned long long>(hbaoCalls[0]),static_cast<unsigned long long>(hbaoCalls[1]),
                    static_cast<unsigned long long>(hbaoCalls[2]));
            }
            // The game reads the AO target between the left and right eye's
            // calls, while the right half is still clear, so the right eye
            // lost its lighting. The left eye's call renders both eyes (the
            // right with its own projection); the right eye's call is then done.
            if (eye>=1 && hbaoOthersDone>0) { --hbaoOthersDone; return 0; }
            hbaoDepthCopied=false;
            const auto result=HookRenderAoEye(self,context,input,params,output,mask,rect);
            if (eye==0) {
                hbaoOthersDone=0;
                for (int other=1;other<singlePassViewCount;++other) {
                std::byte* right=views+other*0x1380;
                std::int32_t rightRect[4]{}; std::memcpy(rightRect,right+0x6c,sizeof(rightRect));
                std::byte savedProjection[64], savedViewport[0x18];
                std::memcpy(savedProjection,in+4,sizeof(savedProjection)); std::memcpy(savedViewport,in+0x4c,sizeof(savedViewport));
                std::memcpy(in+4,right+0xc0,sizeof(savedProjection));
                const std::uint32_t rightViewport[5]{1,static_cast<std::uint32_t>(rightRect[0]),static_cast<std::uint32_t>(rightRect[1]),
                    static_cast<std::uint32_t>(rightRect[2]),static_cast<std::uint32_t>(rightRect[3])};
                std::memcpy(in+0x4c,rightViewport,sizeof(rightViewport));
                HookRenderAoEye(self,context,input,params,output,mask,rightRect);
                std::memcpy(in+4,savedProjection,sizeof(savedProjection)); std::memcpy(in+0x4c,savedViewport,sizeof(savedViewport));
                ++hbaoOthersDone;
                }
                if (Interesting(++hbaoBothEyes)) Log("SinglePass HBAO+ both eyes before the AO target is read count=%llu",
                    static_cast<unsigned long long>(hbaoBothEyes));
            }
            return result;
        }
        if (hbaoLogs<8 && Interesting(hbaoCalls[0]+hbaoCalls[1]+hbaoCalls[2])) {
            ++hbaoLogs;
            Log("SinglePass HBAO+ per-eye viewport left=%llu right=%llu unmatched=%llu",
                static_cast<unsigned long long>(hbaoCalls[0]),static_cast<unsigned long long>(hbaoCalls[1]),
                static_cast<unsigned long long>(hbaoCalls[2]));
        }
    }
    return originalRenderAo(self,context,input,params,output,mask);
}
using HbaoRhiFn=std::uint64_t(*)(void*,void*,void*,void*,void*);
HbaoRhiFn originalHbaoRhi=nullptr;
std::uint64_t HookHbaoRhi(void* rhi,void* depth,void* projection,void* settings,void* output) {
    static bool patched=false;
    if (!patched && rhi) {
        void* context=nullptr; std::memcpy(&context,static_cast<std::byte*>(rhi)+0x827c0,sizeof(context));
        if (context) {
            patched=true;
            void** table=*static_cast<void***>(context);
            DWORD protect=0;
            if (VirtualProtect(&table[2],sizeof(void*),PAGE_READWRITE,&protect)) {
                originalRenderAo=reinterpret_cast<RenderAoFn>(table[2]);
                table[2]=reinterpret_cast<void*>(&HookRenderAo);
                VirtualProtect(&table[2],sizeof(void*),protect,&protect);
                Log("SinglePass HBAO+ RenderAO hooked context=%p",context);
            }
        }
    }
    return originalHbaoRhi(rhi,depth,projection,settings,output);
}
// Lens flare occlusion material parameter (0x2a50f0: this, primitive, unused,
// view -> valid): reads the view state's coverage of the flare's primitive
// (0x908ad0, occlusion history +0x28) through a per-state cache refreshed by
// the state's last render time. The right eye renders with its late state,
// which runs no queries and whose time never advances, so its headlight
// flares stayed hidden. For the right eye it evaluates with the left eye's
// state (the eyes are 6 cm apart).
using FlareOcclusionFn=std::uint32_t(*)(void*,void*,void*,void*);
FlareOcclusionFn originalFlareOcclusion=nullptr;
std::uint32_t HookFlareOcclusion(void* self,void* primitive,void* unused,void* view) {
    std::byte* views=singlePassPairViews;
    std::byte* other=nullptr;
    for (int i=1;views && i<singlePassViewCount && !other;++i) if (view==static_cast<void*>(views+i*0x1380)) other=views+i*0x1380;
    if (!other) return originalFlareOcclusion(self,primitive,unused,view);
    void* left=nullptr; std::memcpy(&left,views+8,sizeof(left));
    void* right=nullptr; std::memcpy(&right,other+8,sizeof(right));
    if (!left) return originalFlareOcclusion(self,primitive,unused,view);
    std::memcpy(other+8,&left,sizeof(left));
    const auto result=originalFlareOcclusion(self,primitive,unused,view);
    std::memcpy(other+8,&right,sizeof(right));
    return result;
}
// Screen-space reflections, compute path (0x3605d0: renderer; KF2's DX11 path,
// called from 0x36fae0). It binds views[0]'s compute view constants and
// dispatches over the whole scene buffer, and its shader treats that buffer as
// one view, so in single-pass both eyes were traced as one wide image with the
// left eye's camera. For a pair it runs once per eye with that eye as views[0],
// and the dispatch is replaced by the same shader limited to the eye's
// rectangle (StereoReflections.h).
using SsrComputeFn=void(*)(void*);
SsrComputeFn originalSsrCompute=nullptr;
using DispatchFn=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,UINT,UINT,UINT);
DispatchFn originalDispatch=nullptr;
adapter::StereoReflections stereoReflections;
const std::byte* ssrEyeView=nullptr;
std::uint64_t ssrEyeDispatches=0, ssrFallbacks=0;
void STDMETHODCALLTYPE HookDispatch(ID3D11DeviceContext* context,UINT x,UINT y,UINT z) {
    if (const std::byte* view=ssrEyeView) {
        ssrEyeView=nullptr;
        std::int32_t rect[4]{}; std::memcpy(rect,view+0x6c,sizeof(rect));
        const float eye[4]{static_cast<float>(rect[0]),static_cast<float>(rect[1]),static_cast<float>(rect[2]),static_cast<float>(rect[3])};
        ComPtr<ID3D11Device> device; context->GetDevice(&device);
        if (stereoReflections.Ready(device.Get()) && stereoReflections.Dispatch(context,eye,originalDispatch)) {
            if (Interesting(++ssrEyeDispatches)) Log("SinglePass reflections traced per eye count=%llu rect=%d,%d %dx%d",
                static_cast<unsigned long long>(ssrEyeDispatches),rect[0],rect[1],rect[2],rect[3]);
            return;
        }
        if (Interesting(++ssrFallbacks)) Log("SinglePass reflections per-eye shader unavailable count=%llu",
            static_cast<unsigned long long>(ssrFallbacks));
    }
    originalDispatch(context,x,y,z);
}
void HookSsrCompute(void* renderer) {
    auto* base=static_cast<std::byte*>(renderer);
    std::byte* views=nullptr; std::int32_t count=0;
    if (base) { std::memcpy(&views,base+0x6c,sizeof(views)); std::memcpy(&count,base+0x74,sizeof(count)); }
    if (!views || count!=singlePassViewCount || views!=singlePassPairViews || stereoReflections.Failed()) { originalSsrCompute(renderer); return; }
    struct Restore {
        std::byte* base; std::byte* views;
        ~Restore() { ssrEyeView=nullptr; std::memcpy(base+0x6c,&views,sizeof(views)); }
    } restore{base,views};
    for (int eye=0;eye<count;++eye) {
        std::byte* view=views+static_cast<std::size_t>(eye)*0x1380;
        std::memcpy(base+0x6c,&view,sizeof(view));
        ssrEyeView=view;
        originalSsrCompute(renderer);
    }
}
// Screen effects chosen in the launcher (-kf2vr-hbao, -kf2vr-reflections).
// The VR script forces AO, HBAO+ and reflections off with SCALE SET whatever
// the launcher asked for. FSystemSettings::Exec (0x2fc960: this, command,
// output device) turns the chosen effects on at the script's first SCALE
// command and drops its later commands turning them off. Everything else
// (lens flares, grain, blur) is still the script's policy.
using SettingsExecFn=std::uint32_t(*)(void*,const wchar_t*,void*);
SettingsExecFn originalSettingsExec=nullptr;
bool vrHbao=false, vrReflections=false, vrEffectsApplied=false;
std::uint64_t vrEffectsKept=0;
std::uint32_t HookSettingsExec(void* self,const wchar_t* command,void* output) {
    if ((vrHbao || vrReflections) && command && self && output) {
        std::wstring text(command);
        for (auto& c:text) c=static_cast<wchar_t>(towlower(c));
        while (!text.empty() && iswspace(text.back())) text.pop_back();
        if (text.rfind(L"scale set ",0)==0) {
            if (!vrEffectsApplied) {
                vrEffectsApplied=true;
                if (vrHbao) { originalSettingsExec(self,L"SCALE SET AmbientOcclusion True",output); originalSettingsExec(self,L"SCALE SET HBAO True",output); }
                if (vrReflections) originalSettingsExec(self,L"SCALE SET AllowScreenSpaceReflections True",output);
                Log("VR screen effects applied hbao=%d reflections=%d",vrHbao?1:0,vrReflections?1:0);
            }
            const auto off=[&](const wchar_t* key) { return text==std::wstring(L"scale set ")+key+L" false"; };
            if ((vrHbao && (off(L"ambientocclusion") || off(L"hbao"))) || (vrReflections && off(L"allowscreenspacereflections"))) {
                if (Interesting(++vrEffectsKept)) Log("VR screen effects kept on: dropped \"%ls\" count=%llu",command,
                    static_cast<unsigned long long>(vrEffectsKept));
                return 1;
            }
        }
    }
    return originalSettingsExec(self,command,output);
}
// View constants (0xcd61d0: rhi, view): keep the left eye's while its occlusion
// queries are submitted.
using ViewConstantsFn=void(*)(void*,void*);
ViewConstantsFn originalViewConstants=nullptr;
void HookViewConstants(void* rhi,void* view) {
    originalViewConstants(rhi,view);
    if (rhi && view && leftOcclusionTests.load(std::memory_order_relaxed) && view==occlusionTestView) {
        std::byte* table=nullptr; std::memcpy(&table,static_cast<std::byte*>(rhi)+0x4f4,sizeof(table));
        std::byte* constants=nullptr; if (table) std::memcpy(&constants,table+8,sizeof(constants));
        std::byte* shadow=nullptr; if (constants) std::memcpy(&shadow,constants+0x5c,sizeof(shadow));
        if (shadow) { std::memcpy(leftQueryConstants.data(),shadow,leftQueryConstants.size()); leftQueryConstantsPending=true; }
    }
}
// Occlusion query submission (0x902560: renderer). With left-eye culling the
// right eye submits none (0x20), so the call runs as KF2's one-view case.
using RendererFn=void(*)(void*);
RendererFn originalBeginOcclusionTests=nullptr;
void HookBeginOcclusionTests(void* renderer) {
    auto* base=static_cast<std::byte*>(renderer);
    std::byte* views=nullptr; std::int32_t count=0;
    if (base) { std::memcpy(&views,base+0x6c,sizeof(views)); std::memcpy(&count,base+0x74,sizeof(count)); }
    const bool single=views && count==singlePassViewCount && views==singlePassPairViews && singlePassOcclusion
        && rightEyeLateState.load(std::memory_order_acquire);
    if (!single) { originalBeginOcclusionTests(renderer); return; }
    // The engine sees one view at a time: the left eye, then the right eye
    // where that culls for itself.
    void* rightState=nullptr; std::memcpy(&rightState,views+0x1380+8,sizeof(rightState));
    const bool rightTests=rightCulling && rightState==rightEyeLateState.load(std::memory_order_acquire)
        && (*reinterpret_cast<const std::uint32_t*>(views+0x1380+0x1218)&0x20)==0;
    const std::int32_t one=1; std::memcpy(base+0x74,&one,sizeof(one));
    for (int eye=0;eye<(rightTests ? 2 : 1);++eye) {
        std::byte* const view=views+eye*0x1380;
        std::memcpy(base+0x6c,&view,sizeof(view));
        occlusionTestView=view;
        leftOcclusionTests.store(true,std::memory_order_relaxed);
        originalBeginOcclusionTests(renderer);
        leftOcclusionTests.store(false,std::memory_order_relaxed);
        leftQueryConstantsPending=false;
    }
    occlusionTestView=nullptr;
    std::memcpy(base+0x6c,&views,sizeof(views));
    std::memcpy(base+0x74,&count,sizeof(count));
}
// The depth prepass (0x913350: renderer, depth group, clear, view or -1) calls
// 0x913440 for each view, which clears the view's depth, draws the static
// lists and then its dynamic primitives. With four views the left eye goes
// last, and draws once what several views see; the others draw the rest of
// their own. Static visibility is a bit array at view+0x6d8.
using PrePassFn=std::uint32_t(*)(void*,std::uint32_t,std::uint32_t,std::uint32_t);
PrePassFn originalPrePass=nullptr, originalPrePassView=nullptr;
using StaticListFn=std::uint32_t(*)(void*,void*,void*);
StaticListFn originalPositionList=nullptr, originalDepthList=nullptr;
constexpr std::size_t kStaticVisibility=0x6d8;
struct VisibleBits { // As the engine's bit array: inline words, heap words, count.
    std::uint32_t inlineWords[4]{}; std::uint32_t* words=nullptr; std::int32_t bits=0, capacity=0;
};
static_assert(sizeof(VisibleBits)==32);
struct SharedPrePass {
    bool armed=false, ready=false;
    std::byte* scene=nullptr;
    std::vector<std::uint32_t> all, eyes, rest[4]; // Seen by all four; by both whole-eye views only; own.
    bool any[2]{}, anyRest[4]{};
    std::int32_t bits=0;
    unsigned missed=0; // Frames in a row whose views could not share draws.
    std::uint64_t frames=0, meshes[2]{}, own[4]{};
} prePass;
bool ReadViewConstants(void* rhi,std::size_t table,int slot,void* out,std::size_t bytes) {
    std::byte* buffers=nullptr; std::memcpy(&buffers,static_cast<std::byte*>(rhi)+table,sizeof(buffers));
    std::byte* constants=nullptr; if (buffers) std::memcpy(&constants,buffers+8*slot,sizeof(constants));
    std::byte* shadow=nullptr; if (constants) std::memcpy(&shadow,constants+0x5c,sizeof(shadow));
    if (!shadow) return false;
    std::memcpy(out,shadow,bytes); return true;
}
bool PreparePrePass(void* renderer) {
    std::byte* views=singlePassPairViews;
    std::memcpy(&prePass.scene,renderer,sizeof(prePass.scene));
    void* rhi=nullptr; std::memcpy(&rhi,reinterpret_cast<void*>(gameBase+0x21f6ed0),sizeof(rhi));
    ComPtr<ID3D11Device> device; if (gameContext) gameContext->GetDevice(&device);
    if (!prePass.scene || !rhi || !device || !sharedDraws.Initialise(device.Get(),gameContext)) return false;
    const std::uint32_t* words[4]{};
    for (int i=0;i<4;++i) {
        const auto* map=views+i*0x1380+kStaticVisibility;
        std::int32_t bits=0; std::memcpy(&words[i],map+0x10,sizeof(words[i])); std::memcpy(&bits,map+0x18,sizeof(bits));
        if (!words[i]) words[i]=reinterpret_cast<const std::uint32_t*>(map);
        if (i==0) prePass.bits=bits;
        if (bits<=0 || bits!=prePass.bits) return false;
    }
    const std::size_t count=(static_cast<std::size_t>(prePass.bits)+31)/32;
    prePass.all.resize(count); prePass.eyes.resize(count); for (auto& r:prePass.rest) r.resize(count);
    std::uint32_t any[6]{};
    for (std::size_t w=0;w<count;++w) {
        const std::uint32_t eyes=words[0][w]&words[1][w], all=eyes&words[2][w]&words[3][w];
        prePass.all[w]=all; prePass.eyes[w]=eyes&~all; any[4]|=all; any[5]|=eyes&~all;
        prePass.meshes[0]+=std::popcount(all); prePass.meshes[1]+=std::popcount(eyes&~all);
        for (int i=0;i<4;++i) {
            const std::uint32_t own=words[i][w]&~(i<2 ? eyes : all);
            prePass.rest[i][w]=own; any[i]|=own; prePass.own[i]+=std::popcount(own);
        }
    }
    prePass.any[0]=any[4]!=0; prePass.any[1]=any[5]!=0;
    for (int i=0;i<4;++i) prePass.anyRest[i]=any[i]!=0;
    // Each view's constants, as the engine computes them (left eye's last).
    static std::array<adapter::SharedDraws::View,4> shared;
    for (int i=3;i>=0;--i) {
        std::byte* view=views+i*0x1380;
        originalViewConstants(rhi,view);
        auto& s=shared[i];
        if (!ReadViewConstants(rhi,0x4f4,1,s.vertex.data(),s.vertex.size()) || !ReadViewConstants(rhi,0x524,2,s.pixel.data(),s.pixel.size()) ||
            !ReadViewConstants(rhi,0x504,4,s.hull.data(),s.hull.size()) || !ReadViewConstants(rhi,0x514,5,s.domain.data(),s.domain.size())) return false;
        std::int32_t rect[4]{}; std::memcpy(rect,view+0x6c,sizeof(rect));
        s.viewport={static_cast<float>(rect[0]),static_cast<float>(rect[1]),static_cast<float>(rect[2]),static_cast<float>(rect[3]),0.f,1.f};
    }
    return sharedDraws.SetViews(shared);
}
std::uint32_t HookPrePass(void* renderer,std::uint32_t group,std::uint32_t clear,std::uint32_t view) {
    std::byte* views=nullptr; std::int32_t count=0;
    std::memcpy(&views,static_cast<std::byte*>(renderer)+0x6c,sizeof(views)); std::memcpy(&count,static_cast<std::byte*>(renderer)+0x74,sizeof(count));
    prePass.armed=sharedDrawsEnabled && group==1 && view==~0u && count==4 && views && views==singlePassPairViews && OnRenderCommandThread();
    prePass.ready=prePass.armed && PreparePrePass(renderer);
    // Quad views never run on without Multi-View Rendering: drawing every
    // view separately costs more CPU time than the views save.
    if (prePass.ready && !sharedDraws.Nvidia()) QuadFail("no NVIDIA Multi-View Rendering on the game's device");
    if (prePass.armed) prePass.missed=prePass.ready ? 0 : prePass.missed+1;
    if (prePass.missed>=90) QuadFail("the views could not share draws: "+sharedDraws.LastRejection());
    const auto result=originalPrePass(renderer,group,clear,view);
    if (prePass.armed) {
        const auto frame=++prePass.frames; const auto& c=sharedDraws.Counts();
        if (Interesting(frame) || frame%2700==0)
            Log("SharedDraws frames=%llu ready=%d nvidia=%d draws=%llu repeatedPerView=%llu shaders=%llu rejected=%llu unknown=%llu meshes(all4=%llu eyes=%llu own=%llu,%llu,%llu,%llu) rightCulling=%d last=%s",
                static_cast<unsigned long long>(frame),prePass.ready,sharedDraws.Nvidia(),static_cast<unsigned long long>(c.merged),
                static_cast<unsigned long long>(c.repeated),static_cast<unsigned long long>(c.patched),static_cast<unsigned long long>(c.rejected),
                static_cast<unsigned long long>(c.unknown),static_cast<unsigned long long>(prePass.meshes[0]),
                static_cast<unsigned long long>(prePass.meshes[1]),static_cast<unsigned long long>(prePass.own[0]),
                static_cast<unsigned long long>(prePass.own[1]),static_cast<unsigned long long>(prePass.own[2]),
                static_cast<unsigned long long>(prePass.own[3]),rightCulling,sharedDraws.LastRejection().c_str());
    }
    prePass.armed=prePass.ready=false;
    return result;
}
std::uint32_t HookPrePassView(void* renderer,std::uint32_t group,std::uint32_t clear,std::uint32_t view) {
    // Every view's depth is cleared before the left eye draws for all.
    return originalPrePassView(renderer,group,clear,prePass.ready ? (view+1)&3 : view);
}
std::uint32_t DrawStaticList(StaticListFn original,void* list,void* view,void* visible) {
    if (!prePass.ready) return original(list,view,visible);
    // Only the world group's lists; the foreground's keep their own order.
    const auto offset=static_cast<std::byte*>(list)-(prePass.scene+0x1870);
    if (offset!=16 && offset!=108 && offset!=200 && offset!=292) return original(list,view,visible);
    const auto index=(static_cast<std::byte*>(view)-singlePassPairViews)/0x1380;
    if (index<0 || index>3) return original(list,view,visible);
    const auto draw=[&](std::vector<std::uint32_t>& words) {
        VisibleBits bits; bits.words=words.data(); bits.bits=bits.capacity=prePass.bits;
        return original(list,view,&bits);
    };
    std::uint32_t drawn=0;
    if (index==0) for (int set=0;set<2;++set) {
        if (!prePass.any[set]) continue;
        if (sharedDraws.Begin(set ? 3u : 15u)) {
            drawn|=draw(set ? prePass.eyes : prePass.all);
            sharedDraws.End();
        } else {
            // The other views already left these out: one frame without them.
            drawn|=draw(set ? prePass.eyes : prePass.all);
            if (sharedDrawsEnabled) Log("SharedDraws failed: %s; every view draws its own from here",sharedDraws.LastRejection().c_str());
            sharedDrawsEnabled=false;
            QuadFail("shared draws stopped: "+sharedDraws.LastRejection());
        }
    }
    if (prePass.anyRest[index]) drawn|=draw(prePass.rest[index]);
    return drawn;
}
std::uint32_t HookPositionList(void* list,void* view,void* visible) { return DrawStaticList(originalPositionList,list,view,visible); }
std::uint32_t HookDepthList(void* list,void* view,void* visible) { return DrawStaticList(originalDepthList,list,view,visible); }
// Occlusion culling of one view (0x36a5e0: scene, view), between frustum
// culling and the draw lists. An inner view lies inside its eye's whole view
// and has the same eye point, so whatever that eye's queries hid is hidden in
// its inner view too, which runs none of its own. Visible primitives are a
// bit array at view+0x638 (inline words, heap pointer +0x10, bit count +0x18).
using OcclusionCullFn=std::uint64_t(*)(void*,void*);
OcclusionCullFn originalOcclusionCull=nullptr;
std::vector<std::uint32_t> eyeVisible[2]; std::int32_t eyeVisibleBits[2]{};
std::uint64_t eyeObjects[2]{}, eyeObjectFrames=0;
std::uint64_t HookOcclusionCull(void* scene,void* view) {
    const auto result=originalOcclusionCull(scene,view);
    std::byte* views=singlePassPairViews;
    if (!views || !singlePassOcclusion) return result;
    auto* bytes=static_cast<std::byte*>(view);
    const auto index=(bytes-views)/0x1380;
    if (index<0 || index>=singlePassViewCount) return result;
    const auto eye=index&1; const bool whole=index<2;
    auto& seen=eyeVisible[eye]; auto& seenBits=eyeVisibleBits[eye];
    std::uint32_t* words=nullptr; std::int32_t bits=0;
    std::memcpy(&words,bytes+0x648,sizeof(words)); std::memcpy(&bits,bytes+0x650,sizeof(bits));
    if (!words) words=reinterpret_cast<std::uint32_t*>(bytes+0x638);
    if (bits<=0) { if (whole) seenBits=0; return result; }
    const std::size_t count=(static_cast<std::size_t>(bits)+31)/32;
    if (whole) {
        // Objects each eye keeps: near equal while both cull.
        for (std::size_t i=0;i<count;++i) eyeObjects[eye]+=std::popcount(words[i]);
        if (eye==0 && (Interesting(++eyeObjectFrames) || eyeObjectFrames%2700==0))
            Log("EyeCulling frames=%llu views=%d rightCulling=%d objects left=%llu right=%llu",
                static_cast<unsigned long long>(eyeObjectFrames),singlePassViewCount,rightCulling?1:0,
                static_cast<unsigned long long>(eyeObjects[0]),static_cast<unsigned long long>(eyeObjects[1]));
        if (singlePassViewCount==4) { seen.assign(words,words+count); seenBits=bits; }
        return result;
    }
    if (bits!=seenBits) return result;
    std::uint64_t hidden=0;
    for (std::size_t i=0;i<count;++i) {
        hidden+=std::popcount(words[i]&~seen[i]);
        words[i]&=seen[i];
    }
    seenBits=0;
    quadHidden.fetch_add(hidden,std::memory_order_relaxed);
    return result;
}
std::uint64_t HookInitViews(void* renderer) {
    constexpr std::size_t viewsData=0x6c, viewsCount=0x74, viewStride=0x1380;
    if (singlePass && renderer) {
        auto* base=static_cast<std::byte*>(renderer);
        std::byte* views=nullptr;std::int32_t count=0;
        std::memcpy(&views,base+viewsData,sizeof(views));std::memcpy(&count,base+viewsCount,sizeof(count));
        const bool stereo=views && (count==2 || count==4);
        singlePassPairViews=stereo ? views : nullptr;
        singlePassViewCount=stereo ? count : 0;
        eyeVisibleBits[0]=eyeVisibleBits[1]=0;
        // DLSS needs world depth: tell the foreground-clear guard where each
        // eye's clears land in the shared two-eye depth target.
        if (singlePassPairViews) {
            D3D11_VIEWPORT eyes[4]{};
            for (int eye=0;eye<count;++eye) {
                std::int32_t rect[4]{}; std::memcpy(rect,views+eye*viewStride+0x6c,sizeof(rect));
                eyes[eye]={static_cast<float>(rect[0]),static_cast<float>(rect[1]),
                    static_cast<float>(rect[2]),static_cast<float>(rect[3]),0.0f,1.0f};
            }
            foregroundDepth.SetEyes(eyes,count);
        } else foregroundDepth.ClearEyes();
        const auto gateOff=*reinterpret_cast<const volatile std::int32_t*>(gameBase+0x1fbafec);
        const auto gateOn=*reinterpret_cast<const volatile std::int32_t*>(gameBase+0x1ec2388);
        if (stereo && gateOff==0 && gateOn!=0) {
            using ViewStep=void(*)(void*,void*);
            using SetStep=void(*)(void*);
            using FamilyStep=void(*)(void*);
            using Gate=std::int32_t(*)(void*);
            using Finish=std::uint64_t(*)(void*);
            const auto visibility=reinterpret_cast<ViewStep>(gameBase+0x36b490);
            const auto setup=reinterpret_cast<ViewStep>(gameBase+0x360a30);
            const auto sortTranslucency=reinterpret_cast<SetStep>(gameBase+0x950320);
            // With left-eye occlusion, the right eye's state-free pass runs
            // first so the left eye's occlusion pass is the last to touch any
            // shared per-object visibility data before its queries render.
            // Every view but the first runs so, each with a late state of its own.
            const auto lateState=[](std::int32_t i) {
                return (i<2 ? rightEyeLateState : innerLateStates[i-2]).load(std::memory_order_acquire);
            };
            const bool rightFirst=singlePassOcclusion && lateState(1);
            // The right eye culls with queries of its own, in its own state,
            // alone in the renderer like the left. Quad views: each inner view
            // follows its eye, whose culling it reuses (HookOcclusionCull).
            const bool rightCulls=rightFirst && rightCulling;
            constexpr std::int32_t quadOrder[4]{1,3,0,2};
            // KF2's GPU HiZ culling (0x327370 -> 0x316510, enabled by
            // 0x1ec2398, set by the settings code at 0x67bb20) culls with
            // views[0] against a HiZ chain of the whole two-eye depth target,
            // so left-eye geometry vanished at random. Single-pass with
            // occlusion uses KF2's ordinary draw lists instead.
            if (rightFirst) {
                auto* hiz=reinterpret_cast<volatile std::int32_t*>(gameBase+0x1ec2398);
                if (*hiz) {
                    *hiz=0;
                    if (Interesting(++singlePassHiZOff)) Log("SinglePass HiZ culling disabled count=%llu",
                        static_cast<unsigned long long>(singlePassHiZOff));
                }
            }
            for (std::int32_t step=0;step<count;++step) {
                const std::int32_t i=!rightFirst ? step : count==4 ? quadOrder[step] : count-1-step;
                std::byte* view=views+static_cast<std::size_t>(i)*viewStride;
                // Both eyes share the player's view state. Its occlusion
                // history holds one pending query per object, so a second
                // view overwrites the first view's queries. The right eye
                // runs visibility and setup without a state (KF2's own
                // state-free path: frustum culling only, 0x3649b0/0x373810)
                // and submits no queries (0x20 at view+0x1218, tested at
                // 0x902856); its state returns for lighting and exposure.
                // The left eye's own queries also misread in a two-view family
                // (objects popped beyond close range), so it keeps its state
                // (camera-cut and motion history) but ignores occlusion
                // results and submits no queries: frustum culling only, as
                // with KF2's own occlusion-disabled flags.
                // With left-eye occlusion the right eye's state is restored
                // as rightEyeLateState, so nothing else touches the left
                // eye's view state in the frame. With rightCulling the right
                // eye already has that state here and culls and queries in it.
                const bool ownCulling=i==1 && rightCulls;
                const bool stateless=i>=1 && !ownCulling && (i>=2 || (!singlePassRightOcclusion && !singlePassSeparateState));
                void* late=singlePassOcclusion ? lateState(i<1 ? 1 : i) : nullptr;
                const bool leftCulls=singlePassOcclusion && late;
                if (i==0 && !leftCulls && !singlePassLeftOcclusion && !singlePassSeparateState)
                    *reinterpret_cast<std::uint32_t*>(view+0x1218)|=0x30;
                void* state=nullptr;
                std::memcpy(&state,view+8,sizeof(state));
                if (ownCulling && state) std::memcpy(view+8,&late,sizeof(late));
                if (stateless) {
                    *reinterpret_cast<std::uint32_t*>(view+0x1218)|=0x30;
                    void* none=nullptr;
                    std::memcpy(view+8,&none,sizeof(none));
                }
                struct RestoreState {
                    std::byte* view; void* state; bool active;
                    ~RestoreState() { if (active) std::memcpy(view+8,&state,sizeof(state)); }
                } restoreState{view,stateless && leftCulls && state ? late : state,stateless};
                // KF2's visibility and setup only ever see one view: while the
                // left eye culls, the renderer reports one view (views[0]),
                // and while the right eye does, that view is the right eye.
                struct RestoreViews {
                    std::byte* base; std::byte* views; std::int32_t count; bool active;
                    ~RestoreViews() { if (active) { std::memcpy(base+0x74,&count,sizeof(count)); std::memcpy(base+0x6c,&views,sizeof(views)); } }
                } restoreViews{base,views,count,(i==0 && leftCulls) || ownCulling};
                if (restoreViews.active) {
                    const std::int32_t one=1; std::memcpy(base+viewsCount,&one,sizeof(one));
                    std::memcpy(base+0x6c,&view,sizeof(view));
                }
                visibility(renderer,view);
                setup(renderer,view);
            }
            for (std::int32_t i=0;i<count;++i) {
                std::byte* set=views+static_cast<std::size_t>(i)*viewStride+0x7f8;
                for (int dpg=0;dpg<4;++dpg) sortTranslucency(set+static_cast<std::size_t>(dpg)*0x70);
            }
            reinterpret_cast<FamilyStep>(gameBase+0x904df0)(renderer);
            // Both views: this fills each view's per-light visibility
            // (view+0x9f8), which the per-eye lighting pass reads.
            if (reinterpret_cast<Gate>(gameBase+0x8f95e0)(base+8))
                reinterpret_cast<FamilyStep>(gameBase+0x949970)(renderer);
            if (Interesting(++singlePassVisibilityPairs))
                Log("SinglePass visibility pair count=%llu views=%d kf2Path=1",static_cast<unsigned long long>(singlePassVisibilityPairs),count);
            return reinterpret_cast<Finish>(gameBase+0x8c2a20)(renderer);
        }
    }
    return originalInitViews(renderer);
}
bool InstallHooks(HINSTANCE module) {
    // The EXE hash is already verified. Refuse pre-existing detours or a
    // mismatched ABI before preparing any of this adapter's hooks.
    if (portalRequested && !portalCapture.ValidateCode()) return false;
    const wchar_t* className=L"KF2VRPassiveDeviceDiscovery";
    WNDCLASSW wc{}; wc.lpfnWndProc=DefWindowProcW; wc.hInstance=module; wc.lpszClassName=className;
    if (!RegisterClassW(&wc)) { Log("RegisterClass failed %lu",GetLastError()); return false; }
    HWND window=CreateWindowW(className,L"KF2VR device discovery",WS_OVERLAPPEDWINDOW,0,0,64,64,nullptr,nullptr,module,nullptr);
    if (!window) { UnregisterClassW(className,module); return false; }
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapchain;
    DXGI_SWAP_CHAIN_DESC desc{}; desc.BufferDesc.Width=64; desc.BufferDesc.Height=64;
    desc.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count=1;
    desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.BufferCount=1;
    desc.OutputWindow=window; desc.Windowed=TRUE; desc.SwapEffect=DXGI_SWAP_EFFECT_DISCARD;
    const HRESULT hr=D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,
        D3D11_SDK_VERSION,&desc,&swapchain,&device,nullptr,&context);
    bool success=false;
    if (SUCCEEDED(hr)) {
        void** table=*reinterpret_cast<void***>(swapchain.Get());
        void** contextTable=*reinterpret_cast<void***>(context.Get());
        struct Hook { void* target; void* detour; void** trampoline; };
        std::vector<Hook> hooks{
            {reinterpret_cast<void*>(gameBase+adapter::build::Rva(0x6746a0)),reinterpret_cast<void*>(&HookCalc),reinterpret_cast<void**>(&originalCalc)},
            {reinterpret_cast<void*>(gameBase+adapter::build::Rva(0x903380)),reinterpret_cast<void*>(&HookSubmit),reinterpret_cast<void**>(&originalSubmit)},
            {table[8],reinterpret_cast<void*>(&HookPresent),reinterpret_cast<void**>(&originalPresent)},
            {table[13],reinterpret_cast<void*>(&HookResize),reinterpret_cast<void**>(&originalResize)},
            {contextTable[53],reinterpret_cast<void*>(&HookClearDepth),reinterpret_cast<void**>(&originalClearDepth)},
            {contextTable[50],reinterpret_cast<void*>(&HookClearColor),reinterpret_cast<void**>(&originalClearColor)},
            {contextTable[33],reinterpret_cast<void*>(&HookSetTargets),reinterpret_cast<void**>(&originalSetTargets)},
            {contextTable[12],reinterpret_cast<void*>(&HookDrawIndexed),reinterpret_cast<void**>(&originalDrawIndexed)}};
        hooks.push_back({contextTable[13],
            reinterpret_cast<void*>(&HookDraw),reinterpret_cast<void**>(&originalDraw)});
        if (motionRuntime.CaptureConfigured()) {
            const auto kernel=GetModuleHandleW(L"kernel32.dll");
            hooks.push_back({reinterpret_cast<void*>(GetProcAddress(kernel,"ExitProcess")),
                reinterpret_cast<void*>(&HookProcessExit),reinterpret_cast<void**>(&originalProcessExit)});
        }
        if (portalRequested) {
            using Capture=kf2vr::portal::PortalCapture;
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(Capture::RenderRva)),
                reinterpret_cast<void*>(&HookPortalRender),reinterpret_cast<void**>(&portalCapture.originalRender)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(Capture::ClipRva)),
                reinterpret_cast<void*>(&HookPortalClip),reinterpret_cast<void**>(&portalCapture.originalClip)});
        }
        if (stereoRequested) hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(menuNative::GetMousePositionRva)),
            reinterpret_cast<void*>(&HookGetMousePosition),reinterpret_cast<void**>(&originalGetMousePosition)});
        if (stereoRequested || handReplayRequested) {
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(pinned::kViewportDrawRva)),
                reinterpret_cast<void*>(&HookViewportDraw),reinterpret_cast<void**>(&originalViewportDraw)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(pinned::kPlayerControllerTickRva)),
                reinterpret_cast<void*>(&HookControllerTick),reinterpret_cast<void**>(&originalControllerTick)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(0xd350a0)),
                reinterpret_cast<void*>(&HookTraceStart),reinterpret_cast<void**>(&originalTraceStart)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(0x47e3c0)),
                reinterpret_cast<void*>(&HookPhysicalStart),reinterpret_cast<void**>(&originalPhysicalStart)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(adapter::kWeaponViewRotationRva)),
                reinterpret_cast<void*>(&HookWeaponViewRotation),reinterpret_cast<void**>(&originalWeaponViewRotation)});
            HMODULE input=LoadLibraryExW(L"xinput1_3.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!input) { Log("XInput unavailable"); DestroyWindow(window); UnregisterClassW(className,module); return false; }
            hooks.push_back({reinterpret_cast<void*>(GetProcAddress(input,"XInputGetState")),reinterpret_cast<void*>(&HookGetPad),reinterpret_cast<void**>(&originalGetPad)});
            hooks.push_back({reinterpret_cast<void*>(GetProcAddress(input,"XInputGetCapabilities")),reinterpret_cast<void*>(&HookGetPadCaps),reinterpret_cast<void**>(&originalGetPadCaps)});
        }
        if (stereoRequested || handReplayRequested)
            hooks.push_back({reinterpret_cast<void*>(gameBase+adapter::build::Rva(0x7aed0)),
                reinterpret_cast<void*>(&HookProcessInternal),reinterpret_cast<void**>(&originalProcessInternal)});
        singlePass=stereoRequested && wcsstr(GetCommandLineW(),L"-kf2vr-single-pass")!=nullptr;
        if (singlePass && adapter::build::selected!=adapter::build::Store::Steam) {
            Log("SinglePass refused: the multiview lighting evidence covers the Steam executable only");
            singlePass=false;
        }
        vrHbao=stereoRequested && wcsstr(GetCommandLineW(),L"-kf2vr-hbao")!=nullptr;
        vrReflections=stereoRequested && wcsstr(GetCommandLineW(),L"-kf2vr-reflections")!=nullptr;
        if ((vrHbao || vrReflections) && adapter::build::selected==adapter::build::Store::Steam)
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x2fc960),
                reinterpret_cast<void*>(&HookSettingsExec),reinterpret_cast<void**>(&originalSettingsExec)});
        if (singlePass) {
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x911620),
                reinterpret_cast<void*>(&HookRenderLighting),reinterpret_cast<void**>(&originalRenderLighting)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x909480),
                reinterpret_cast<void*>(&HookInitViews),reinterpret_cast<void**>(&originalInitViews)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x902560),
                reinterpret_cast<void*>(&HookBeginOcclusionTests),reinterpret_cast<void**>(&originalBeginOcclusionTests)});
            rightCulling=wcsstr(GetCommandLineW(),L"-kf2vr-sp-no-right-culling")==nullptr &&
                wcsstr(GetCommandLineW(),L"-kf2vr-sp-separate-state")==nullptr && wcsstr(GetCommandLineW(),L"-kf2vr-sp-right-occlusion")==nullptr;
            if (quadRequested && (wcsstr(GetCommandLineW(),L"-kf2vr-no-shared-draws") || !adapter::SharedDraws::SupportedByAnyCard())) { // device here is the software renderer.
                Log("QuadViews need NVIDIA Multi-View Rendering (GTX 16 or RTX); off, ordinary rendering");
                quadRequested=false;
            }
            const bool shareDraws=quadRequested && adapter::build::selected==adapter::build::Store::Steam;
            sharedDrawsEnabled=shareDraws;
            if (shareDraws) {
                hooks.push_back({reinterpret_cast<void*>(gameBase+0x913350),
                    reinterpret_cast<void*>(&HookPrePass),reinterpret_cast<void**>(&originalPrePass)});
                hooks.push_back({reinterpret_cast<void*>(gameBase+0x913440),
                    reinterpret_cast<void*>(&HookPrePassView),reinterpret_cast<void**>(&originalPrePassView)});
                hooks.push_back({reinterpret_cast<void*>(gameBase+0x907080),
                    reinterpret_cast<void*>(&HookPositionList),reinterpret_cast<void**>(&originalPositionList)});
                hooks.push_back({reinterpret_cast<void*>(gameBase+0x906ce0),
                    reinterpret_cast<void*>(&HookDepthList),reinterpret_cast<void**>(&originalDepthList)});
                hooks.push_back({contextTable[20],
                    reinterpret_cast<void*>(&HookDrawIndexedInstanced),reinterpret_cast<void**>(&originalDrawIndexedInstanced)});
                hooks.push_back({contextTable[21],
                    reinterpret_cast<void*>(&HookDrawInstanced),reinterpret_cast<void**>(&originalDrawInstanced)});
                hooks.push_back({(*reinterpret_cast<void***>(device.Get()))[12],
                    reinterpret_cast<void*>(&HookCreateVertexShader),reinterpret_cast<void**>(&originalCreateVertexShader)});
                hooks.push_back({(*reinterpret_cast<void***>(device.Get()))[15],
                    reinterpret_cast<void*>(&HookCreatePixelShader),reinterpret_cast<void**>(&originalCreatePixelShader)});
            }
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x36a5e0),
                reinterpret_cast<void*>(&HookOcclusionCull),reinterpret_cast<void**>(&originalOcclusionCull)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0xcd61d0),
                reinterpret_cast<void*>(&HookViewConstants),reinterpret_cast<void**>(&originalViewConstants)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x2a50f0),
                reinterpret_cast<void*>(&HookFlareOcclusion),reinterpret_cast<void**>(&originalFlareOcclusion)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0xcb60e0),
                reinterpret_cast<void*>(&HookRhiClear),reinterpret_cast<void**>(&originalRhiClear)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x8e1bb0),
                reinterpret_cast<void*>(&HookQuad),reinterpret_cast<void**>(&originalQuad)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x935340),
                reinterpret_cast<void*>(&HookShadowProjection),reinterpret_cast<void**>(&originalShadowProjection)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0xcd03b0),
                reinterpret_cast<void*>(&HookHbaoRhi),reinterpret_cast<void**>(&originalHbaoRhi)});
            hooks.push_back({reinterpret_cast<void*>(gameBase+0x3605d0),
                reinterpret_cast<void*>(&HookSsrCompute),reinterpret_cast<void**>(&originalSsrCompute)});
            hooks.push_back({contextTable[41],
                reinterpret_cast<void*>(&HookDispatch),reinterpret_cast<void**>(&originalDispatch)});
        }
        // Read before hooks run; replaces VRS and the DLSS crop, which describe
        // one view of each eye.
        singlePassSplit=singlePass && wcsstr(GetCommandLineW(),L"-kf2vr-sp-split")!=nullptr;
        if (quadRequested && (!singlePass || singlePassSplit)) Log("QuadViews requested without single-pass stereo; off");
        else if (quadRequested) {
            quadEnabled=true;
            dlss.ConfigureFovea(false,1.f,0.f,false);
            const double share=quadPercent/100.0;
            Log("QuadViews revision=2 on submits=1 size=%u%% of each axis feather=%.0f%% pixels=%.0f%% of one full view; VRS and foveated DLSS off, eye mask on the outer views only",
                quadPercent,quadFeather*100,200*share*share);
        }
        {
            wchar_t mode[16]{}, rings[128]{};
            const DWORD modeLength=GetEnvironmentVariableW(L"KF2VR_VRS",mode,16);
            const bool fixed=modeLength && _wcsicmp(mode,L"fixed")==0;
            const bool requested=modeLength && modeLength<16 && (fixed || _wcsicmp(mode,L"gaze")==0 || _wcsicmp(mode,L"1")==0);
            adapter::foveation::Rings parsed=adapter::foveation::DefaultRings();
            const DWORD ringsLength=GetEnvironmentVariableW(L"KF2VR_VRS_RINGS",rings,128);
            if (ringsLength && ringsLength<128) {
                std::string text; for (DWORD i=0;i<ringsLength;++i) text+=static_cast<char>(rings[i]<128 ? rings[i] : '?');
                if (!adapter::foveation::ParseRings(text,parsed)) {
                    Log("GazeVrs rings=\"%s\" refused; the default rings are used",text.c_str());
                    parsed=adapter::foveation::DefaultRings();
                }
            }
            // DLSS below DLAA renders fewer pixels than it shows: never
            // coarser than a quarter there.
            wchar_t dlssMode[32]{};
            const DWORD dlssLength=GetEnvironmentVariableW(L"KF2VR_DLSS",dlssMode,32);
            const bool upscaling=dlssLength && dlssLength<32 && _wcsicmp(dlssMode,L"off")!=0 && _wcsicmp(dlssMode,L"dlaa")!=0;
            if (upscaling) adapter::foveation::CapAtQuarter(parsed);
            std::string why;
            if (requested && quadEnabled) Log("GazeVrs requested with quad views; off");
            else if (requested && !singlePass) Log("GazeVrs requested without single-pass stereo; off");
            else if (requested && gazeVrs.Configure(true,fixed ? adapter::GazeVrs::Centre::Fixed : adapter::GazeVrs::Centre::Gaze,parsed,why)) {
                std::string text;
                for (int i=0;i<parsed.count;++i) text+=std::to_string(static_cast<int>(parsed.degrees[i]))+":"+adapter::foveation::Name(parsed.rate[i])+",";
                text+=adapter::foveation::Name(parsed.outer);
                Log("GazeVrs on centre=%s rings=%s upscalerCap=%d passes=colour+scene hudSharp=1 blinkHoldMs=%.0f returnMs=%.0f",
                    fixed ? "fixed" : "gaze",text.c_str(),upscaling ? 1 : 0,gazePolicyConfig.holdMs,gazePolicyConfig.returnMs);
            }
        }
        {
            wchar_t text[16]{};
            const DWORD length=GetEnvironmentVariableW(L"KF2VR_EYE_MASK",text,16);
            const bool requested=length && length<16 && (_wcsicmp(text,L"1")==0 || _wcsicmp(text,L"on")==0);
            float corners=100;
            wchar_t cornerText[16]{};
            const DWORD cornerLength=GetEnvironmentVariableW(L"KF2VR_EYE_MASK_CORNERS",cornerText,16);
            if (cornerLength && cornerLength<16) {
                wchar_t* end=nullptr;
                const long value=std::wcstol(cornerText,&end,10);
                if (end && *end==0 && value>=0 && value<=200) corners=static_cast<float>(value);
                else Log("EyeMask corners refused: expected an integer from 0 to 200");
            }
            if (requested && !singlePass) Log("EyeMask requested without single-pass stereo; off");
            else if (requested) {
                eyeMask.Configure(true,corners);
                Log("EyeMask on corners=%.0f%% (runtime mesh first, else a round lens) vrsHidden=4x4",corners);
            }
        }
        singlePassSplit=singlePass && wcsstr(GetCommandLineW(),L"-kf2vr-sp-split")!=nullptr;
        // The game's own two-view lighting matches both eyes' shadows; the
        // per-eye split (-kf2vr-sp-split-lighting) darkened the right eye.
        singlePassStockLighting=singlePass && wcsstr(GetCommandLineW(),L"-kf2vr-sp-split-lighting")==nullptr;
        singlePassSeparateState=singlePass && wcsstr(GetCommandLineW(),L"-kf2vr-sp-separate-state")!=nullptr;
        singlePassRightOcclusion=singlePass && wcsstr(GetCommandLineW(),L"-kf2vr-sp-right-occlusion")!=nullptr;
        singlePassLeftOcclusion=singlePass && wcsstr(GetCommandLineW(),L"-kf2vr-sp-left-occlusion")!=nullptr;
        singlePassOcclusion=singlePass && wcsstr(GetCommandLineW(),L"-kf2vr-sp-no-occlusion")==nullptr;
        eyeCaptureEnabled=stereoRequested && wcsstr(GetCommandLineW(),L"-kf2vr-eye-capture")!=nullptr;
        if (eyeCaptureEnabled) {
            wchar_t logPath[1024]{};
            const auto length=GetEnvironmentVariableW(L"KF2VR_LOG_PATH",logPath,1024);
            if (length && length<1024) {
                eyeCaptureDirectory=logPath;
                const auto slash=eyeCaptureDirectory.find_last_of(L"\\/");
                eyeCaptureDirectory=slash==std::wstring::npos ? std::wstring() : eyeCaptureDirectory.substr(0,slash+1);
            }
            if (eyeCaptureDirectory.empty()) eyeCaptureEnabled=false;
        }
        Log("SinglePass revision=75 verboseLog=%d stereoReflections=1 vrHbao=%d vrReflections=%d sharedFlareOcclusion=1 hbaoEyeOutput=3 hbaoState=1 hbaoBothEyes=1 occlusion=%d queryConstants=1 stereoDepthGuard=2 hbaoViewports=1 sharedEyeShadows=4 rightEyeQuads=1 kf2Visibility=1 leftOcclusion=%d rightEyeState=%d rightOcclusion=%d enabled=%d splitSubmit=%d stockLighting=%d eyeCapture=%d",
            verboseLog?1:0,vrHbao?1:0,vrReflections?1:0,singlePassOcclusion?1:0,singlePassLeftOcclusion?1:0,singlePassSeparateState?1:0,singlePassRightOcclusion?1:0,singlePass?1:0,
            singlePassSplit?1:0,singlePassStockLighting?1:0,eyeCaptureEnabled?1:0);
        if (MH_Initialize()==MH_OK) {
            success=true;
            for (const auto& hook:hooks) {
                const auto status=MH_CreateHook(hook.target,hook.detour,hook.trampoline);
                if (status!=MH_OK) { Log("Prepare hook failed: %s",MH_StatusToString(status)); success=false; break; }
            }
            if (success && stereoRequested && !adapter::focus::CreateHooks(gameBase,&DecideInventoryFocus,&FinishInventoryFocus)) {
                Log("Inventory Focus timing ABI gate refused"); success=false;
            }
            if (success) {
                for (const auto& hook:hooks) if (MH_QueueEnableHook(hook.target)!=MH_OK) success=false;
                if (stereoRequested && (MH_QueueEnableHook(reinterpret_cast<void*>(gameBase+adapter::build::Rva(adapter::focus::WorldTickRva)))!=MH_OK ||
                    MH_QueueEnableHook(reinterpret_cast<void*>(gameBase+adapter::build::Rva(adapter::focus::SimulationDeltaRva)))!=MH_OK)) success=false;
                if (success && MH_ApplyQueued()!=MH_OK) success=false;
            }
            if (!success) { MH_DisableHook(MH_ALL_HOOKS); MH_Uninitialize(); }
        }
    } else Log("Discovery D3D11 WARP creation failed HRESULT=%lx",static_cast<unsigned long>(hr));
    swapchain.Reset(); context.Reset(); device.Reset();
    DestroyWindow(window); UnregisterClassW(className,module);
    return success;
}
}
DWORD WINAPI AdapterMain(void* parameter) {
    const HINSTANCE module=static_cast<HINSTANCE>(parameter);
    wchar_t modulePath[32768]{},gamePath[32768]{};
    if (!GetModuleFileNameW(module,modulePath,32768) || !GetModuleFileNameW(nullptr,gamePath,32768)) return 1;
    // An Epic-managed child cannot inherit the already-running launcher's
    // environment. Authenticate its local session broker only after this exact
    // executable passes the build gate; never consume arbitrary file config.
    adapter::epic::Marker epicMarker;
    const auto epicRequest=adapter::epic::Parse(GetCommandLineW(),epicMarker);
    if (epicRequest!=adapter::epic::Result::NotRequested) {
        std::string epicDigest;
        if (epicRequest!=adapter::epic::Result::Accepted || !HashFile(gamePath,epicDigest) ||
            !adapter::build::Select(epicDigest) || adapter::build::selected!=adapter::build::Store::Epic ||
            adapter::epic::Consume(GetCommandLineW())!=adapter::epic::Result::Accepted) return 4;
    }
    // Launcher sets an explicit workspace path. No default write in the game
    // installation or user profile, and no public IPC endpoint.
    wchar_t logPath[32768]{};
    if (!GetEnvironmentVariableW(L"KF2VR_LOG_PATH",logPath,32768)) return 2;
    GetEnvironmentVariableW(L"KF2VR_STOP_PATH",stopRequestPath,32768);
    const DWORD captureLength=GetEnvironmentVariableW(L"KF2VR_CAPTURE_ROOT",captureRootPath,32768);
    if (!captureLength || captureLength>=32768) captureRootPath[0]=0;
    const DWORD playableLength=GetEnvironmentVariableW(L"KF2VR_PLAYABLE_PATH",playablePath,32768);
    if (!playableLength || playableLength>=32768) playablePath[0]=0;
    logFile=_wfsopen(logPath,L"wb",_SH_DENYWR); // Live fixture readers share this log.
    if (!logFile) return 3;
    selectorDiagnostics=wcsstr(GetCommandLineW(),L"-kf2vr-selector-diagnostic")!=nullptr;
    const bool oneThread=wcsstr(GetCommandLineW(),L"-onethread")!=nullptr;
    threadedRender=!oneThread && wcsstr(GetCommandLineW(),L"-kf2vr-threaded-render")!=nullptr;
    stereoRequested=wcsstr(GetCommandLineW(),L"-kf2vr-stereo")!=nullptr && (oneThread || threadedRender);
    threadedRender=threadedRender && stereoRequested;
    handReplayRequested=wcsstr(GetCommandLineW(),L"-kf2vr-hand-replay")!=nullptr && wcsstr(GetCommandLineW(),L"-onethread")!=nullptr;
    networkRequested=wcsstr(GetCommandLineW(),L"-kf2vr-network")!=nullptr && (stereoRequested || handReplayRequested);
    inputReplayRequested=wcsstr(GetCommandLineW(),L"-kf2vr-input-replay")!=nullptr;
    if (inputReplayRequested) {
        wchar_t path[32768]{};
        const auto length=GetEnvironmentVariableW(L"KF2VR_INPUT_REPLAY",path,32768);
        if (!handReplayRequested || stereoRequested || networkRequested || !length || length>=32768 ||
            wcsstr(GetCommandLineW(),L"-kf2vr-motion-fixture")) {
            Log("ReplayInput refused: requires offline hand-replay/onethread and KF2VR_INPUT_REPLAY; no stereo/network/motion fixture");
            return 3;
        }
        std::ifstream input{std::filesystem::path(path)};
        std::string error;
        if (!replayInput.Load(input,error)) { Log("ReplayInput refused: %s",error.c_str()); return 3; }
        Log("ReplayInput schema=1 seed=%llu owner=first-local-bridge clock=bridge-tick",
            static_cast<unsigned long long>(replayInput.Seed()));
    }
    portalRequested=!networkRequested && wcsstr(GetCommandLineW(),L"-kf2vr-no-portals")==nullptr &&
        (stereoRequested || wcsstr(GetCommandLineW(),L"-kf2vr-portal")!=nullptr)
        && wcsstr(GetCommandLineW(),L"-onethread")!=nullptr;
    adapter::timing::scriptEnabled=wcsstr(GetCommandLineW(),L"-kf2vr-vm-timings")!=nullptr;
    reuseVmIdentity=wcsstr(GetCommandLineW(),L"-kf2vr-no-identity-reuse")==nullptr;
    fastVmIdentity=wcsstr(GetCommandLineW(),L"-kf2vr-fast-vm-identity")!=nullptr;
    batchHandWrites=wcsstr(GetCommandLineW(),L"-kf2vr-batch-hand-writes")!=nullptr;
    adapter::scriptFieldCacheEnabled=wcsstr(GetCommandLineW(),L"-kf2vr-no-metadata-cache")==nullptr;
    adapter::guardedScriptReads=wcsstr(GetCommandLineW(),L"-kf2vr-checked-reads")==nullptr;
    perEyePresentation=wcsstr(GetCommandLineW(),L"-kf2vr-per-eye-presentation")!=nullptr;
    adapter::timing::enabled=adapter::timing::scriptEnabled || wcsstr(GetCommandLineW(),L"-kf2vr-frame-timings")!=nullptr;
    verboseLog=adapter::timing::enabled || wcsstr(GetCommandLineW(),L"-kf2vr-verbose-log")!=nullptr;
    adapter::timing::vmSamplingEnabled=adapter::timing::enabled && !adapter::timing::scriptEnabled;
    adapter::timing::drilldownEnabled=wcsstr(GetCommandLineW(),L"-kf2vr-frame-drilldown")!=nullptr;
    wchar_t percentText[16]{};
    const auto percentLength=GetEnvironmentVariableW(L"KF2VR_EYE_RENDER_PERCENT",percentText,16);
    if (percentLength && (percentLength>=16 || !adapter::ParseEyeRenderPercent(percentText,eyeRenderPercent))) {
        Log("Eye render percentage refused: expected an integer from 50 to 100");return 5;
    }
    {
        wchar_t modeText[32]{};
        const auto modeLength=GetEnvironmentVariableW(L"KF2VR_DLSS",modeText,32);
        adapter::DlssMode mode=adapter::DlssMode::Off;
        if (modeLength && (modeLength>=32 || !adapter::ParseDlssMode(modeText,mode))) {
            Log("DLSS mode refused: expected off, dlaa, quality, balanced, performance or ultraperformance");
            mode=adapter::DlssMode::Off;
        }
        std::wstring ngxDirectory,dataDirectory;
        if (mode!=adapter::DlssMode::Off) {
            wchar_t text[1024]{};
            const auto length=GetEnvironmentVariableW(L"KF2VR_NGX_DIR",text,1024);
            if (length && length<1024) ngxDirectory=text;
            wchar_t local[MAX_PATH]{};
            const auto localLength=GetEnvironmentVariableW(L"LOCALAPPDATA",local,MAX_PATH);
            if (localLength && localLength<MAX_PATH) {
                dataDirectory=std::wstring(local)+L"\\KF2VR";
                CreateDirectoryW(dataDirectory.c_str(),nullptr);
                dataDirectory+=L"\\ngx";
                CreateDirectoryW(dataDirectory.c_str(),nullptr);
            }
        }
        dlss.Configure(mode,ngxDirectory,dataDirectory);
        wchar_t sharpText[8]{};
        const auto sharpLength=GetEnvironmentVariableW(L"KF2VR_DLSS_SHARPNESS",sharpText,8);
        if (sharpLength && sharpLength<8) {
            wchar_t* end=nullptr;
            const long value=std::wcstol(sharpText,&end,10);
            if (end && *end==0 && value>=0 && value<=100) dlss.SetSharpness(static_cast<float>(value)/100.0f);
            else Log("DLSS sharpness refused: expected an integer from 0 to 100");
        }
        Log("DLSS revision=2 mode=%s sharpness=%.2f ngxDirectory=%ls",adapter::DlssModeName(mode),dlss.Sharpness(),
            ngxDirectory.c_str());
        {
            wchar_t text[16]{};
            DWORD length=GetEnvironmentVariableW(L"KF2VR_QUAD_VIEWS",text,16);
            quadRequested=length && length<16 && _wcsicmp(text,L"1")==0;
            length=GetEnvironmentVariableW(L"KF2VR_QUAD_VIEWS_SIZE",text,16);
            if (length && length<16) {
                wchar_t* end=nullptr; const long value=std::wcstol(text,&end,10);
                if (end && *end==0 && value>=35 && value<=70) quadPercent=static_cast<unsigned>(value);
                else Log("QuadViews size refused: expected an integer from 35 to 70");
            }
        }
        {
            wchar_t text[16]{};
            const DWORD length=GetEnvironmentVariableW(L"KF2VR_DLSS_FOVEA",text,16);
            const bool on=mode!=adapter::DlssMode::Off && length && length<16 && (_wcsicmp(text,L"1")==0 || _wcsicmp(text,L"on")==0);
            long crop=50, feather=20;
            wchar_t number[16]{};
            DWORD numberLength=GetEnvironmentVariableW(L"KF2VR_DLSS_FOVEA_CROP",number,16);
            if (numberLength && numberLength<16) {
                wchar_t* end=nullptr; const long value=std::wcstol(number,&end,10);
                if (end && *end==0 && value>=20 && value<=100) crop=value;
                else Log("DLSS fovea crop refused: expected an integer from 20 to 100");
            }
            numberLength=GetEnvironmentVariableW(L"KF2VR_DLSS_FOVEA_FEATHER",number,16);
            if (numberLength && numberLength<16) {
                wchar_t* end=nullptr; const long value=std::wcstol(number,&end,10);
                if (end && *end==0 && value>=0 && value<=100) feather=value;
                else Log("DLSS fovea feather refused: expected an integer from 0 to 100");
            }
            const DWORD showLength=GetEnvironmentVariableW(L"KF2VR_DLSS_FOVEA_SHOW",text,16);
            const bool show=showLength && showLength<16 && _wcsicmp(text,L"1")==0;
            if (on) {
                dlss.ConfigureFovea(true,crop/100.f,feather/100.f,show);
                Log("DLSS fovea on crop=%ld%% of each axis feather=%ld%% show=%d smoothMs=%.0f",crop,feather,show ? 1 : 0,
                    gazePolicyConfig.smoothMs);
            }
        }
        wchar_t bileText[4]{};
        const auto bileLength=GetEnvironmentVariableW(L"KF2VR_HIDE_BILE_LENS",bileText,4);
        hideBileLens=bileLength==1 && bileText[0]==L'1';
        Log("BileLens revision=1 hidden=%d",hideBileLens?1:0);
        wchar_t bloodText[4]{};
        const auto bloodLength=GetEnvironmentVariableW(L"KF2VR_HIDE_BLOOD_LENS",bloodText,4);
        hideBloodLens=bloodLength==1 && bloodText[0]==L'1';
        Log("BloodLens revision=1 hidden=%d",hideBloodLens?1:0);
    }
    Log("RenderPerformance eyeRenderPercent=%u frameTimings=%d vmTimings=%d",eyeRenderPercent,
        adapter::timing::enabled,adapter::timing::scriptEnabled);
    Log("RenderExperiment revision=1 identityReuse=%d",reuseVmIdentity);
    Log("VmEntryExperiment revision=1 fastIdentity=%d",fastVmIdentity);
    Log("HandWriteExperiment revision=1 batched=%d",batchHandWrites);
    Log("MetadataExperiment revision=1 fieldCache=%d",adapter::scriptFieldCacheEnabled);
    Log("ReadExperiment revision=1 guardedReads=%d",adapter::guardedScriptReads);
    Log("PresentationExperiment revision=1 perEyeFinalize=%d",perEyePresentation);
    Log("ThreadedRender revision=1 requested=%d",threadedRender);
    Log("KF2VR_ADAPTER revision=2 mode=%s pid=%lu",stereoRequested?"local-stereo-experiment":handReplayRequested?"local-hand-replay":"passive",GetCurrentProcessId());
    std::string digest;
    if (!HashFile(gamePath,digest) || !adapter::build::Select(digest)) { Log("Build gate refused sha256=%s",digest.c_str()); return 4; }
    // Avoid a trailing -benchmark token: UE3 can parse that suffix as its
    // engine benchmark switch, advancing simulation with a fixed timestep.
    if (wcsstr(GetCommandLineW(),L"-kf2vr-perf-capture")) {
        wchar_t benchmarkPath[32768]{};
        const auto length=GetEnvironmentVariableW(L"KF2VR_BENCHMARK_PATH",benchmarkPath,32768);
        if (!stereoRequested || !length || length>=32768 ||
            !(benchmarkFile=_wfsopen(benchmarkPath,L"wb",_SH_DENYWR))) {
            Log("Benchmark capture refused: stereo and owned CSV path required");return 6;
        }
        std::setvbuf(benchmarkFile,nullptr,_IOFBF,1024*1024);
        std::fputs("tickMs,intervalMs,phase,submitted,renderable,focused,headTracked,menu,width,height,periodMs,headX,headY,headZ,headQx,headQy,headQz,headQw,pawnX,pawnY,pawnZ,depthPrepassLeft,depthPrepassRight,prepassOverrideLeft,prepassOverrideRight\n",benchmarkFile);
    }
    gameBase=reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    renderQueue.Initialise(gameBase);
    if (benchmarkFile) {
        renderPassReadbackVerified=adapter::VerifyRenderPassReadback(gameBase);
        Log("RenderPassReadback revision=1 verified=%d",renderPassReadbackVerified);
    }
    if(adapter::timing::drilldownEnabled) {
        wchar_t path[32768]{};
        const auto length=GetEnvironmentVariableW(L"KF2VR_FRAME_DETAIL_PATH",path,32768);
        if(!benchmarkFile || !adapter::timing::enabled || !length || length>=32768 ||
            !(frameDrilldown.file=_wfsopen(path,L"wb",_SH_DENYWR))) {
            Log("FrameDrilldown refused: benchmark, timings and owned output required");return 6;
        }
        const auto spanPath=std::filesystem::path(path).parent_path()/L"frame-spans.csv";
        frameDrilldown.spans=_wfsopen(spanPath.c_str(),L"wb",_SH_DENYWR);
        if(!frameDrilldown.spans) { Log("FrameDrilldown refused: span output unavailable");return 6; }
        std::setvbuf(frameDrilldown.file,nullptr,_IOFBF,1024*1024);
        std::setvbuf(frameDrilldown.spans,nullptr,_IOFBF,1024*1024);frameDrilldown.Header();
        Log("FrameDrilldown enabled=1 revision=1 cpuCounter=GetThreadTimes perFrame=1");
    }
    if (portalRequested) { portalCapture.Initialize(gameBase,&Log); portalHitscan.Initialise(gameBase,&Log); }
    if (stereoRequested || handReplayRequested) {
        demo=new DemoRuntime();
        // KF2 caches a disconnected XInput slot and then skips polling it.
        // Advertise a neutral controller before engine startup, not only once
        // XR becomes ready. Real actions still require focused, fresh XR input.
        virtualPadEnabled.store(true,std::memory_order_release);
        singleViewDiagnostic=wcsstr(GetCommandLineW(),L"-kf2vr-singleview")!=nullptr;
        demo->stereo.SetSingleViewDiagnostic(singleViewDiagnostic);
        if (singleViewDiagnostic) Log("Diagnostic mode: one native view displayed to both eyes; not binocular stereo");
    }
    Log("Build verified sha256=%s base=%p",digest.c_str(),reinterpret_cast<void*>(gameBase));
    presentationCapture.Initialize(handReplayRequested,captureRootPath);
    promoLog.Start();
    motionRuntime.Configure(stereoRequested,handReplayRequested,&Log);
    if (!InstallHooks(module)) {
        motionRuntime.Shutdown();
        Log("Hook setup failed; original game continues"); return 5;
    }
    Log("Hooks enabled together; mode=%s portals=%d",stereoRequested?"local stereo experiment":handReplayRequested?"local hand replay; stock renderer; no XR session":portalRequested?"local portal gameplay; stock renderer; no XR session":"passive; no engine fields mutated; no XR session",portalRequested);
    return 0;
}
