#include <algorithm>
#include <array>
#include <bitset>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <dolphin/gx/GXEnum.h>
#include "selftest_assert.h"
static_assert(sizeof(u32)==4 && sizeof(u16)==2);
template<class T> using Vec4=std::array<T,4>;
namespace GX { using LightMask=std::bitset<8>; }
constexpr u32 MaxColorChannels=4, MaxTexCoord=8, MaxTluts=1024, MaxTevRegs=4;
#include "register_types.inc"
namespace gfx {
struct ClipRect {
    int32_t x, y, width, height;
    bool operator==(const ClipRect&) const = default;
};
}
struct State {
    gfx::ClipRect logicalScissor{};
    std::array<u32,256> bpRegCache=[] { std::array<u32,256> a{}; a[0xFE]=0xFFFFFF; return a; }();
#include "xfRegCache.inc"
#include "xfRegCacheValid.inc"
    std::array<ColorChannelConfig,4> colorChannelConfig{};
    std::array<ColorChannelState,4> colorChannelState{};
    std::array<TcgConfig,8> tcgs{};
    std::array<Vec4<float>,4> kcolors{}, colorRegs{};
    u32 numChans=0, numTexGens=0, numTevStages=0, numIndStages=0, currentPnMtx=0;
    GXCullMode cullMode=GX_CULL_NONE;
    bool stateDirty=false;
    struct Tlut { u32 loadTlut0=0; u16 numEntries=0; };
    std::array<Tlut,MaxTluts> loadedTluts{};
    u32 texCopyDest=0, copies=0;
};
struct Logger {
    template<class... T> void warn(const char*, T...) {}
    template<class... T> void debug(const char*, T...) {}
};
static u32 bp_get(u32 value,u32 count,u32 shift) { return (value>>shift)&((1u<<count)-1); }
static Vec4<float> unpack_color(u32 value) {
    return {float((value>>24)&255)/255, float((value>>16)&255)/255,
            float((value>>8)&255)/255, float(value&255)/255};
}
namespace reference {
State g_gxState; Logger Log;
void set_logical_scissor(gfx::ClipRect r) { g_gxState.logicalScissor=r; }
void copy_tex(u32,bool) { ++g_gxState.copies; }
void check_read_not_skipped(const char*) {} // the hidden-frame decode skip is outside this test
bool g_pipelineConfigDirty=false;
void mark_pipeline_state_dirty() { g_pipelineConfigDirty=true; g_gxState.stateDirty=true; }
#include "register_reference.inc"
}
namespace candidate {
State g_gxState; Logger Log;
void set_logical_scissor(gfx::ClipRect r) { g_gxState.logicalScissor=r; }
void copy_tex(u32,bool) { ++g_gxState.copies; }
void check_read_not_skipped(const char*) {} // the hidden-frame decode skip is outside this test
bool g_pipelineConfigDirty=false;
void mark_pipeline_state_dirty() { g_pipelineConfigDirty=true; g_gxState.stateDirty=true; }
#include "register_subject.inc"
}
void equal() {
    const auto& a=reference::g_gxState; const auto& b=candidate::g_gxState;
    assert(a.numChans==b.numChans && a.numTexGens==b.numTexGens);
    assert(a.numTevStages==b.numTevStages && a.numIndStages==b.numIndStages && a.cullMode==b.cullMode);
    assert(a.currentPnMtx==b.currentPnMtx);
    assert(a.copies==b.copies);
    assert(a.kcolors==b.kcolors && a.colorRegs==b.colorRegs);
    assert(a.logicalScissor==b.logicalScissor);
    assert(a.bpRegCache==b.bpRegCache); // Never invalidate raw words used by masked writes.
    assert(a.colorChannelConfig==b.colorChannelConfig && a.tcgs==b.tcgs);
    for(unsigned i=0;i<4;++i) {
        assert(a.colorChannelState[i].matColor==b.colorChannelState[i].matColor);
        assert(a.colorChannelState[i].ambColor==b.colorChannelState[i].ambColor);
        assert(a.colorChannelState[i].lightMask==b.colorChannelState[i].lightMask);
    }
    for(unsigned i=0;i<MaxTluts;++i) {
        assert(a.loadedTluts[i].loadTlut0==b.loadedTluts[i].loadTlut0);
        assert(a.loadedTluts[i].numEntries==b.loadedTluts[i].numEntries);
    }
}
void reset() { reference::g_gxState={}; candidate::g_gxState={}; }
void bp(u32 value) {
    reference::handle_bp(value,false); candidate::handle_bp(value,false); equal();
}
void xf(u32 reg,u32 value) {
    reference::set_scalar_xf(reg,value); candidate::set_scalar_xf(reg,value); equal();
}
void cp(u32 value) {
    reference::handle_matrix_cp(value); candidate::handle_matrix_cp(value); equal();
}
void regression(std::string_view name) {
    reset();
    if(name=="zero_xf") { xf(0x18,0); xf(0x19,0); assert(candidate::g_gxState.tcgs[0].mtx==static_cast<GXTexMtx>(0)); }
    if(name=="zero_bp") { bp(0); assert(candidate::g_gxState.numTevStages==1); }
    if(name=="matrix") { xf(0x18,3); cp(6); xf(0x18,3); }
    if(name=="channels") { xf(0x09,1); bp(0x20); xf(0x09,1); }
    if(name=="genmode") { bp(0x11); xf(0x09,2); xf(0x3f,3); bp(0x11); }
    if(name=="tlut") { bp(0x64000100); bp(0x65000c02); bp(0x64000200); bp(0x65000c02); }
    if(name=="scissor") {
        // 2560 and 512 have the same low 11 bits. After a wide
        // override even a partial write of the same BP data must apply.
        bp(0x20000000 | (342u<<12) | 342u);
        const u32 end=0x21000000 | (853u<<12) | 821u;
        bp(end);
        reference::set_logical_scissor({0,0,2560,480});
        candidate::set_logical_scissor({0,0,2560,480});
        bp(0xfe0007ff);
        bp(end);
        assert(candidate::g_gxState.logicalScissor.width==512);
        assert(candidate::repeated_bp_register(0x21,end));
    }
}
int main(int argc,char** argv) {
    if(argc==2) { regression(argv[1]); return 0; }
    for(auto name:{"zero_xf","zero_bp","matrix","channels","genmode","tlut","scissor"}) regression(name);
    // Both color banks change the next draw's uniforms without altering
    // the pipeline. Preserve a pending change to unrelated shader state.
    reset();
    for (bool dirty : {false,true}) {
        for (u32 reg = 0; reg < 8; ++reg) {
            const u32 v = 0x1001u * (1 + reg + 8 * dirty);
            for (u32 bank : {0u,0x800000u}) {
                candidate::g_pipelineConfigDirty = dirty;
                candidate::g_gxState.stateDirty = false;
                bp(((0xe0u + reg) << 24) | bank | v);
                const auto& colors = bank ? candidate::g_gxState.kcolors : candidate::g_gxState.colorRegs;
                assert(colors[reg / 2][reg & 1u] == float(v & 255u) / 255.f);
                assert(candidate::g_gxState.stateDirty && candidate::g_pipelineConfigDirty == dirty);
            }
        }
    }
    // Validity follows state copies/resets; repeated pure XF writes stay cheap
    // and never clear pre-existing dirtiness from another command.
    reset();
    for(u32 reg=0;reg<=0x19;++reg) {
        xf(reg,0);
        candidate::g_gxState.stateDirty=false;
        xf(reg,0); assert(!candidate::g_gxState.stateDirty);
        candidate::g_gxState.stateDirty=true;
        xf(reg,0); assert(candidate::g_gxState.stateDirty);
    }
    // All coordinates, including the last post-matrix register, are valid
    // after a first zero write. Matrix A/B do not overwrite texgen fields.
    for (unsigned i=0;i<8;++i) {
        xf(0x40+i,0);
        xf(0x50+i,0);
        xf(0x18,0x123456);
        xf(0x19,0x654321);
        candidate::g_gxState.stateDirty=false;
        xf(0x40+i,0);
        xf(0x50+i,0);
        assert(!candidate::g_gxState.stateDirty);
    }
    xf(0x18,0);
    xf(0x19,0);
    const auto savedA=reference::g_gxState, savedB=candidate::g_gxState;
    cp(27); xf(0x09,2); xf(0x40,0x182); xf(0x57,0x116);
    reference::g_gxState=savedA; candidate::g_gxState=savedB;
    candidate::g_gxState.stateDirty=false;
    xf(0x18,0); xf(0x40,0); xf(0x57,0); assert(!candidate::g_gxState.stateDirty);
    u32 rng=0x716224a9;
    auto next=[&] { rng^=rng<<13; rng^=rng>>17; rng^=rng<<5; return rng; };
    u32 gen=0x11;
    for(unsigned i=0;i<100000;++i) {
        if(i%9973==0) reset();
        switch(next()%16) {
        case 0: bp(gen); break;
        case 1: gen=(next()%9)|((next()%3)<<4)|((next()%16)<<10)|((next()%4)<<14); bp(gen); break;
        case 2: xf(0x09,next()%3); break;
        case 3: xf(0x3f,next()%9); break;
        case 4: cp(next()%30); break;
        case 5: xf(0x18,(next()%61)<<6 | next()%30); break;
        case 6: xf(0x19,next()%61); break;
        case 7: xf(0x0a+next()%4,next()); break;
        case 8: xf(0x0e + next()%4,next()); break;
        case 9: bp(0xfe000070); bp(gen); break; // BP merge must use last raw word, not last XF values.
        case 10: bp(0x64000000 | next()%0x10000); bp(0x65000c02); break;
        case 11: bp(0x52000000); bp(0x52000000); break;
        case 12: xf(0x40+next()%8, (next()%13)<<7 | (next()%4)<<4 | (next()&0x3f002)); break;
        case 13: xf(0x50+next()%8,next()&0x13f); break;
        case 14: { const u32 i=next()%8; xf(0x40+i,0); xf(0x50+i,0); break; }
        case 15: xf(0x3f,3); bp(gen); xf(0x3f,3); break;
        }
    }
    puts("PASS: first-zero writes, CP/XF matrix, BP/XF counts, masked BP, palette reload, copy triggers, reset/copy, 100000 mixed commands");
}
