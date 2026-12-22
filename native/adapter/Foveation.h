#pragma once
// Eye-tracked variable rate shading: the rings around the gaze and the tile
// pattern NVIDIA's D3D11 VRS reads. Pure arithmetic; no Direct3D, no OpenXR.
//
// Single-pass stereo draws both eyes side by side in one target, so one
// pattern covers the whole target: each eye's rect gets rings around that
// eye's own gaze point. Ported from the owner's Black Ops 3 and DOOM Eternal
// mods (same rings, same rates, same text form).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace kf2vr::adapter::foveation {

// NVIDIA's D3D11 rates, finest first (NV_PIXEL_SHADING_RATE 5..11 in order).
enum class Rate : std::uint8_t { R1x1, R2x1, R1x2, R2x2, R4x2, R2x4, R4x4 };
inline constexpr const char* kRateNames[]{"1x1","2x1","1x2","2x2","4x2","2x4","4x4"};
inline constexpr int kRatePixels[]{1,2,2,4,8,8,16};
inline const char* Name(Rate r) noexcept { return kRateNames[static_cast<int>(r)]; }
inline int Pixels(Rate r) noexcept { return kRatePixels[static_cast<int>(r)]; }

inline std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front()==' ' || s.front()=='\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back()==' ' || s.back()=='\t')) s.remove_suffix(1);
    return s;
}
inline bool ParseRate(std::string_view text, Rate& out) noexcept {
    text=Trim(text);
    for (int i=0;i<7;++i) if (text==kRateNames[i]) { out=static_cast<Rate>(i); return true; }
    return false;
}

// Up to 8 rings, each "degrees from the gaze, inside which this rate", then
// the rate beyond the last ring.
struct Rings {
    int count=0;
    float degrees[8]{};
    Rate rate[8]{};
    Rate outer=Rate::R1x1;
};
// The default: every pixel inside 20 degrees, half the shading out to 35, a
// quarter beyond. (BO3's 14:1x1,26:2x2,2x4 shaded under a fifth of a
// wide-field headset's pixels: too soft in KF2.)
inline Rings DefaultRings() noexcept {
    Rings r; r.count=2;
    r.degrees[0]=20; r.rate[0]=Rate::R1x1;
    r.degrees[1]=35; r.rate[1]=Rate::R2x1;
    r.outer=Rate::R2x2;
    return r;
}
// "14:1x1,26:2x2,2x4": rings in increasing degrees within (0, 90], the last
// bare rate the outer one. False, out untouched, on anything else.
inline bool ParseRings(std::string_view text, Rings& out) noexcept {
    Rings r;
    bool outer=false;
    while (true) {
        const auto comma=text.find(',');
        const std::string_view part=Trim(text.substr(0,comma));
        if (outer || part.empty()) return false; // Nothing may follow the outer rate.
        const auto colon=part.find(':');
        if (colon==std::string_view::npos) {
            if (!ParseRate(part,r.outer)) return false;
            outer=true;
        } else {
            if (r.count==8) return false;
            const std::string number(Trim(part.substr(0,colon)));
            char* end=nullptr;
            const float degrees=std::strtof(number.c_str(),&end);
            if (number.empty() || end!=number.c_str()+number.size() || !(degrees>0.f) || degrees>90.f) return false;
            if (r.count && degrees<=r.degrees[r.count-1]) return false;
            if (!ParseRate(part.substr(colon+1),r.rate[r.count])) return false;
            r.degrees[r.count++]=degrees;
        }
        if (comma==std::string_view::npos) break;
        text.remove_prefix(comma+1);
    }
    if (!outer || r.count==0) return false;
    out=r;
    return true;
}

// One eye's field as tangents (OpenXR's angles through tan): left and down
// are negative for a centred eye. Gaze tangents: x right, y up, (0,0) ahead.
struct EyeField { float tanLeft=-1, tanRight=1, tanUp=1, tanDown=-1; };
struct EyeRect { unsigned x=0, y=0, width=0, height=0; };
struct EyeGaze { float tx=0, ty=0; };

// A unit direction in the eye's own frame (+X right, +Y up, -Z forward) as
// tangents. False when it does not point forward of the eye.
inline bool DirectionToTangents(float x, float y, float z, EyeGaze& out) noexcept {
    if (!(z<-1e-3f) || !std::isfinite(x) || !std::isfinite(y)) return false;
    out={x/-z, y/-z};
    return true;
}
// The gaze clamped into the eye's field (a gaze past the picture's edge keeps
// the sharp ring on the nearest edge rather than off the picture).
inline EyeGaze ClampToField(EyeGaze g, const EyeField& f) noexcept {
    return {std::clamp(g.tx,f.tanLeft,f.tanRight), std::clamp(g.ty,f.tanDown,f.tanUp)};
}
// A pixel position (the pixel's own coordinates, x right, y down) of the
// eye's rect as tangents of its field.
inline EyeGaze PixelToTangents(float px, float py, const EyeRect& r, const EyeField& f) noexcept {
    const float u=(px-r.x)/static_cast<float>(r.width), v=(py-r.y)/static_cast<float>(r.height);
    return {f.tanLeft+u*(f.tanRight-f.tanLeft), f.tanUp-v*(f.tanUp-f.tanDown)};
}
// The gaze as a pixel of the eye's rect (inverse of PixelToTangents).
inline void TangentsToPixel(EyeGaze g, const EyeRect& r, const EyeField& f, float& px, float& py) noexcept {
    px=r.x+(g.tx-f.tanLeft)/(f.tanRight-f.tanLeft)*r.width;
    py=r.y+(f.tanUp-g.ty)/(f.tanUp-f.tanDown)*r.height;
}
// Cosine of the angle between two tangent directions.
inline float CosBetween(EyeGaze a, EyeGaze b) noexcept {
    const float dot=a.tx*b.tx+a.ty*b.ty+1.f;
    return dot/std::sqrt((a.tx*a.tx+a.ty*a.ty+1.f)*(b.tx*b.tx+b.ty*b.ty+1.f));
}
// The ring index (0 innermost, rings.count the outer rate) of a direction
// whose angle to the gaze has this cosine. cosRing: each ring's cos(degrees).
inline std::uint8_t RingOf(float cosine, const Rings& rings, const float* cosRing) noexcept {
    for (int i=0;i<rings.count;++i) if (cosine>=cosRing[i]) return static_cast<std::uint8_t>(i);
    return static_cast<std::uint8_t>(rings.count);
}

struct Eye { EyeRect rect; EyeField field; EyeGaze gaze; };
// The pattern for a target of tilesW x tilesH tiles of tile pixels. Each tile
// takes the finest ring of any eye rect it touches, judged at the tile's
// centre clamped into that rect; tiles outside both rects take the outer rate
// (nothing is drawn there).
inline void BuildPattern(const Rings& rings, const Eye* eyes, unsigned eyeCount, unsigned tilesW, unsigned tilesH,
                         unsigned tile, std::vector<std::uint8_t>& out) {
    out.assign(static_cast<std::size_t>(tilesW)*tilesH,static_cast<std::uint8_t>(rings.count));
    float cosRing[8]{};
    for (int i=0;i<rings.count;++i) cosRing[i]=std::cos(rings.degrees[i]*3.14159265f/180.f);
    for (unsigned e=0;e<eyeCount;++e) {
        const Eye& eye=eyes[e];
        if (!eye.rect.width || !eye.rect.height) continue;
        const unsigned x0=eye.rect.x/tile, y0=eye.rect.y/tile;
        const unsigned x1=std::min(tilesW,(eye.rect.x+eye.rect.width+tile-1)/tile);
        const unsigned y1=std::min(tilesH,(eye.rect.y+eye.rect.height+tile-1)/tile);
        const float left=static_cast<float>(eye.rect.x), right=static_cast<float>(eye.rect.x+eye.rect.width);
        const float top=static_cast<float>(eye.rect.y), bottom=static_cast<float>(eye.rect.y+eye.rect.height);
        for (unsigned ty=y0;ty<y1;++ty) {
            const float py=std::clamp((ty+.5f)*tile,top,bottom);
            for (unsigned tx=x0;tx<x1;++tx) {
                const float px=std::clamp((tx+.5f)*tile,left,right);
                const std::uint8_t ring=RingOf(CosBetween(PixelToTangents(px,py,eye.rect,eye.field),eye.gaze),rings,cosRing);
                auto& cell=out[static_cast<std::size_t>(ty)*tilesW+tx];
                cell=std::min(cell,ring);
            }
        }
    }
}
// A pixel rectangle of the target (x right, y down) shaded at the innermost
// ring's rate whatever the gaze: the spatial HUD's panels, so text you read
// from the corner of your eye stays sharp.
struct PixelRect { float x0=0, y0=0, x1=0, y1=0; };
inline void ForceFine(std::vector<std::uint8_t>& pattern, unsigned tilesW, unsigned tilesH, unsigned tile,
                      const PixelRect* rects, unsigned count) {
    for (unsigned i=0;i<count;++i) {
        const PixelRect& r=rects[i];
        if (!(r.x1>r.x0) || !(r.y1>r.y0)) continue;
        const unsigned x0=static_cast<unsigned>(std::max(0.f,r.x0))/tile, y0=static_cast<unsigned>(std::max(0.f,r.y0))/tile;
        const unsigned x1=std::min(tilesW,static_cast<unsigned>(std::max(0.f,std::ceil(r.x1/tile))));
        const unsigned y1=std::min(tilesH,static_cast<unsigned>(std::max(0.f,std::ceil(r.y1/tile))));
        for (unsigned y=y0;y<y1;++y) for (unsigned x=x0;x<x1;++x) pattern[static_cast<std::size_t>(y)*tilesW+x]=0;
    }
}
// Never coarser than 2x2 (a quarter): an upscaler (DLSS below DLAA) already
// renders fewer pixels than it shows, and coarser blocks are past what it
// can rebuild.
inline void CapAtQuarter(Rings& rings) noexcept {
    for (int i=0;i<rings.count;++i) if (rings.rate[i]>Rate::R2x2) rings.rate[i]=Rate::R2x2;
    if (rings.outer>Rate::R2x2) rings.outer=Rate::R2x2;
}


// ---- The gaze policy (the owner's BO3 mod, from his Cheeky layer) ----
// A valid sample moves the smoothed point 1 - exp(-dt / smoothMs) of the way
// (0: the sample itself); the raw point is the sample. Through an invalid one
// (a blink, a lost pupil) both are held for holdMs, then glide back to
// straight ahead (0, 0) over returnMs. Points are head-frame tangents.
struct PolicyConfig { float smoothMs=50, holdMs=180, returnMs=250; };
struct Policy {
    bool has=false, returning=false;
    double lastUpdateMs=0, lastValidMs=0;
    float raw[2]{}, smooth[2]{}, retRaw[2]{}, retSmooth[2]{};
};
struct PolicyOut { bool rawValid=false, smoothValid=false, tracking=false; EyeGaze raw{}, smooth{}; };
inline PolicyOut UpdatePolicy(Policy& p, const PolicyConfig& c, bool valid, float tx, float ty, double nowMs) noexcept {
    PolicyOut o;
    if (valid && std::isfinite(tx) && std::isfinite(ty)) {
        if (!p.has) { p.raw[0]=p.smooth[0]=tx; p.raw[1]=p.smooth[1]=ty; p.has=true; }
        else {
            const double dt=std::max(nowMs-p.lastUpdateMs,0.0);
            const double a=c.smoothMs<=0 ? 1.0 : 1.0-std::exp(-dt/c.smoothMs);
            p.smooth[0]+=static_cast<float>(a*(tx-p.smooth[0])); p.smooth[1]+=static_cast<float>(a*(ty-p.smooth[1]));
            p.raw[0]=tx; p.raw[1]=ty;
        }
        p.lastUpdateMs=nowMs; p.lastValidMs=nowMs; p.returning=false;
        o.tracking=o.rawValid=o.smoothValid=true;
        o.raw={p.raw[0],p.raw[1]}; o.smooth={p.smooth[0],p.smooth[1]};
        return o;
    }
    if (!p.has) return o;
    p.lastUpdateMs=nowMs;
    const double since=std::max(nowMs-p.lastValidMs,0.0);
    if (since<=c.holdMs) {
        o.rawValid=o.smoothValid=true; o.raw={p.raw[0],p.raw[1]}; o.smooth={p.smooth[0],p.smooth[1]};
        return o;
    }
    if (!p.returning) {
        p.returning=true;
        p.retRaw[0]=p.raw[0]; p.retRaw[1]=p.raw[1]; p.retSmooth[0]=p.smooth[0]; p.retSmooth[1]=p.smooth[1];
    }
    const float k=static_cast<float>(c.returnMs<=0 ? 1.0 : std::min((since-c.holdMs)/c.returnMs,1.0));
    o.rawValid=o.smoothValid=k<1;
    o.raw={p.retRaw[0]*(1-k),p.retRaw[1]*(1-k)}; o.smooth={p.retSmooth[0]*(1-k),p.retSmooth[1]*(1-k)};
    if (k>=1) p.has=false; // Straight ahead again: the next valid sample starts afresh.
    return o;
}

// ---- The foveated upscale's crop (DLSS on a crop around the gaze) ----
// One axis's crop: share of the axis in whole steps, at least two steps, never
// more than the axis.
inline unsigned CropSize(unsigned axis, float share, unsigned step) noexcept {
    if (step<1) step=1;
    if (axis<2*step) return axis;
    const float s=std::isfinite(share) ? std::clamp(share,0.f,1.f) : 1.f;
    unsigned n=static_cast<unsigned>(std::lround(axis*s/step))*step;
    n=std::max(n,2*step);
    return std::min(n,axis);
}
// The crop's output size at the eye's own input-to-output scale.
inline unsigned CropOutput(unsigned crop, unsigned inAxis, unsigned outAxis) noexcept {
    if (!inAxis) return crop;
    if (crop>=inAxis) return outAxis;
    return static_cast<unsigned>(std::llround(static_cast<double>(crop)*outAxis/inAxis));
}
struct CropState { bool has=false; int ox=0, oy=0; };
struct CropPlace { int ox=0, oy=0, dx=0, dy=0; bool reset=false; };
// The origin for a centre: kept while within a step of the last (a dead zone
// against tracker noise), else snapped to the step grid; inside the picture.
inline int PlaceAxis(float centre, unsigned axis, unsigned crop, unsigned step, bool has, int last) noexcept {
    const int hi=static_cast<int>(axis)-static_cast<int>(crop);
    if (hi<=0) return 0;
    const float want=centre-crop*.5f;
    int o;
    if (has && std::fabs(want-last)<static_cast<float>(step)) o=last;
    else o=static_cast<int>(std::lround(want/step))*static_cast<int>(step);
    return std::clamp(o,0,hi);
}
// The crop of cw x ch in an eye of iw x ih at the gaze pixel (gx, gy). A move
// past jumpShare of the crop (or two steps) restarts DLSS's history; a smaller
// one is carried in the motion vectors (dx, dy).
inline CropPlace PlaceCrop(CropState& st, unsigned iw, unsigned ih, unsigned cw, unsigned ch, float gx, float gy,
                           unsigned step, float jumpShare) noexcept {
    CropPlace p;
    step=std::max(step,1u);
    if (!std::isfinite(gx) || !std::isfinite(gy)) { gx=iw*.5f; gy=ih*.5f; }
    p.ox=PlaceAxis(gx,iw,cw,step,st.has,st.ox);
    p.oy=PlaceAxis(gy,ih,ch,step,st.has,st.oy);
    if (!st.has) p.reset=true;
    else {
        p.dx=p.ox-st.ox; p.dy=p.oy-st.oy;
        const float lx=std::max(jumpShare*cw,2.f*step), ly=std::max(jumpShare*ch,2.f*step);
        if (std::abs(p.dx)>lx || std::abs(p.dy)>ly) { p.reset=true; p.dx=p.dy=0; }
    }
    st.has=true; st.ox=p.ox; st.oy=p.oy;
    return p;
}
// The field of a window of the eye's picture (pixels, y down) of outW x outH:
// a view drawn with it shows exactly the window's part of the whole view.
inline EyeField WindowField(const EyeField& f, int x, int y, unsigned width, unsigned height, unsigned outW, unsigned outH) noexcept {
    const float perX=(f.tanRight-f.tanLeft)/static_cast<float>(outW), perY=(f.tanUp-f.tanDown)/static_cast<float>(outH);
    return {f.tanLeft+perX*static_cast<float>(x), f.tanLeft+perX*static_cast<float>(x+static_cast<int>(width)),
            f.tanUp-perY*static_cast<float>(y), f.tanUp-perY*static_cast<float>(y+static_cast<int>(height))};
}
// How much of the DLSS crop an output pixel centre takes: 1 inside, 0 outside,
// a linear band of feather pixels inside its edge; no band where the crop
// meets the eye's own edge. The compose shader is this, line for line.
inline float CropWeight(float x, float y, float rx, float ry, float rw, float rh, float feather, unsigned ow, unsigned oh) noexcept {
    if (x<rx || y<ry || x>=rx+rw || y>=ry+rh) return 0;
    if (!(feather>0)) return 1;
    float d=feather;
    if (rx>0) d=std::min(d,x-rx);
    if (ry>0) d=std::min(d,y-ry);
    if (rx+rw<ow) d=std::min(d,rx+rw-x);
    if (ry+rh<oh) d=std::min(d,ry+rh-y);
    return std::clamp(d/feather,0.f,1.f);
}

// ---- The hidden area (the eye mask) in the VRS pattern ----
// Tiles wholly inside one hidden rectangle (pixels) take value `hidden`, the
// coarsest rate: nothing there is ever seen, but full-screen passes still
// shade it.
inline void MarkHidden(std::vector<std::uint8_t>& pattern, unsigned tilesW, unsigned tilesH, unsigned tile,
                       const PixelRect* rects, std::size_t count, std::uint8_t hidden) {
    for (std::size_t i=0;i<count;++i) {
        const PixelRect& r=rects[i];
        if (!(r.x1>r.x0) || !(r.y1>r.y0)) continue;
        const unsigned x0=static_cast<unsigned>(std::max(0.f,std::ceil(r.x0/tile))), y0=static_cast<unsigned>(std::max(0.f,std::ceil(r.y0/tile)));
        const unsigned x1=std::min(tilesW,static_cast<unsigned>(std::max(0.f,std::floor(r.x1/tile))));
        const unsigned y1=std::min(tilesH,static_cast<unsigned>(std::max(0.f,std::floor(r.y1/tile))));
        for (unsigned y=y0;y<y1;++y) for (unsigned x=x0;x<x1;++x) {
            auto& cell=pattern[static_cast<std::size_t>(y)*tilesW+x];
            if (cell!=0) cell=hidden; // A HUD panel's sharp tile stays sharp.
        }
    }
}

// The share of full-rate shading the pattern leaves inside the eye rects
// (1: nothing saved), for the log.
inline float ShadingShare(const Rings& rings, const std::vector<std::uint8_t>& pattern, const Eye* eyes,
                          unsigned eyeCount, unsigned tilesW, unsigned tile) {
    double full=0, shaded=0;
    for (unsigned e=0;e<eyeCount;++e) {
        const EyeRect& r=eyes[e].rect;
        for (unsigned ty=r.y/tile;ty<(r.y+r.height+tile-1)/tile;++ty)
            for (unsigned tx=r.x/tile;tx<(r.x+r.width+tile-1)/tile;++tx) {
                const std::size_t i=static_cast<std::size_t>(ty)*tilesW+tx;
                if (i>=pattern.size()) continue;
                const int ring=pattern[i];
                const Rate rate=ring<rings.count ? rings.rate[ring] : ring==rings.count ? rings.outer : Rate::R4x4;
                full+=1; shaded+=1.0/Pixels(rate);
            }
    }
    return full>0 ? static_cast<float>(shaded/full) : 1.f;
}

}
