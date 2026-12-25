"""Exercise the renderer's copy matching and backing handoff without a GPU."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
LIB = ROOT / 'third_party/aurora/lib'


class EfbCopyReuse(unittest.TestCase):
    def test_barriers_rewrites_and_eviction(self):
        match = function((LIB/'gfx/common.cpp').read_text(), 'previous_efb_copy')
        handoff = function((LIB/'dolphin/gx/GXFrameBuffer.cpp').read_text(), 'prepare_rgb565_copy')
        source = r'''
#include <cassert>
#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#define ASSERT(condition, ...) assert(condition)
namespace gfx {
constexpr int GX_TF_RGB565=4;
struct ClipRect { int x; bool operator==(const ClipRect&) const = default; };
struct TextureRef {
    struct { unsigned width=8, height=4; } size;
    int format=7, mipCount=1, pixels=0;
};
struct View { int id=1; int Get() const {return id;} explicit operator bool() const {return id!=0;} };
namespace webgpu { struct { View view; } g_frameBuffer; }
struct Pass {
    bool hasDraws=false, clearColor=false, clearDepth=false, depthUniformClear=false;
    bool consumer=false, captureDepthSnapshot=false;
    bool has_consumer() const {return consumer;}
    View copySourceView, colorView;
    std::shared_ptr<TextureRef> resolveTarget;
    int resolveFormat=GX_TF_RGB565;
    float resolveSoften=0;
    ClipRect resolveRect{0};
};
Pass p[2];
auto& current_render_passes() {return p;}
bool g_inOffscreen=false;
uint32_t g_currentRenderPass=1;
''' + match + r'''
}
struct GXState {
    struct CopyTextureRef { std::shared_ptr<gfx::TextureRef> handle; unsigned revision=0; };
    struct CopyTextureKey { int dest; bool operator<(CopyTextureKey rhs) const {return dest<rhs.dest;} };
    std::map<CopyTextureKey,CopyTextureRef> copyTextureCache;
    std::map<int,CopyTextureRef> copyTextures;
};
''' + handoff + r'''
int main() {
    using namespace gfx;
    TextureRef dst;
    p[0].resolveTarget=std::make_shared<TextureRef>();
    auto canReuse=[&]{return previous_efb_copy({0},dst)!=nullptr;};
    assert(canReuse() && !previous_efb_copy({1},dst));
    for (auto* barrier : {&p[1].hasDraws,&p[1].clearColor,&p[1].clearDepth,&p[1].consumer,
                          &p[1].captureDepthSnapshot,&g_inOffscreen}) {
        *barrier=true; assert(!canReuse()); *barrier=false;
    }
    for (int* field : {&p[1].colorView.id,&p[1].copySourceView.id,&p[0].resolveFormat,
                       &dst.format,&dst.mipCount,&p[0].resolveTarget->mipCount}) {
        ++*field; assert(!canReuse()); --*field;
    }
    p[0].resolveSoften=1; assert(!canReuse()); p[0].resolveSoften=0;
    ++dst.size.width; assert(!canReuse()); --dst.size.width;
    g_currentRenderPass=0; assert(!canReuse()); g_currentRenderPass=1;

    GXState s;
    std::map<int,int> expected;
    int color=0, shared=0;
    p[0].resolveTarget.reset();
    auto write=[&](int dest,bool changed,bool allow=true) {
        if (changed) ++color;
        p[1].hasDraws=changed;
        auto& slot=s.copyTextureCache[{dest}];
        if (!slot.handle) slot.handle=std::make_shared<TextureRef>();
        auto value=prepare_rgb565_copy(s,{dest},slot,{0},allow);
        if (value.handle) {
            assert(allow && !changed);
            ++shared;
        } else {
            slot.handle->pixels=color;
            ++slot.revision;
            value=slot;
            p[0].resolveTarget=value.handle;
        }
        s.copyTextures[dest]=value;
        expected[dest]=color;
        for (const auto& [k,v] : expected) {
            const auto& active=s.copyTextures.at(k);
            assert(active.handle->pixels==v);
            for (const auto& [_,owner] : s.copyTextureCache)
                if (active.handle==owner.handle) assert(active.revision==owner.revision);
        }
    };
    write(1,true); write(2,false); write(3,false);
    assert(shared==2);
    write(1,true); write(3,true); write(2,false,false);
    assert(shared==2);
    unsigned seed=93;
    for (int i=0;i<20000;++i) {
        seed=1664525*seed+1013904223;
        int dest=(seed>>16)%8;
        if ((seed>>28)==0) {
            s.copyTextureCache.erase({dest});
            s.copyTextures.erase(dest);
            expected.erase(dest);
        } else write(dest,(seed&16)!=0,(seed&1024)!=0);
    }
    assert(shared>3000);
}
'''
        with tempfile.TemporaryDirectory(prefix='copy-reuse-', dir=ROOT/'build') as temp:
            cpp = Path(temp)/'copy.cpp'
            exe = Path(temp)/'copy.exe'
            cpp.write_text(source)
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', str(cpp), '-o', str(exe)],
                                    capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([str(exe)], check=True, timeout=30)
