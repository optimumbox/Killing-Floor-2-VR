#include "SharedDraws.h"
#include <wrl/client.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <map>

namespace kf2vr::adapter {
using Microsoft::WRL::ComPtr;
namespace {
using Tokens=std::vector<std::uint32_t>;

// ---- DXBC container ------------------------------------------------------
// The container's checksum: MD5 with its own padding of the last block.
std::array<std::uint32_t,4> Checksum(const std::byte* data,std::size_t size) {
    std::array<std::uint32_t,4> state{0x67452301,0xefcdab89,0x98badcfe,0x10325476};
    static constexpr std::uint32_t k[64]{
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
    static constexpr int s[4][4]{{7,12,17,22},{5,9,14,20},{4,11,16,23},{6,10,15,21}};
    const auto block=[&](const std::byte* bytes) {
        std::uint32_t m[16]; std::memcpy(m,bytes,64);
        auto [a,b,c,d]=state;
        for (unsigned i=0;i<64;++i) {
            std::uint32_t f; unsigned g;
            if (i<16) { f=(b&c)|(~b&d); g=i; }
            else if (i<32) { f=(d&b)|(~d&c); g=(5*i+1)&15; }
            else if (i<48) { f=b^c^d; g=(3*i+5)&15; }
            else { f=c^(b|~d); g=(7*i)&15; }
            const std::uint32_t next=b+std::rotl(a+f+k[i]+m[g],s[i/16][i&3]);
            a=d; d=c; c=b; b=next;
        }
        state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
    };
    const std::size_t whole=size/64*64, left=size-whole;
    for (std::size_t at=0;at<whole;at+=64) block(data+at);
    const std::uint32_t bits=static_cast<std::uint32_t>(size*8), last=(bits>>2)|1;
    std::array<std::byte,64> tail{};
    if (left>=56) {
        std::memcpy(tail.data(),data+whole,left); tail[left]=std::byte{0x80}; block(tail.data());
        tail={}; std::memcpy(tail.data(),&bits,4);
    } else {
        std::memcpy(tail.data(),&bits,4); std::memcpy(tail.data()+4,data+whole,left); tail[4+left]=std::byte{0x80};
    }
    std::memcpy(tail.data()+60,&last,4); block(tail.data());
    return state;
}
constexpr std::uint32_t FourCc(const char (&n)[5]) {
    return static_cast<std::uint32_t>(n[0])|static_cast<std::uint32_t>(n[1])<<8|static_cast<std::uint32_t>(n[2])<<16|static_cast<std::uint32_t>(n[3])<<24;
}
struct Chunk { std::uint32_t name; std::vector<std::byte> data; };
bool ReadContainer(const std::byte* bytes,std::size_t size,std::vector<Chunk>& chunks) {
    const auto at=[&](std::size_t o) { std::uint32_t v=0; std::memcpy(&v,bytes+o,4); return v; };
    if (size<32 || at(0)!=FourCc("DXBC") || at(24)!=size) return false;
    const std::uint32_t count=at(28);
    if (count>64 || size<32+4ull*count) return false;
    for (std::uint32_t i=0;i<count;++i) {
        const std::size_t o=at(32+4*i);
        if (o>size-8 || at(o+4)>size-8-o) return false;
        chunks.push_back({at(o),{bytes+o+8,bytes+o+8+at(o+4)}});
    }
    return true;
}
std::vector<std::byte> WriteContainer(const std::vector<Chunk>& chunks) {
    std::vector<std::byte> out(32+4*chunks.size());
    const auto put=[&](std::size_t o,std::uint32_t v) { std::memcpy(out.data()+o,&v,4); };
    for (std::size_t i=0;i<chunks.size();++i) {
        const std::size_t o=out.size(); out.resize(o+8+chunks[i].data.size());
        put(32+4*i,static_cast<std::uint32_t>(o)); put(o,chunks[i].name); put(o+4,static_cast<std::uint32_t>(chunks[i].data.size()));
        std::memcpy(out.data()+o+8,chunks[i].data.data(),chunks[i].data.size());
    }
    put(0,FourCc("DXBC")); put(20,1); put(24,static_cast<std::uint32_t>(out.size())); put(28,static_cast<std::uint32_t>(chunks.size()));
    const auto sum=Checksum(out.data()+20,out.size()-20); std::memcpy(out.data()+4,sum.data(),16);
    return out;
}

// ---- Output signature ----------------------------------------------------
struct Element { std::string name; std::uint32_t index,system,type,reg; std::uint8_t mask,unwritten; };
bool ReadSignature(const std::vector<std::byte>& data,std::vector<Element>& out) {
    if (data.size()<8) return false;
    std::uint32_t count=0; std::memcpy(&count,data.data(),4);
    if (count>32 || data.size()<8+24ull*count) return false;
    for (std::uint32_t i=0;i<count;++i) {
        std::uint32_t v[6]; std::memcpy(v,data.data()+8+24*i,24);
        if (v[0]>=data.size()) return false;
        const char* name=reinterpret_cast<const char*>(data.data())+v[0];
        out.push_back({std::string(name,strnlen(name,data.size()-v[0])),v[1],v[2],v[3],v[4],
            static_cast<std::uint8_t>(v[5]),static_cast<std::uint8_t>(v[5]>>8)});
    }
    return true;
}
std::vector<std::byte> WriteSignature(const std::vector<Element>& elements) {
    std::vector<std::byte> out(8+24*elements.size());
    const std::uint32_t head[2]{static_cast<std::uint32_t>(elements.size()),8}; std::memcpy(out.data(),head,8);
    for (std::size_t i=0;i<elements.size();++i) {
        const auto& e=elements[i];
        const std::uint32_t v[6]{static_cast<std::uint32_t>(out.size()),e.index,e.system,e.type,e.reg,
            static_cast<std::uint32_t>(e.mask)|static_cast<std::uint32_t>(e.unwritten)<<8};
        const std::size_t o=out.size(); out.resize(o+e.name.size()+1);
        std::memcpy(out.data()+o,e.name.c_str(),e.name.size()+1); std::memcpy(out.data()+8+24*i,v,24);
    }
    while (out.size()%4) out.push_back(std::byte{0xab});
    return out;
}

// ---- Shader model 5 tokens -----------------------------------------------
enum : unsigned { TypeTemp=0,TypeOutput=2,TypeIndexableTemp=3,TypeImmediate32=4,TypeImmediate64=5,TypeConstantBuffer=8 };
struct Operand {
    std::size_t token=0;      // Offset from the instruction's start.
    std::size_t index[3]{};   // Offsets of immediate indices (0: none).
    unsigned type=0, components=0; // Component bits read or written.
    bool nested=false, relative=false;
};
struct Instruction {
    std::size_t begin=0,length=0; unsigned opcode=0; int depth=0;
    unsigned destinations=0;
    std::vector<Operand> operands; // Destinations first; nested ones follow their owner.
};
bool ParseOperand(const std::uint32_t* t,std::size_t size,std::size_t& at,bool nested,std::vector<Operand>& out) {
    if (at>=size) return false;
    Operand op; op.token=at; op.nested=nested;
    const std::uint32_t token=t[at++];
    for (bool more=token>>31;more;) { if (at>=size) return false; more=t[at++]>>31; }
    op.type=(token>>12)&0xff;
    const unsigned count=token&3;
    if (count==1) op.components=1;
    else if (count==2) switch ((token>>2)&3) {
        case 0: op.components=(token>>4)&15; break;
        case 1: for (int i=0;i<4;++i) op.components|=1u<<((token>>(4+2*i))&3); break;
        case 2: op.components=1u<<((token>>4)&3); break;
        default: return false;
    } else if (count==3) return false;
    if (op.type==TypeImmediate32) at+=count==1 ? 1 : 4;
    if (op.type==TypeImmediate64) at+=count==1 ? 2 : 8;
    const std::size_t slot=out.size(); out.push_back(op);
    const unsigned dimensions=(token>>20)&3;
    for (unsigned d=0;d<dimensions;++d) {
        const unsigned form=(token>>(22+3*d))&7;
        if (form==0 || form==3) out[slot].index[d]=at++;
        else if (form!=2) return false;
        if (form==2 || form==3) { out[slot].relative=true; if (!ParseOperand(t,size,at,true,out)) return false; }
    }
    return at<=size;
}
bool IsDeclaration(unsigned o) { return (o>=88 && o<=106) || (o>=143 && o<=162); }
// Destinations of an executable instruction; -1: not handled here.
int Destinations(unsigned o) {
    switch (o) {
    case 2: case 3: case 6: case 7: case 8: case 10: case 18: case 21: case 22: case 23: case 31: case 48: case 58:
    case 62: case 63: case 76: return 0; // Flow control, nop.
    case 38: case 77: case 78: case 81: case 132: case 133: case 142: return 2;
    case 4: case 5: case 9: case 13: case 19: case 20: case 44: return -1; // Calls, geometry and pixel only.
    case 163: case 165: case 167: return 1; // Typed, raw and structured loads.
    default:
        if (o<88 || (o>=108 && o<=111) || (o>=121 && o<=141)) return 1;
        return -1;
    }
}

struct Program {
    Tokens tokens;
    std::vector<Instruction> body;
    std::size_t firstInstruction=0, tempsAt=0, buffersEnd=0;
    std::uint32_t temps=0; unsigned viewRegisters=0;
    bool ReadBody(std::string& error) {
        if (tokens.size()<2 || tokens[1]!=tokens.size()) { error="token count"; return false; }
        if (tokens[0]!=0x10050) { error="not vs_5_0"; return false; }
        int depth=0;
        for (std::size_t at=2;at<tokens.size();) {
            const std::uint32_t token=tokens[at];
            const unsigned opcode=token&0x7ff;
            std::size_t length=(token>>24)&0x7f;
            if (opcode==53) { if (at+1>=tokens.size()) { error="custom data"; return false; } length=tokens[at+1]; }
            if (!length || length>tokens.size()-at) { error="instruction length"; return false; }
            if (opcode==53 || IsDeclaration(opcode)) {
                if (firstInstruction && opcode!=53) { error="late declaration"; return false; }
                if (opcode==89) {
                    buffersEnd=at+length;
                    if (length>=4 && tokens[at+2]==kViewSlot) viewRegisters=tokens[at+3];
                    if (length>=4 && tokens[at+2]==kOtherViewsSlot) { error="slot 13 in use"; return false; }
                }
                if (opcode==104) { tempsAt=at; temps=tokens[at+1]; }
                at+=length; continue;
            }
            if (!firstInstruction) firstInstruction=at;
            Instruction ins; ins.begin=at; ins.length=length; ins.opcode=opcode;
            const int destinations=Destinations(opcode);
            if (destinations<0) { error="opcode "+std::to_string(opcode); return false; }
            if (opcode==21 || opcode==22 || opcode==23) --depth;
            ins.depth=depth;
            if (opcode==31 || opcode==48 || opcode==76) ++depth;
            std::size_t p=1;
            for (bool more=token>>31;more;) { if (p>=length) { error="extended opcode"; return false; } more=tokens[at+p++]>>31; }
            unsigned top=0;
            while (p<length) {
                const std::size_t from=ins.operands.size();
                if (!ParseOperand(tokens.data()+at,length,p,false,ins.operands)) { error="operand"; return false; }
                if (top++<static_cast<unsigned>(destinations)) ins.destinations=static_cast<unsigned>(from)+1;
                if (top<=static_cast<unsigned>(destinations) && ins.operands.size()!=from+1) { error="indexed destination"; return false; }
            }
            if (top<static_cast<unsigned>(destinations)) { error="operand count"; return false; }
            body.push_back(std::move(ins)); at+=length;
        }
        if (body.empty() || !buffersEnd || viewRegisters<4) { error="no view constants"; return false; }
        return true;
    }
    std::uint32_t Index(const Instruction& ins,const Operand& op,int d) const { return tokens[ins.begin+op.index[d]]; }
};
} // namespace

bool PixelShaderIgnoresView(const void* bytecode,std::size_t size) {
    std::vector<Chunk> chunks;
    if (!bytecode || !ReadContainer(static_cast<const std::byte*>(bytecode),size,chunks)) return false;
    for (const auto& c:chunks) {
        if (c.name!=FourCc("SHEX") && c.name!=FourCc("SHDR")) continue;
        Tokens t(c.data.size()/4); std::memcpy(t.data(),c.data.data(),t.size()*4);
        for (std::size_t at=2;at<t.size();) {
            const unsigned opcode=t[at]&0x7ff;
            std::size_t length=(t[at]>>24)&0x7f;
            if (opcode==53) length=at+1<t.size() ? t[at+1] : 0;
            else if (!IsDeclaration(opcode)) return true; // Past the declarations.
            if (!length || length>t.size()-at) return false;
            if (opcode==89 && (length<4 || t[at+2]==2)) return false;
            at+=length;
        }
    }
    return false;
}

std::vector<std::byte> PatchViewShader(const void* bytecode,std::size_t size,std::string& error,bool* othersDiffer) {
    error.clear();
    if (othersDiffer) *othersDiffer=false;
    std::vector<Chunk> chunks;
    if (!bytecode || !ReadContainer(static_cast<const std::byte*>(bytecode),size,chunks)) { error="container"; return {}; }
    Chunk *code=nullptr,*outputs=nullptr;
    for (auto& c:chunks) {
        if (c.name==FourCc("SHEX")) code=&c;
        if (c.name==FourCc("OSGN")) outputs=&c;
    }
    std::vector<Element> signature;
    if (!code || !outputs || code->data.size()%4 || !ReadSignature(outputs->data,signature)) { error="not a shader model 5 vertex shader"; return {}; }
    std::uint32_t position=~0u,nextOutput=0;
    for (const auto& e:signature) {
        if (e.system==1) position=e.reg;
        else if (e.system) { error="system output "+e.name; return {}; }
        nextOutput=(std::max)(nextOutput,e.reg+1);
    }
    if (position==~0u || nextOutput+5>32) { error="outputs"; return {}; }
    Program program; program.tokens.resize(code->data.size()/4);
    std::memcpy(program.tokens.data(),code->data.data(),code->data.size());
    if (!program.ReadBody(error)) return {};
    const auto& body=program.body;

    // Backwards: the instructions the position depends on. A write outside any
    // block ends the need for what the register held before; loops do not.
    std::vector<unsigned> needed(program.temps,0);
    std::vector<char> inSlice(body.size(),0);
    bool loops=false;
    for (const auto& ins:body) loops=loops || ins.opcode==48;
    for (bool changed=true;changed;) {
        changed=false;
        for (std::size_t n=body.size();n-->0;) {
            const auto& ins=body[n];
            bool use=ins.destinations==0; // Flow control decides what is written.
            for (unsigned i=0;i<ins.destinations;++i) {
                const auto& op=ins.operands[i];
                if (op.type==TypeOutput && program.Index(ins,op,0)==position) use=true;
                if (op.type==TypeIndexableTemp) use=true;
                if (op.type==TypeTemp && (needed[program.Index(ins,op,0)]&op.components)) use=true;
            }
            if (!use) continue;
            if (!inSlice[n]) { inSlice[n]=1; changed=loops; }
            if (!loops && ins.depth==0) for (unsigned i=0;i<ins.destinations;++i)
                if (ins.operands[i].type==TypeTemp) needed[program.Index(ins,ins.operands[i],0)]&=~ins.operands[i].components;
            for (std::size_t i=ins.destinations;i<ins.operands.size();++i) {
                const auto& op=ins.operands[i];
                if (op.type!=TypeTemp) continue;
                auto& bits=needed[program.Index(ins,op,0)];
                if ((bits|op.components)!=bits) { bits|=op.components; if (loops) changed=true; }
            }
        }
    }

    // Forwards: repeat for the other views what depends on the view matrix.
    // The repeats go before the original, which may overwrite its own inputs.
    std::vector<unsigned> differs(program.temps,0), copied(program.temps,0);
    std::vector<std::uint32_t> copyOf(program.temps,~0u);
    std::uint32_t temps=program.temps;
    const auto copyRegister=[&](std::uint32_t reg,int view) {
        if (copyOf[reg]==~0u) { copyOf[reg]=temps; temps+=3; }
        return copyOf[reg]+static_cast<std::uint32_t>(view);
    };
    const std::uint32_t firstView=nextOutput, maskA=nextOutput+3, maskB=nextOutput+4;
    Tokens out;
    // mov oMask.xyzw, cb13[12 or 13].xyzw
    for (int i=0;i<2;++i) out.insert(out.end(),{0x06000036u,0x001020f2u,i ? maskB : maskA,0x00208e46u,kOtherViewsSlot,12u+i});
    int positionWrites=0;
    for (std::size_t n=0;n<body.size();++n) {
        const auto& ins=body[n];
        const auto* source=program.tokens.data()+ins.begin;
        bool viewed=false,toPosition=false;
        for (std::size_t i=0;i<ins.operands.size();++i) {
            const auto& op=ins.operands[i];
            if (i<ins.destinations) {
                if (op.type==TypeOutput && program.Index(ins,op,0)==position) toPosition=true;
                continue;
            }
            if (op.type==TypeConstantBuffer && program.Index(ins,op,0)==kViewSlot) {
                viewed=true;
                if (!inSlice[n]) continue;
                if (op.relative || program.Index(ins,op,1)>=4) { error="position uses other view constants"; return {}; }
            }
            if (op.type==TypeTemp && (differs[program.Index(ins,op,0)]&op.components)) viewed=true;
        }
        const bool repeat=toPosition || (viewed && inSlice[n]);
        if (viewed && !inSlice[n] && othersDiffer) *othersDiffer=true;
        if (repeat) {
            if (ins.depth || !ins.destinations) { error="view-dependent control flow"; return {}; }
            // The copies must hold every component a repeat reads from them.
            for (std::size_t i=ins.destinations;i<ins.operands.size();++i) {
                const auto& op=ins.operands[i];
                if (op.type!=TypeTemp) continue;
                const std::uint32_t reg=program.Index(ins,op,0);
                if (!(differs[reg]&op.components)) continue;
                if (const unsigned missing=op.components&~differs[reg]&~copied[reg]) {
                    for (int view=0;view<3;++view)
                        out.insert(out.end(),{0x05000036u,0x00100002u|missing<<4,copyRegister(reg,view),0x00100e46u,reg});
                    copied[reg]|=missing;
                }
            }
            for (int view=0;view<3;++view) {
                const std::size_t at=out.size();
                out.insert(out.end(),source,source+ins.length);
                for (std::size_t i=0;i<ins.operands.size();++i) {
                    const auto& op=ins.operands[i];
                    const auto put=[&](int d,std::uint32_t v) { out[at+op.index[d]]=v; };
                    if (i<ins.destinations) {
                        if (op.type==TypeTemp) put(0,copyRegister(program.Index(ins,op,0),view));
                        else if (op.type==TypeOutput) {
                            if (program.Index(ins,op,0)!=position) { error="mixed outputs"; return {}; }
                            put(0,firstView+view);
                        } else if (op.type==TypeIndexableTemp) { error="indexed temporaries"; return {}; }
                    } else if (op.type==TypeTemp) {
                        const std::uint32_t reg=program.Index(ins,op,0);
                        if (differs[reg]&op.components) put(0,copyRegister(reg,view));
                    } else if (op.type==TypeConstantBuffer && program.Index(ins,op,0)==kViewSlot) {
                        const std::uint32_t row=program.Index(ins,op,1);
                        put(0,kOtherViewsSlot); put(1,4u*view+row);
                    }
                }
            }
            if (toPosition) ++positionWrites;
        } else if (viewed && !ins.destinations) { error="view-dependent control flow"; return {}; }
        // A return before the end would leave the added outputs half written.
        if ((ins.opcode==62 || ins.opcode==63) && n+1!=body.size()) { error="early return"; return {}; }
        out.insert(out.end(),source,source+ins.length);
        for (unsigned i=0;i<ins.destinations;++i) {
            const auto& op=ins.operands[i];
            if (op.type!=TypeTemp) continue;
            const std::uint32_t reg=program.Index(ins,op,0);
            if (repeat) { differs[reg]|=op.components; copied[reg]&=~op.components; }
            else if (ins.depth && (differs[reg]&op.components) && inSlice[n]) { error="view result changed in a block"; return {}; }
            else { differs[reg]&=~op.components; copied[reg]&=~op.components; }
        }
    }
    if (!positionWrites) { error="position not written"; return {}; }

    Tokens result(program.tokens.begin(),program.tokens.begin()+static_cast<std::ptrdiff_t>(program.buffersEnd));
    result.insert(result.end(),{0x04000059u,0x00208e46u,kOtherViewsSlot,kOtherViewsRegisters});
    const std::size_t outputsAt=program.tempsAt ? program.tempsAt : program.firstInstruction;
    if (outputsAt<program.buffersEnd) { error="declaration order"; return {}; }
    result.insert(result.end(),program.tokens.begin()+static_cast<std::ptrdiff_t>(program.buffersEnd),
        program.tokens.begin()+static_cast<std::ptrdiff_t>(outputsAt));
    for (std::uint32_t r=nextOutput;r<nextOutput+5;++r) result.insert(result.end(),{0x03000065u,0x001020f2u,r});
    if (temps) result.insert(result.end(),{0x02000068u,temps});
    result.insert(result.end(),program.tokens.begin()+static_cast<std::ptrdiff_t>(outputsAt+(program.tempsAt ? 2 : 0)),
        program.tokens.begin()+static_cast<std::ptrdiff_t>(program.firstInstruction));
    result.insert(result.end(),out.begin(),out.end());
    result[1]=static_cast<std::uint32_t>(result.size());
    code->data.resize(result.size()*4); std::memcpy(code->data.data(),result.data(),code->data.size());
    for (std::uint32_t i=0;i<3;++i)
        signature.push_back({"NV_POSITION_VIEW_"+std::to_string(i+1)+"_SEMANTIC",0,0,3,firstView+i,15,0});
    signature.push_back({"NV_VIEWPORT_MASK",0,0,1,maskA,15,0});
    signature.push_back({"NV_VIEWPORT_MASK_2_SEMANTIC",0,0,1,maskB,15,0});
    outputs->data=WriteSignature(signature);
    return WriteContainer(chunks);
}

// ---- NVAPI and the draws ---------------------------------------------------
namespace {
struct Semantic { std::uint32_t version; int type; char name[256]; BOOL registerGiven; std::uint32_t reg,mask,reserved; };
struct VertexShaderArguments { std::uint32_t version,count; Semantic* semantics; BOOL fastGs,specific; };
struct MultiViewSupport { std::uint32_t version,bits; };
struct MultiViewMode { std::uint32_t version,views,offsets[4]; std::uint8_t independentMasks; };
template<class T> constexpr std::uint32_t Version(std::uint32_t v) { return v<<16|static_cast<std::uint32_t>(sizeof(T)); }
// {bytecode} and {patched shader} on ID3D11VertexShader private data.
constexpr GUID kBytecode{0x6d1c2f0e,0x3a57,0x4d0b,{0x9c,0x11,0x52,0x7e,0x0a,0x44,0xb8,0x01}};
constexpr GUID kPatched{0x6d1c2f0e,0x3a57,0x4d0b,{0x9c,0x11,0x52,0x7e,0x0a,0x44,0xb8,0x02}};
thread_local bool creatingPatched=false;
constexpr GUID kOthersDiffer{0x6d1c2f0e,0x3a57,0x4d0b,{0x9c,0x11,0x52,0x7e,0x0a,0x44,0xb8,0x03}};
constexpr GUID kIgnoresView{0x6d1c2f0e,0x3a57,0x4d0b,{0x9c,0x11,0x52,0x7e,0x0a,0x44,0xb8,0x04}};
constexpr UINT kSlots[4]{1,2,4,5}; // Vertex, pixel, hull, domain.
}
struct SharedDraws::Impl {
    ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
    int(*createVertexShader)(ID3D11Device*,const void*,SIZE_T,ID3D11ClassLinkage*,const VertexShaderArguments*,ID3D11VertexShader**)=nullptr;
    int(*setMultiView)(IUnknown*,MultiViewMode*)=nullptr;
    bool nvidia=false, modeOn=false, viewsReady=false;
    std::array<View,4> views{};
    ComPtr<ID3D11Buffer> others, constants[4][4]; // [view][stage]
    ComPtr<ID3D11VertexShader> lastShader,lastPatched;
    bool lastOthersDiffer=false;
    // The engine's state while the draws are shared.
    ComPtr<ID3D11Buffer> savedOthers, saved[4];
    ComPtr<ID3D11VertexShader> engineShader;
    D3D11_VIEWPORT savedViewports[16]{}; UINT savedViewportCount=0;
    D3D11_RECT savedScissors[16]{}; UINT savedScissorCount=0;

    bool Buffer(ComPtr<ID3D11Buffer>& buffer,const void* data,UINT bytes) {
        if (!buffer) {
            const D3D11_BUFFER_DESC d{bytes,D3D11_USAGE_DYNAMIC,D3D11_BIND_CONSTANT_BUFFER,D3D11_CPU_ACCESS_WRITE,0,0};
            if (FAILED(device->CreateBuffer(&d,nullptr,&buffer))) return false;
        }
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(context->Map(buffer.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&map))) return false;
        std::memcpy(map.pData,data,bytes); context->Unmap(buffer.Get(),0);
        return true;
    }
};
SharedDraws::SharedDraws():impl_(std::make_unique<Impl>()) {}
SharedDraws::~SharedDraws()=default;
bool SharedDraws::Nvidia() const noexcept { return impl_->nvidia; }

namespace {
using QueryInterfaceFn=void*(*)(unsigned);
QueryInterfaceFn MultiViewQuery(ID3D11Device* device) {
    const HMODULE library=LoadLibraryExW(L"nvapi64.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto query=library ? reinterpret_cast<QueryInterfaceFn>(GetProcAddress(library,"nvapi_QueryInterface")) : nullptr;
    if (!device || !query) return nullptr;
    const auto initialise=reinterpret_cast<int(*)()>(query(0x0150e828));
    const auto support=reinterpret_cast<int(*)(IUnknown*,MultiViewSupport*)>(query(0xb6e0a41c));
    MultiViewSupport s{Version<MultiViewSupport>(1),0};
    return initialise && support && query(0x0beaa0b2) && query(0x8285c8da) && initialise()==0 && support(device,&s)==0 && (s.bits&1) ? query : nullptr;
}
}
bool SharedDraws::Supported(ID3D11Device* device) { return MultiViewQuery(device)!=nullptr; }
bool SharedDraws::SupportedByAnyCard() {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IDXGIAdapter1> card;
    for (UINT i=0;factory->EnumAdapters1(i,card.ReleaseAndGetAddressOf())==S_OK;++i) {
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(card->GetDesc1(&d)) || d.VendorId!=0x10de) continue;
        ComPtr<ID3D11Device> device;
        if (SUCCEEDED(D3D11CreateDevice(card.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,nullptr)) &&
            Supported(device.Get())) return true;
    }
    return false;
}
bool SharedDraws::Initialise(ID3D11Device* device,ID3D11DeviceContext* context,bool useNvidia) {
    auto& p=*impl_;
    if (!device || !context) return false;
    if (p.device.Get()==device && p.context.Get()==context) return true;
    if (mask_) return false;
    impl_=std::make_unique<Impl>();
    auto& n=*impl_; n.device=device; n.context=context;
    if (!useNvidia) return true;
    const auto query=MultiViewQuery(device);
    if (!query) return true;
    n.createVertexShader=reinterpret_cast<decltype(n.createVertexShader)>(query(0x0beaa0b2));
    n.setMultiView=reinterpret_cast<decltype(n.setMultiView)>(query(0x8285c8da));
    n.nvidia=true;
    return true;
}
void SharedDraws::Remember(ID3D11VertexShader* shader,const void* bytecode,std::size_t size) noexcept {
    if (shader && bytecode && size && size<1u<<20 && !creatingPatched) shader->SetPrivateData(kBytecode,static_cast<UINT>(size),bytecode);
}
void SharedDraws::Remember(ID3D11PixelShader* shader,const void* bytecode,std::size_t size) noexcept {
    if (!shader) return;
    try { if (PixelShaderIgnoresView(bytecode,size)) shader->SetPrivateData(kIgnoresView,1,""); } catch (...) {}
}
bool SharedDraws::SetViews(const std::array<View,4>& views) {
    auto& p=*impl_;
    p.viewsReady=false;
    if (!p.context || mask_) return false;
    // Register 5: the origin of the object transforms (PreViewTranslation).
    for (int i=1;i<4;++i) if (std::memcmp(views[i].vertex.data()+80,views[0].vertex.data()+80,12)) { rejection_="view origins differ"; return false; }
    p.views=views;
    for (int i=0;i<4;++i)
        if (!p.Buffer(p.constants[i][0],views[i].vertex.data(),160) || !p.Buffer(p.constants[i][1],views[i].pixel.data(),320) ||
            !p.Buffer(p.constants[i][2],views[i].hull.data(),80) || !p.Buffer(p.constants[i][3],views[i].domain.data(),80)) {
            rejection_="view constants"; return false;
        }
    return p.viewsReady=true;
}
void SharedDraws::SetMode(bool on) {
    auto& p=*impl_;
    if (!p.nvidia || p.modeOn==on) return;
    MultiViewMode mode{Version<MultiViewMode>(1),on ? 4u : 1u,{},static_cast<std::uint8_t>(on ? 1 : 0)};
    if (p.setMultiView(p.context.Get(),&mode)!=0 && on) { p.nvidia=false; return; }
    p.modeOn=on;
}
bool SharedDraws::Begin(unsigned mask) {
    auto& p=*impl_;
    if (!p.viewsReady || mask_ || !(mask&1) || mask>15) return false;
    // Other views' matrices, then each view's viewport as a bit: view 1 (and
    // 3) in the upper half. A view outside the mask goes nowhere.
    alignas(16) std::uint32_t data[kOtherViewsRegisters][4]{};
    for (int i=1;i<4;++i) std::memcpy(data[4*(i-1)],p.views[(mask>>i)&1 ? i : 0].vertex.data(),64);
    const auto bit=[&](unsigned view) { return (mask>>view)&1 ? 1u<<view : 0u; };
    for (int c=0;c<4;++c) { data[12][c]=bit(0)|bit(1)<<16; data[13][c]=bit(2)|bit(3)<<16; }
    if (!p.Buffer(p.others,data,sizeof(data))) return false;
    mask_=mask;
    p.savedViewportCount=p.savedScissorCount=16;
    p.context->RSGetViewports(&p.savedViewportCount,p.savedViewports);
    p.context->RSGetScissorRects(&p.savedScissorCount,p.savedScissors);
    ID3D11Buffer* held=nullptr; p.context->VSGetConstantBuffers(kOtherViewsSlot,1,&held); p.savedOthers.Attach(held);
    p.context->VSSetConstantBuffers(kOtherViewsSlot,1,p.others.GetAddressOf());
    return true;
}
void SharedDraws::End() {
    if (!mask_) return;
    auto& p=*impl_;
    SetMode(false);
    p.context->VSSetConstantBuffers(kOtherViewsSlot,1,p.savedOthers.GetAddressOf());
    p.context->RSSetViewports(p.savedViewportCount,p.savedViewportCount ? p.savedViewports : nullptr);
    p.context->RSSetScissorRects(p.savedScissorCount,p.savedScissorCount ? p.savedScissors : nullptr);
    p.savedOthers.Reset(); mask_=0;
}
bool SharedDraws::PrepareMerged() {
    auto& p=*impl_;
    if (!p.nvidia) return false;
    // Not with a pixel shader that reads view 0's constants or inputs, nor
    // tessellation, which computes the position in another stage.
    ComPtr<ID3D11PixelShader> pixel; ComPtr<ID3D11HullShader> hull; ComPtr<ID3D11GeometryShader> geometry;
    p.context->PSGetShader(&pixel,nullptr,nullptr);
    if (pixel) {
        char flag=0; UINT bytes=1;
        if (FAILED(pixel->GetPrivateData(kIgnoresView,&bytes,&flag)) || bytes!=1) return false;
    }
    p.context->HSGetShader(&hull,nullptr,nullptr); if (hull) return false;
    p.context->GSGetShader(&geometry,nullptr,nullptr); if (geometry) return false;
    p.engineShader.Reset(); p.context->VSGetShader(&p.engineShader,nullptr,nullptr);
    if (!p.engineShader) return false;
    if (p.engineShader!=p.lastShader) {
        p.lastShader=p.engineShader; p.lastPatched.Reset(); p.lastOthersDiffer=false;
        UINT bytes=sizeof(void*); ID3D11VertexShader* found=nullptr;
        if (SUCCEEDED(p.engineShader->GetPrivateData(kPatched,&bytes,&found)) && bytes) {
            if (bytes==sizeof(void*)) p.lastPatched.Attach(found); // One byte: rejected before.
        }
        else {
            UINT size=0; std::vector<std::byte> code;
            if (SUCCEEDED(p.engineShader->GetPrivateData(kBytecode,&size,nullptr)) && size) {
                code.resize(size);
                if (FAILED(p.engineShader->GetPrivateData(kBytecode,&size,code.data()))) code.clear();
            }
            if (code.empty()) ++counters_.unknown;
            else {
                std::string error;
                bool differ=false;
                const auto patched=PatchViewShader(code.data(),code.size(),error,&differ);
                if (!patched.empty()) {
                    static constexpr struct { int type; const char* name; } kNames[3]{
                        {5,"NV_POSITION"},{2,"NV_VIEWPORT_MASK"},{4,"NV_VIEWPORT_MASK_2_SEMANTIC"}};
                    Semantic semantics[3]{};
                    for (int i=0;i<3;++i) { semantics[i].version=Version<Semantic>(1); semantics[i].type=kNames[i].type; strcpy_s(semantics[i].name,kNames[i].name); }
                    const VertexShaderArguments arguments{Version<VertexShaderArguments>(3),3,semantics,FALSE,FALSE};
                    creatingPatched=true;
                    const int result=p.createVertexShader(p.device.Get(),patched.data(),patched.size(),nullptr,&arguments,&p.lastPatched);
                    creatingPatched=false;
                    if (result!=0) { p.lastPatched.Reset(); error="driver refused, status "+std::to_string(result); }
                }
                if (p.lastPatched && differ) p.lastPatched->SetPrivateData(kOthersDiffer,1,"");
                if (p.lastPatched) ++counters_.patched; else { ++counters_.rejected; rejection_=error; }
                // Settled for this shader: a rejection drops the bytecode's use.
                if (p.lastPatched) p.engineShader->SetPrivateDataInterface(kPatched,p.lastPatched.Get());
                else p.engineShader->SetPrivateData(kPatched,1,"");
                p.engineShader->SetPrivateData(kBytecode,0,nullptr);
            }
        }
        if (p.lastPatched) { char flag=0; UINT one=1; p.lastOthersDiffer=SUCCEEDED(p.lastPatched->GetPrivateData(kOthersDiffer,&one,&flag)) && one==1; }
    }
    if (!p.lastPatched || (pixel && p.lastOthersDiffer)) return false;
    SetMode(true);
    if (!p.modeOn) return false;
    D3D11_VIEWPORT viewports[4]; D3D11_RECT scissors[4];
    for (int i=0;i<4;++i) { viewports[i]=p.views[i].viewport; scissors[i]={0,0,D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION,D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION}; }
    p.context->RSSetViewports(4,viewports);
    p.context->RSSetScissorRects(4,scissors); // The engine's scissor calls set one.
    p.context->VSSetShader(p.lastPatched.Get(),nullptr,0);
    ++counters_.merged;
    return true;
}
void SharedDraws::FinishMerged() { impl_->context->VSSetShader(impl_->engineShader.Get(),nullptr,0); }
void SharedDraws::SaveRepeated() {
    auto& p=*impl_;
    SetMode(false);
    ID3D11Buffer* held[4]{};
    p.context->VSGetConstantBuffers(kSlots[0],1,&held[0]); p.context->PSGetConstantBuffers(kSlots[1],1,&held[1]);
    p.context->HSGetConstantBuffers(kSlots[2],1,&held[2]); p.context->DSGetConstantBuffers(kSlots[3],1,&held[3]);
    for (int i=0;i<4;++i) p.saved[i].Attach(held[i]);
    ++counters_.repeated;
}
void SharedDraws::PrepareRepeated(unsigned view) {
    auto& p=*impl_; auto& c=p.constants[view];
    p.context->RSSetViewports(1,&p.views[view].viewport);
    p.context->VSSetConstantBuffers(kSlots[0],1,c[0].GetAddressOf()); p.context->PSSetConstantBuffers(kSlots[1],1,c[1].GetAddressOf());
    p.context->HSSetConstantBuffers(kSlots[2],1,c[2].GetAddressOf()); p.context->DSSetConstantBuffers(kSlots[3],1,c[3].GetAddressOf());
}
void SharedDraws::FinishRepeated() {
    auto& p=*impl_;
    p.context->VSSetConstantBuffers(kSlots[0],1,p.saved[0].GetAddressOf()); p.context->PSSetConstantBuffers(kSlots[1],1,p.saved[1].GetAddressOf());
    p.context->HSSetConstantBuffers(kSlots[2],1,p.saved[2].GetAddressOf()); p.context->DSSetConstantBuffers(kSlots[3],1,p.saved[3].GetAddressOf());
    for (auto& b:p.saved) b.Reset();
}
} // namespace kf2vr::adapter
