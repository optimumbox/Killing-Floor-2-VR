#include "../Foveation.h"

#include <cmath>
#include <cstdio>

using namespace kf2vr::adapter::foveation;

namespace {
int failures=0;
void Expect(bool condition, const char* what) {
    if (!condition) { std::printf("FAIL: %s\n",what); ++failures; }
}
bool Near(double a, double b, double tolerance=1e-4) { return std::fabs(a-b)<=tolerance; }
std::uint8_t At(const std::vector<std::uint8_t>& p, unsigned tilesW, unsigned x, unsigned y) { return p[y*tilesW+x]; }
}

int main() {
    // Rings: the text form, its limits and the default.
    Rings r;
    Expect(ParseRings("14:1x1,26:2x2,2x4",r) && r.count==2 && r.degrees[1]==26 && r.rate[1]==Rate::R2x2 &&
           r.outer==Rate::R2x4,"three-part rings parse");
    Expect(ParseRings(" 10 : 1x1 , 4x4 ",r) && r.count==1 && r.outer==Rate::R4x4,"spaces are allowed");
    Rings untouched=DefaultRings();
    Expect(!ParseRings("26:1x1,14:2x2,2x4",untouched) && untouched.degrees[0]==20,"rings must increase; refusal leaves out alone");
    Expect(!ParseRings("14:1x1,26:2x2",r),"an outer rate is required");
    Expect(!ParseRings("2x4",r),"at least one ring is required");
    Expect(!ParseRings("14:1x1,2x4,26:2x2",r),"nothing follows the outer rate");
    Expect(!ParseRings("0:1x1,2x4",r) && !ParseRings("91:1x1,2x4",r),"degrees within (0, 90]");
    Expect(!ParseRings("14:3x3,2x4",r) && !ParseRings("x:1x1,2x4",r),"bad rate or number");
    Expect(!ParseRings("",r) && !ParseRings("14:1x1,,2x4",r),"empty parts");

    // Tangents and pixels: a centred 90-degree eye of 100x100 at x=100.
    const EyeRect rect{100,0,100,100};
    const EyeField field{-1,1,1,-1};
    float px=0, py=0;
    TangentsToPixel({0,0},rect,field,px,py);
    Expect(Near(px,150) && Near(py,50),"straight ahead is the rect's centre");
    TangentsToPixel({1,1},rect,field,px,py);
    Expect(Near(px,200) && Near(py,0),"up-right corner");
    const EyeGaze back=PixelToTangents(175,25,rect,field);
    Expect(Near(back.tx,.5) && Near(back.ty,.5),"pixel to tangents inverts");
    EyeGaze g{};
    Expect(DirectionToTangents(0,0,-1,g) && Near(g.tx,0) && Near(g.ty,0),"forward is (0,0)");
    Expect(DirectionToTangents(std::sin(.3f),0,-std::cos(.3f),g) && Near(g.tx,std::tan(.3)),"yawed gaze");
    Expect(!DirectionToTangents(0,0,1,g) && !DirectionToTangents(1,0,0,g),"behind or beside is no gaze");
    const EyeGaze clamped=ClampToField({3,-3},field);
    Expect(Near(clamped.tx,1) && Near(clamped.ty,-1),"a gaze past the edge clamps to it");
    Expect(Near(CosBetween({0,0},{1,0}),std::cos(3.14159265/4)),"45 degrees between ahead and tan 1");

    // Pattern: two 90-degree eyes side by side in 4x2 tiles of 16 (64x32,
    // each eye 32x32). Rings 30:1x1 and the outer 2x2.
    Rings simple; simple.count=1; simple.degrees[0]=30; simple.rate[0]=Rate::R1x1; simple.outer=Rate::R2x2;
    Eye eyes[2];
    eyes[0].rect={0,0,32,32}; eyes[1].rect={32,0,32,32};
    eyes[0].field=eyes[1].field={-1,1,1,-1};
    std::vector<std::uint8_t> p;
    BuildPattern(simple,eyes,2,4,2,16,p);
    // Tile centres are at tangents +-0.5 (26.6 degrees off-axis, 35.3 on the
    // diagonal): with the gaze ahead, none is inside 30 degrees diagonally.
    Expect(p.size()==8 && At(p,4,0,0)==1 && At(p,4,3,1)==1,"diagonal tiles are outer with a centred gaze");
    eyes[1].gaze={.5f,.5f}; // The right eye looks at its top-right tile.
    BuildPattern(simple,eyes,2,4,2,16,p);
    Expect(At(p,4,3,0)==0,"the gazed tile is sharp");
    Expect(At(p,4,0,0)==1 && At(p,4,1,0)==1,"the other eye keeps its own gaze");
    // A target wider than the pair: tiles past the pair take the outer rate.
    BuildPattern(simple,eyes,2,6,2,16,p);
    Expect(At(p,6,5,0)==1 && At(p,6,3,0)==0,"tiles beyond the pair are outer");
    // A tile straddling the seam takes the finer of the two eyes.
    eyes[0].rect={0,0,24,32}; eyes[1].rect={24,0,24,32};
    eyes[0].gaze={1,0}; eyes[1].gaze={-1,0};
    BuildPattern(simple,eyes,2,3,2,16,p);
    Expect(At(p,3,1,0)==0,"the seam tile is sharp where either eye is");
    // Shading share: all 1x1 is 1; all 2x2 is a quarter.
    Rings flat; flat.count=1; flat.degrees[0]=90; flat.rate[0]=Rate::R1x1; flat.outer=Rate::R2x2;
    eyes[0].rect={0,0,32,32}; eyes[1].rect={32,0,32,32}; eyes[0].gaze=eyes[1].gaze={};
    BuildPattern(flat,eyes,2,4,2,16,p);
    Expect(Near(ShadingShare(flat,p,eyes,2,4,16),1),"all sharp is a share of 1");
    std::vector<std::uint8_t> coarse(8,1);
    Expect(Near(ShadingShare(flat,coarse,eyes,2,4,16),.25),"all 2x2 is a quarter");

    // HUD rects: tiles they touch are sharp; the cap stops at a quarter.
    std::vector<std::uint8_t> q(8,1);
    const PixelRect hud[1]{{20,3,40,10}};
    ForceFine(q,4,2,16,hud,1);
    Expect(At(q,4,1,0)==0 && At(q,4,2,0)==0 && At(q,4,0,0)==1 && At(q,4,1,1)==1,"HUD rect tiles are sharp");
    const PixelRect outside[1]{{-50,-50,-10,-10}};
    ForceFine(q,4,2,16,outside,1);
    Expect(At(q,4,0,0)==1,"a rect off the target changes nothing");
    Rings capped; Expect(ParseRings("14:1x1,26:4x4,2x4",capped),"parse for cap");
    CapAtQuarter(capped);
    Expect(capped.rate[0]==Rate::R1x1 && capped.rate[1]==Rate::R2x2 && capped.outer==Rate::R2x2,"capped at 2x2");
    Expect(DefaultRings().degrees[0]==20 && DefaultRings().outer==Rate::R2x2,"default rings");

    if (failures) { std::printf("%d failure(s)\n",failures); return 1; }
    std::printf("foveation: all passed\n");
    return 0;
}
