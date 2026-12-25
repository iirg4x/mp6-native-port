"""AO admission tests use production epoch, counter, and camera-hook bodies."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT))
from tools import apply_patches, build
from tests.test_frame_resource_lifetimes import declaration, function


class AoDepthScheduleTests(unittest.TestCase):
    def native(self,source):
        with tempfile.TemporaryDirectory(prefix='ao-depth-test-',dir=ROOT/'build') as folder:
            path=Path(folder)/'test.cpp';exe=Path(folder)/'test.exe'
            path.write_text(source)
            result=subprocess.run([build.ZIG,'c++','-std=c++20','-O2','-I',str(ROOT/'include'),
                                   str(path),'-o',str(exe)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            result=subprocess.run([str(exe)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)

    def test_cached_layouts_match_full_and_partial_updates_on_each_device(self):
        source = (ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        entries = source[source.index('enum AoCachedEntry'):source.index('// The prepared-depth shader')]
        key = source[source.index('struct AoPipelineKey {'):source.index('gfx::PipelineTypeId g_pipelineType')]
        options = source[source.index('struct PipelineOptions {'):source.index('wgpu::RenderPipeline make_pipeline(')]
        self.native(r'''
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <type_traits>
namespace wgpu {
    enum class TextureFormat { Undefined, RG16Float, RGBA16Float };
    struct Device {};
    using RenderPipeline = int;
}
namespace gfx {
    bool compatibility;
    bool ao_compatibility_mode() { return compatibility; }
    uint32_t color_format() { return 12; }
    uint32_t depth_format() { return 17; }
    unsigned sample_count() { return 4; }
}
bool reduced;
bool mp6_ao_reduced_depth() { return reduced; }
bool tileLayout;
bool tile_layout_enabled() { return reduced && tileLayout; }
bool ao_debug_view() { return false; }
''' + entries + key + function(source, 'grouped_filter') + function(source, 'replay_cached_pipeline') + r'''
static AoPipelineKey recorded;
static bool hit;
static int created, layouts;
static int g_seedDepthLayouts[2], g_pipelineType = 1;
static int g_upstreamCompositeLayout = 2, g_upstreamCompositeShader = 3;
namespace gfx {
    constexpr int InvalidPipelineType = -1;
    int custom_pipeline(int, const void *key, size_t size) {
        assert(size == sizeof recorded);
        std::memcpy(&recorded, key, size);
        return hit ? 31 : 0;
    }
}
int make_layout(const wgpu::Device &, int, bool, bool) { return ++layouts; }
int build_pipeline(const wgpu::Device &, const AoPipelineKey &, int l, int s) {
    assert(l == 2 && s == 3);
    return 41;
}
int create_cached_pipeline(const void *key, size_t size) {
    ++created;
    assert(size == sizeof recorded && !std::memcmp(key, &recorded, size));
    return 37;
}
''' + options + function(source, 'make_pipeline') + r'''
int main() {
    for (unsigned flags = 0; flags < 256; ++flags) {
        for (unsigned device = 0; device < 8; ++device) {
            tileLayout = device & 4;
            reduced = device & 1;
            gfx::compatibility = device & 2;
            for (unsigned i = 0; i < AoEntryCount; ++i) {
                AoPipelineKey k{i, 20, 21, 1, 0, flags};
                assert(replay_cached_pipeline(&k, sizeof k));
                bool prepared = flags & AoKeyPreparedDepth;
                bool tiles = prepared && reduced && tileLayout && i <= AoEntryBlurY;
                assert(bool(k.flags & AoKeyTiles) == tiles);
                const bool grouped = prepared && reduced && tileLayout && !(flags & AoKeySplitView);
                assert(bool(k.flags & AoKeyGrouped) == grouped);
                assert(bool(k.flags & AoKeySplitView) == bool(prepared && reduced && (flags & AoKeySplitView)));
                assert(bool(k.flags & AoKeyReducedDepth) == (prepared && reduced));
                assert(bool(k.flags & AoKeyCompatibility) == gfx::compatibility);
                assert(!(k.flags & AoKeyDebugView));
                auto once = k;
                assert(replay_cached_pipeline(&k, sizeof k) && !std::memcmp(&once, &k, sizeof k));
            }
        }
    }
    // The cache owns shader creation. A hit may still need a seed layout
    // for render-worker bindings. A miss must build from exactly the same key.
    wgpu::Device dev;
    auto color = wgpu::TextureFormat::RGBA16Float, depth = wgpu::TextureFormat::Undefined;
    reduced = true;
    gfx::compatibility = true;
    hit = true;
    assert(make_pipeline(dev, AoEntryBlurX, color, depth, 1,
                         {.preparedDepth = true, .tiled = true}) == 31);
    assert(recorded.flags == (AoKeyPreparedDepth | AoKeyReducedDepth | AoKeyCompatibility | AoKeyTiles | AoKeyGrouped));
    assert(recorded.entry == AoEntryBlurX && !created && !layouts);
    assert(make_pipeline(dev, AoEntryBlurX, color, depth, 1,
                         {.preparedDepth = true, .tiled = true, .splitView = true}) == 31);
    assert((recorded.flags & AoKeySplitView) && (recorded.flags & AoKeyTiles));
    assert(!(recorded.flags & AoKeyGrouped));
    for (int i = 0; i < 2; ++i)
        assert(make_pipeline(dev, AoEntryFoliageSeed, color, depth, 1, {.seedDepthSamples = 4}) == 31);
    assert(layouts == 1 && g_seedDepthLayouts[1] && !created);
    hit = false;
    assert(make_pipeline(dev, AoEntryComposite, color, depth, 4, {.preparedDepth = true}) == 37);
    assert((recorded.flags & AoKeyComposite) && created == 1);
    assert((recorded.flags & AoKeyGrouped) && !(recorded.flags & AoKeyTiles));
    assert(make_pipeline(dev, AoEntryComposite, color, depth, 4, {.upstreamComposite = true}) == 41);
    assert(created == 1);
}
''')

    def test_every_android_view_gets_ao_and_web_keeps_its_camera_limit(self):
        source=(ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        self.assertIn('g_applyOrdinal = 0;',function(source,'mp6_ao_begin_frame_decode'))
        apply=function(source,'mp6_ao_apply')
        self.assertLess(apply.index('ao_camera_budget_full()'),apply.index('gfx::push_frame_effect_task('))
        self.assertLess(apply.index('gfx::push_frame_effect_task('),apply.index('++g_applyOrdinal;'))
        hooks = '\n'.join(function(source,name) for name in (
            'ao_camera_budget_full','mp6_ao_foliage_begin',
            'mp6_ao_capture_inherited','mp6_ao_capture_decals'))
        self.native(r'''
#include <array>
#include <cassert>
int g_applyOrdinal, seeds, copies, notes, recorded, g_inheritedCaptures;
bool noting;
bool mp6_ft_noting() { return noting; }
int record_cover_begin(int) { ++recorded; return 1; }
bool begin_scene_depth_pass(int) { ++seeds; return true; }
constexpr int MP6_AO_AB_NO_FOLIAGE=1, MP6_AO_AB_NO_DECALS=2;
int mp6_enh_ao_ab_variant() { return 0; }
int mp6_enh_ambient_occlusion() { return 2; }
int mp6_rt_active() { return 0; }
void mp6_fi_note_ao_foliage(int,int) { ++notes; }
void mp6_fi_note_ao_inherited(int) { ++notes; }
void mp6_fi_note_ao_decals(int,int) { ++notes; }
struct Depth { int before, after; unsigned width, height; };
std::array<Depth,16> g_inherited, g_decals;
namespace gfx {
struct ResolvedTargets { int depth; unsigned width, height; };
struct Options { bool color, depth; };
bool resolve_frame_effect(Options opt, ResolvedTargets &targets) {
    assert(!opt.color && opt.depth);
    targets={++copies,1280,800};
    return true;
}
}
namespace desktop {
''' + function(source,'ao_camera_budget_full') + r'''
}
#define __ANDROID__ 1
namespace android {
// The test links two versions of the same hooks in one executable.
''' + hooks.replace('extern "C" ', '') + r'''
}
#undef __ANDROID__
#define __EMSCRIPTEN__ 1
''' + hooks + r'''
void prepare(int camera, int expected) {
    assert(mp6_ao_foliage_begin(camera)==expected);
    mp6_ao_capture_inherited(camera);
    mp6_ao_capture_decals(camera,0);
    mp6_ao_capture_decals(camera,1);
}
int main() {
    // Camera index doesn't tell us how many views actually queued AO.
    prepare(8,1);
    g_applyOrdinal=1;
    prepare(5,1);
    assert(seeds==2 && copies==6 && notes==8 && g_inheritedCaptures==2);
    g_applyOrdinal=2;
    assert(!desktop::ao_camera_budget_full());
    prepare(0,0);
    prepare(1,0);
    assert(seeds==2 && copies==6 && notes==8 && g_inheritedCaptures==2);
    // The next tick can be recording concurrently with the full frame.
    noting=true;
    prepare(0,1);
    assert(seeds==2 && copies==6 && notes==11 && recorded==1);
    noting=false;
    g_applyOrdinal=0;
    prepare(0,1);
    assert(seeds==3 && copies==9 && notes==15 && g_inheritedCaptures==3);
    // A small split still needs exact depth and foreground for every player.
    for (int camera = 0; camera < 4; ++camera) {
        g_applyOrdinal = camera;
        assert(!android::ao_camera_budget_full());
        assert(android::mp6_ao_foliage_begin(camera));
        android::mp6_ao_capture_inherited(camera);
        android::mp6_ao_capture_decals(camera,0);
        android::mp6_ao_capture_decals(camera,1);
    }
    assert(seeds==7 && copies==21 && notes==31 && g_inheritedCaptures==7);
}
''')

    def test_only_disjoint_pixel_rectangles_can_share_a_ray_batch(self):
        source=(ROOT/'src/gx/mp6_raytracing.cpp').read_text()
        self.native(r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
using PixelRect = std::array<uint32_t, 4>;
struct Mp6AoView {
    float viewport[4];
    float scissor[4] = {0, 0, 1, 1};
};
''' + function(source,'scene_rect') + '\n' + function(source,'regions_overlap') + r'''
int main() {
    const Mp6AoView left{{0,0,.5f,1}}, right{{.5f,0,.5f,1}};
    const auto split = [&](uint32_t width) {
        return regions_overlap(scene_rect(left,width,504),scene_rect(right,width,504));
    };
    assert(!split(890));
    assert(split(891));
    const Mp6AoView top{{0,0,1,1},{0,0,1,.5f}}, bottom{{0,.5f,1,.5f}};
    assert(!regions_overlap(scene_rect(top,890,504),scene_rect(bottom,890,504)));
    assert(regions_overlap(scene_rect(top,890,505),scene_rect(bottom,890,505)));
    assert(!regions_overlap({},scene_rect(left,890,504)));
}
''')

    def test_real_camera_hooks_and_epoch_lifetime(self):
        source=(ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        hooks=source[source.index('extern "C" void mp6_ao_camera_begin'):
                     source.index('static bool begin_scene_depth_pass')]
        self.native(r'''
#include <array>
#include <cassert>
#include "mp6_ao_depth_epoch.h"
static int enabled=2,drains=0;
static uint64_t serial=5;
static int mp6_enh_ambient_occlusion() { return enabled; }
static int mp6_ao_camera_tracking() { return mp6_enh_ambient_occlusion(); }
namespace gfx { uint64_t efb_depth_write_serial() { ++drains; return serial; } }
// The hooks read the count through this wrapper (its stream check is not under test).
static uint64_t depth_write_serial() { return gfx::efb_depth_write_serial(); }
std::array<Mp6AoDepthEpoch,16> g_depthEpochs{};
std::array<int,16> g_decals{},g_foliage{},queuedForeground{};
std::array<int,16> g_material{};
static size_t g_depthOwnerCount=0;
static int rtCamera=-1;
void mp6_rt_camera_epoch_begin(int camera) { rtCamera=camera; }
void mp6_rt_material_render(int,int) {}
void mp6_rt_flush() {}
// The camera's snapshots are dropped on the spot here (no recording tick).
static void camera_resources_end(int camera) { g_decals[camera]=0; g_foliage[camera]=0; g_material[camera]=0; }
static int discarded=0;
void mp6_ao_camera_snapshot_reset(int camera) { (void)camera; }
void inherited_camera_begin(int camera,uint64_t serial) { (void)camera; (void)serial; }
void inherited_depth_cleared(int camera) { (void)camera; }
void mp6_ao_foliage_render(int camera,int enabled) {
    assert(!enabled);queuedForeground[camera]=0;++discarded;
}
'''+hooks+r'''
int main() {
    int beforeInvalidDrains=drains;
    assert(!mp6_ao_camera_has_depth(0)); // no marker: fail closed
    assert(drains==beforeInvalidDrains); // invalid epochs do not query EFB serial
    for(int camera=0;camera<16;++camera) {
        mp6_ao_camera_begin(camera);
#ifdef _WIN32
        assert(rtCamera==camera);
#endif
        assert(!mp6_ao_camera_has_depth(camera));
        ++serial; // the clear quad
        mp6_ao_depth_cleared(camera);
        assert(!mp6_ao_camera_has_depth(camera));
        ++serial; // real geometry after the clear
        assert(mp6_ao_camera_has_depth(camera));
        queuedForeground[camera]=7;g_decals[camera]=9;g_foliage[camera]=11;
        const int other=(camera+1)%16;
        queuedForeground[other]=13;g_decals[other]=17;g_foliage[other]=19;
        mp6_ao_depth_cleared(camera);
        assert(!mp6_ao_camera_has_depth(camera));
        assert(!queuedForeground[camera] && !g_decals[camera] && !g_foliage[camera]);
        assert(queuedForeground[other]==13 && g_decals[other]==17 && g_foliage[other]==19);
    }
    serial=UINT64_MAX;mp6_ao_camera_begin(1);serial=0;
    assert(mp6_ao_camera_has_depth(1));
    enabled=0;int oldDrains=drains;
    mp6_ao_camera_begin(1);mp6_ao_depth_cleared(1);
    assert(!mp6_ao_camera_has_depth(1) && drains==oldDrains);
    enabled=1;assert(!mp6_ao_camera_has_depth(1)); // mid-frame enable has no depth marker
    mp6_ao_camera_begin(1);assert(!mp6_ao_camera_has_depth(1));
    for(auto& epoch:g_depthEpochs) epoch={}; // same reset as each admitted frame
    beforeInvalidDrains=drains;
    assert(!mp6_ao_camera_has_depth(1));
    assert(drains==beforeInvalidDrains);
    assert(!mp6_ao_camera_has_depth(-1) && !mp6_ao_camera_has_depth(16));
    mp6_ao_camera_begin(0);
    mp6_ao_depth_epoch_consume(&g_depthEpochs[0]);
    int beforeConsumedDrains=drains;
    assert(!mp6_ao_camera_has_depth(0) && drains==beforeConsumedDrains);
    mp6_ao_camera_begin(0);
    mp6_ao_depth_epoch_exclude(&g_depthEpochs[0]);
    int beforeExcludedDrains=drains;
    assert(!mp6_ao_camera_depth_open(0) && !mp6_ao_camera_has_depth(0) &&
           drains==beforeExcludedDrains);
#ifdef _WIN32
    g_depthOwnerCount=2;
    mp6_ao_camera_begin(3);
    mp6_ao_full_efb_depth_cleared(3);
    assert(mp6_ao_camera_depth_open(3) && !mp6_ao_camera_has_depth(3) && !g_depthOwnerCount);
#endif
    int oldDiscarded=discarded;
    mp6_ao_camera_begin(-1);mp6_ao_depth_cleared(16);mp6_ao_depth_cleared(-1);
    assert(discarded==oldDiscarded);
}
''')

    def test_android_ao_replay_midpoint_reserves_time_for_busy_frames(self):
        self.native(r'''
#include "mp6_fi_timing.h"
#include <cassert>
#include <cstdint>
int main() {
    const int64_t period=16666667, half=period/2, build=600000, cost=780000;
    const int64_t latency=4000000, room=1500000;
    const int64_t target=half-build, slack=target+room;
    assert(mp6_fi_midpoint_spacing_ns(period,slack,build,cost,latency)==target);
    assert(!mp6_fi_midpoint_spacing_ns(period,slack-1,build,cost,latency));
    assert(!mp6_fi_midpoint_spacing_ns(period,slack,0,cost,latency));
    assert(!mp6_fi_midpoint_spacing_ns(period,slack,build,0,latency));
    assert(!mp6_fi_midpoint_spacing_ns(period,slack,build,cost,0));
    assert(!mp6_fi_midpoint_spacing_ns(period,slack,half/3+1,cost,latency));
    assert(!mp6_fi_midpoint_spacing_ns(period,slack,build,half/3+1,latency));
    assert(!mp6_fi_midpoint_spacing_ns(period,slack,build,cost,half-half/4+1));
    assert(!mp6_fi_midpoint_spacing_ns(0,slack,build,cost,latency));
    assert(!mp6_fi_midpoint_spacing_ns(period,-1,build,cost,latency));
    const auto spacing=half*15/16;
    assert(mp6_fi_first_spacing_ns(period,spacing,build,cost)==target);
    assert(mp6_fi_first_spacing_ns(period,spacing,1,cost)==spacing);
    assert(mp6_fi_first_spacing_ns(period,spacing,build,0)==spacing);
    assert(mp6_fi_first_spacing_ns(period,spacing,0,cost)==spacing);
    assert(mp6_fi_first_spacing_ns(period,spacing,half/3,cost)==spacing);
    assert(mp6_fi_first_spacing_ns(period,spacing,build,half/3)==spacing);
    assert(mp6_fi_first_spacing_ns(period,0,build,cost)==0);
    for (int64_t lag=300000; lag<=3000000; lag+=100000) {
        const auto first=mp6_fi_first_spacing_ns(period,spacing,lag,cost);
        assert(first>0 && first<=spacing);
        assert(first==spacing || first+lag==half);
        for (int64_t spare=0; spare<period; spare+=250000) {
            const auto wait=mp6_fi_midpoint_spacing_ns(period,spare,lag,cost,latency);
            if (wait) {
                assert(wait+lag==half);
                assert(wait+room<=spare);
                assert(mp6_fi_deadline_fits(spare+cost,wait+room,0,cost));
            }
        }
    }
}
''')


    def test_mobile_ao_resume_keeps_the_prediction_in_order(self):
        self.native(r'''
#include "mp6_fi_timing.h"
#include <cassert>
#include <cmath>
#include <cstdint>
int main() {
    for (int predicted=0; predicted<=1000; ++predicted) {
        const double source = predicted/1000.0;
        const auto alpha = mp6_fi_visible_alpha(source);
        assert(alpha==(predicted<=750 ? source : 0.75));
        const auto previous=static_cast<int64_t>(alpha*1000.0);
        const auto first=static_cast<int64_t>(mp6_fi_resume_alpha(1000-previous,1,-0.5)*1000.0);
        const auto second=static_cast<int64_t>(mp6_fi_resume_alpha(-first,0,-0.25)*1000.0);
        assert(previous<1000+first && first<second && second<0);
    }
    assert(mp6_fi_resume_alpha(1000,1,-0.94)==-0.94);
    assert(mp6_fi_resume_alpha(1200,1,-0.99)==-0.99);
    assert(mp6_fi_resume_alpha(900,0,-0.50)==-0.50);
    assert(mp6_fi_resume_alpha(500,1,-0.10)==-0.10);
    assert(mp6_fi_resume_alpha(0,1,-0.5)==0.0);
    assert(mp6_fi_resume_alpha(1,0,-0.5)==0.0);
    // A visible prediction reached 50%. The next window cannot return to 6%.
    assert(std::abs(mp6_fi_resume_alpha(500,1,-0.94)+0.333)<1e-12);
    assert(std::abs(mp6_fi_resume_alpha(333,0,-0.44)+0.166)<1e-12);
    for (int room=1; room<1000; ++room) {
        for (int predicted=0; predicted<=1000; ++predicted) {
            const double initial=-predicted/1000.0;
            const double replay=mp6_fi_resume_alpha(room,1,initial);
            assert(replay>=initial && replay<=0.0);
            const auto first=static_cast<int64_t>(replay*1000.0);
            assert(first > -room);
            const double next=mp6_fi_resume_alpha(-first,0,-0.5);
            const auto second=static_cast<int64_t>(next*1000.0);
            assert(next>=-0.5 && next<=0.0);
            assert(second>first || first==0);
        }
    }
}
''')

    def test_mobile_exposed_tick_uses_its_slot_once(self):
        source = (ROOT/'src/gx/frame_interp.c').read_text()
        self.native(r'''
#include <cassert>
#undef _WIN32
#define __ANDROID__ 1
int s_heldWindow, s_heldShown, s_holdPending, s_gridLive, s_gridBudget;
int s_smoothMissRun, s_smoothPending, canHold;
struct { int nativePending; } s_presentOrder;
void mp6_scene_post_motion_scale(float) {}
void fi_show_held() { assert(false); }
int aurora_hold_next_frame() { return canHold; }
int menu;
int mp6_launcher_menu_presenting() { return menu; }
int fi_hold_enabled() { return 1; }
''' + function(source, 'mp6_fi_tick_frame_hidden') + r'''
int main() {
    for (s_gridLive=0; s_gridLive<=1; ++s_gridLive) {
        s_smoothPending=s_smoothMissRun=1;
        assert(!mp6_fi_tick_frame_hidden(1,0));
        assert(s_presentOrder.nativePending && !s_holdPending);
        assert(!s_smoothPending && !s_smoothMissRun);
        // A later tick with room must be able to resume interpolation.
        s_smoothPending=1;
        assert(mp6_fi_tick_frame_hidden(1,0));
        assert(s_smoothPending && !s_presentOrder.nativePending);
    }
    // A held tick still owns its endpoint, and Quick Party's hide wins.
    s_gridLive=canHold=s_smoothPending=s_smoothMissRun=1;
    assert(!mp6_fi_tick_frame_hidden(1,0));
    assert(s_holdPending && !s_presentOrder.nativePending && s_smoothPending);
    assert(mp6_fi_tick_frame_hidden(1,1));
    assert(!s_holdPending && !s_presentOrder.nativePending);
    // Live menu samples must be ordered even if a game image can be held.
    menu=1;
    s_smoothMissRun=0;
    assert(mp6_fi_tick_frame_hidden(1,0));
    assert(!s_holdPending && !s_presentOrder.nativePending);
    s_smoothMissRun=s_smoothPending=1;
    assert(!mp6_fi_tick_frame_hidden(1,0));
    assert(!s_holdPending && s_presentOrder.nativePending && !s_smoothPending);
}
''')

    def test_hidden_split_screen_jobs_wait_for_worker_retirement(self):
        common = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        submit = function(common, 'end_frame')
        publish = submit.index('g_retiredFrameId.store(frameId, std::memory_order_release)')
        self.assertLess(submit.index('callback(encoder);'), publish)
        self.assertLess(publish, submit.index('g_frameSlots.release(frameSlot);'))
        getter = next(line for line in common.splitlines() if line.startswith('uint64_t retired_frame_id()'))
        self.assertIn('std::memory_order_acquire', getter)
        ao = (ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        body = function(ao, 'mp6_ao_begin_frame_decode')
        sweep = body[body.index('    const uint64_t retired ='):body.index(
            '\n#', body.index('    const uint64_t retired ='))]
        self.assertNotIn('upstream.scratch', sweep)
        post = (ROOT/'src/gx/scene_post.cpp').read_text()
        effects = function(post, 'mp6_scene_post_begin_frame_decode')
        release = effects[effects.index('    const auto retired ='):]
        self.native(r'''
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
namespace gfx {
std::atomic<uint64_t> g_retiredFrameId{0};
''' + getter + r'''
}
struct Slot {
    std::atomic<bool> available{true};
    uint64_t frame=UINT64_MAX, queuedFrame=0;
    void *color=nullptr, *depth=nullptr, *motionView=nullptr, *composite=nullptr;
    bool signal=false, blur=false, tiles=false, inputs=false;
    struct Scratch { operator bool() const { return false; } void reset() {} } cleanDepth;
    void release_signal() {}
    void release_inputs() { inputs=false; }
};
std::array<Slot,64> g_foliageSeeds, g_jobs;
std::array<Slot,32> postJobs;
uint64_t g_frame=0;
constexpr int g_budgetLevel=0;
constexpr uint64_t idleFrames=120;
void sweepAO() {
''' + sweep + r'''
}
void sweepPost() {
''' + release.replace('g_jobs','postJobs') + r'''
Slot& take(auto& slots,uint64_t packet) {
    for (auto& s : slots) {
        if (!s.available) continue;
        s.available=false;
        s.frame=s.queuedFrame=packet;
        s.depth=s.color=s.composite=s.motionView=&s;
        s.inputs=true;
        return s;
    }
    assert(false && "No free split-screen slot");
    return slots.front();
}
int main() {
    for (uint64_t i=1;i<=100;i++) {
        // Producer ticks are deliberately unrelated to packet IDs. Even
        // after many ticks, an unretired packet still owns its inputs.
        g_frame=1000*i;
        const uint64_t packet=3*i;
        const uint64_t done=packet>12 ? packet-12 : 0;
        gfx::g_retiredFrameId.store(done,std::memory_order_release);
        sweepAO();
        sweepPost();
        for (auto& s:g_foliageSeeds) if (s.queuedFrame) {
            assert(s.available==(s.queuedFrame<=done));
            assert(bool(s.depth)==!s.available);
        }
        for (auto& s:postJobs) if (s.queuedFrame) {
            assert(s.available==(s.queuedFrame<=done));
            assert(bool(s.depth)==!s.available && bool(s.color)==!s.available && bool(s.motionView)==!s.available);
        }
        for (auto& s:g_jobs) if (s.queuedFrame) {
            assert(s.available==(s.queuedFrame<=done));
            assert(s.inputs==!s.available && bool(s.composite)==!s.available);
        }
        for (int view=0; view<4; ++view) {
            take(g_foliageSeeds,packet);
            take(g_foliageSeeds,packet);
            take(postJobs,packet);
            take(g_jobs,packet).frame=g_frame;
        }
    }
}
''')

    def test_private_coverage_can_delay_only_unobserved_msaa_color(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        body = function(source, 'resolve_pass_impl')
        start = body.index('  const bool depthSeed =')
        schedule = body[start:body.index('  auto& frame = current_frame_packet();', start)]
        self.native(r'''
#include <cassert>
namespace wgpu { enum class StoreOp { Store, Discard }; }
bool compatibility;
bool ao_compatibility_mode() { return compatibility; }
int main() {
    for (unsigned mask = 0; mask < 128; ++mask) {
        bool openCoverage = mask & 1;
        compatibility = mask & 2;
        struct { bool color; } desc{bool(mask & 4)};
        struct {
            unsigned msaaSamples;
            bool resolveTarget, snapshotColorDst;
            wgpu::StoreOp colorStoreOp;
            bool deferColorResolve;
        } prevPass{mask & 8 ? 4u : 1u, bool(mask & 16), bool(mask & 32),
                   mask & 64 ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard, false};
''' + schedule + r'''
        bool privateSeed = openCoverage && (mask & 8) && !(mask & 32) && (mask & 64);
        bool observed = desc.color || prevPass.resolveTarget;
        assert(prevPass.deferColorResolve == (!observed && (!compatibility || privateSeed)));
    }
}
''')

    def test_depth_only_frame_task_keeps_live_attachments(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        body = function(source, 'push_encoder_task_impl')
        schedule = body[body.index('  const bool depthOnly ='):body.index('  enqueue_pass(')]
        self.native(r'''
#include <cassert>
namespace wgpu { enum class StoreOp { Store, Discard }; }
struct Pass {
    bool contents, consumer, storedDepth, captureDepthSnapshot;
    bool deferColorResolve = false, discardable = false;
    wgpu::StoreOp depthStoreOp = wgpu::StoreOp::Discard;
    bool has_content() const { return contents; }
    bool has_consumer() const { return consumer; }
};
static bool compatibility;
bool ao_compatibility_mode() { return compatibility; }
void seal(Pass& prevPass, bool readsDepth, bool frameOutputOnly, bool interop) {
''' + schedule + r'''
}
int main() {
    for (unsigned mask = 0; mask < 256; ++mask) {
        const bool draws = mask & 1, copy = mask & 2, depth = mask & 4;
        const bool effect = mask & 8, interop = mask & 16;
        compatibility = mask & 32;
        const bool stored = mask & 64, capture = mask & 128;
        Pass p{draws, copy, stored, capture};
        seal(p, depth, effect, interop);
        if (depth) assert(p.depthStoreOp == wgpu::StoreOp::Store);
        const bool localDepth = depth && effect && !interop;
        const bool defer = localDepth && !compatibility && !copy;
        assert(p.deferColorResolve == defer);
        const bool unused = !draws && !copy && !capture;
        const bool ready = !depth || defer || (localDepth && stored);
        assert(p.discardable == (unused && ready));
    }
}
''')

    def test_hidden_coverage_keeps_real_readers_only(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        direct = function(source, 'resolve_pass_impl').split('if (directColor) {', 1)[1].split('}', 1)[0]
        self.assertIn('prevPass.outputSnapshot = frameOutputOnly;', direct)
        self.native(r'''
#include <cassert>
#include <cstddef>
#include <vector>
struct RenderPass {
    bool resolveTarget{}, colorSnapshotExported{}, snapshotColorDst{}, snapshotDepthDst{};
    bool outputSnapshot{}, captureDepthSnapshot{}, hiddenDroppable{true}, hiddenTail{};
};
struct Task { bool skipWhenHidden{true}, skipped{}; };
enum class FrameOpType { RenderPass, EncoderTask, Copy };
struct FrameOp { FrameOpType type; RenderPass *renderPass{}; Task *encoderTask{}; };
struct FramePacket { std::vector<FrameOp> deferredOps; bool tailSkipped{}; };
namespace depth_peek { bool needs_frame_snapshot() { return true; } }
''' + function(source, 'drop_hidden_tail') + r'''
int main() {
    using Op = FrameOpType;
    for (int mode = 0; mode < 6; ++mode) {
        RenderPass shadow{.resolveTarget=true};
        RenderPass scene{.snapshotDepthDst=true, .outputSnapshot=true};
        RenderPass coverage{.colorSnapshotExported=true, .outputSnapshot=mode!=1};
        RenderPass output{.captureDepthSnapshot=mode==4};
        Task ao{.skipWhenHidden=mode!=3};
        FramePacket frame{{{Op::RenderPass,&shadow}, {Op::RenderPass,&scene}, {Op::RenderPass,&coverage},
                           {Op::EncoderTask,nullptr,&ao}, {Op::RenderPass,&output}}};
        if (mode==2) frame.deferredOps.push_back({Op::Copy});
        if (mode==5) coverage.snapshotDepthDst = coverage.outputSnapshot = true;
        drop_hidden_tail(frame);
        assert(!shadow.hiddenTail);
        assert(scene.hiddenTail == (mode==0 || mode==5));
        assert(coverage.hiddenTail == scene.hiddenTail);
        assert(ao.skipped == (mode==0 || mode==1 || mode==5));
        assert(output.hiddenTail == (mode!=2 && mode!=4));
    }
}
''')

    def test_idle_pass_snapshots_release_only_the_unused_attachment(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        get = function(source, 'acquire_pass_snapshot')
        marks = get[get.index('  if (wantColor) entry.colorFrame'):get.index('  if (wantColor &&')]
        self.native(r'''
#include <cassert>
#include <cstdint>
#include <memory>
#include <utility>
using Handle = std::shared_ptr<int>;
namespace webgpu { struct TextureWithSampler { Handle texture, view; }; }
unsigned retired = 0;
void retire_texture(Handle handle) { assert(handle); ++retired; }
''' + declaration(source, 'PassSnapshotEntry') + r'''
struct Frame { uint64_t frameId; };
void touch(PassSnapshotEntry& entry, Frame* g_recordingFrame, bool wantColor, bool wantDepth) {
''' + marks + r'''
}
int main() {
    Frame frame{10};
    PassSnapshotEntry entry;
    auto color = std::make_shared<int>(12), depth = std::make_shared<int>(13);
    entry.color = {color, color};
    entry.depth = {depth, depth};
    touch(entry, &frame, true, true);
    entry.release_idle(249);
    assert(!retired && entry.color.view && entry.depth.view);
    frame.frameId = 249;
    touch(entry, &frame, false, true);
    entry.release_idle(250);
    assert(retired == 1 && !entry.color.texture && !entry.color.view);
    assert(color.use_count() == 1 && *color == 12 && entry.depth.view == depth);
    entry.release_idle(488);
    assert(retired == 1);
    entry.release_idle(489);
    entry.release_idle(1000);
    assert(retired == 2 && depth.use_count() == 1 && *depth == 13);
}
''')

    def test_private_seed_does_not_consume_or_alias_frame_snapshots(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        get = function(source, 'acquire_pass_snapshot')
        acquire = get[get.index('  auto& pool = '):get.index('  const wgpu::Extent3D size')]
        self.native(r'''
#include <cassert>
#include <vector>
struct Entry { unsigned token = 0; };
struct Pool { std::vector<Entry> entries; unsigned used = 0; };
Pool g_passSnapshots;
Entry g_coverageSeed;
Entry& get(bool coverageSeed) {
''' + acquire + r'''
    return entry;
}
int main() {
    auto* seed = &get(true);
    seed->token = 41;
    for (unsigned frame = 0; frame != 6; ++frame) {
        Pool& pool = g_passSnapshots;
        pool.used = 0;
        for (unsigned i = 0; i != 4; ++i) {
            Entry& entry = get(false);
            assert(entry.token == (frame ? 100 + i : 0));
            entry.token = 100 + i;
            assert(&get(true) == seed && seed->token == 41);
            assert(pool.used == i + 1);
        }
        for (unsigned i = 0; i != 4; ++i) assert(pool.entries[i].token == 100 + i);
    }
}
''')

    def test_coverage_seed_contains_every_gx_scissor(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        render = function(source, 'render')
        snapshot = render[render.index('  if (const auto& seed = passInfo.coverageDepth;'):
                          render.index('  // Decide before encoding the attachment store.')]
        self.assertIn('passInfo.snapshotDepthDst && !passInfo.snapshotForCoverage', render)
        self.assertLess(render.index('passInfo.coverageDepth;'), render.index('BeginRenderPass('))
        close = function(source, 'resolve_pass_impl')
        self.assertLess(close.index('prevPass.coverageBounds = gx_draw_bounds('),
                        close.index('end_offscreen();'))
        self.assertIn('!g_retainRecording', function(source, 'gx_keep_visible_bounds'))
        self.native(r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>
struct DrawContext { struct Bounds { uint32_t x, y, width, height; }; };
struct ClipRect { int32_t x, y, width, height; };
struct Viewport { float left=0; };
struct FrameStream { float data[32]{}; };
static uint8_t* frame_stream_data(FrameStream& f, uint32_t start, uint32_t size) {
    return start+size <= sizeof(f.data) ? (uint8_t*)f.data+start : nullptr;
}
struct Box { unsigned count=0; };
static void clip_coverage_to_box(ClipRect& r, const Viewport& v, const Box& box, const std::array<float,28>& m) {
    assert(m[0]==3 && box.count==7 && v.left==2);
    r={10,7,3,5};
}
enum class CommandType { SetScissor, Draw, CustomDraw, SetViewport };
enum class ShaderType { GX, Clear };
struct Command {
    CommandType type;
    struct {
        ClipRect setScissor;
        struct {
            ShaderType type;
            struct { Box positionBounds; unsigned clipMatrixOffset; struct {unsigned offset,size;} uniformRange; } gx;
        } draw;
        Viewport setViewport;
    } data{};
};
struct RenderPass {
    struct { uint32_t width, height; } targetSize{891, 501};
    bool colorSnapshotTarget = true, depthReadOnly = false;
    unsigned customDraws = 1;
    struct { int src, dst; unsigned samples; } coverageDepth{17, 23, 4};
    std::optional<DrawContext::Bounds> coverageBounds;
    std::vector<Command> commands;
};
namespace tex_copy_conv {
int calls;
ClipRect last;
void snapshot_depth(int cmd, int src, unsigned samples, int dst, const ClipRect& clip) {
    assert(cmd == 9 && src == 17 && dst == 23 && samples == 4);
    ++calls;
    last = clip;
}
}
static DrawContext::Bounds gx_draw_bounds(const RenderPass&, FrameStream* = nullptr);
''' + function(source, 'gx_draw_bounds') + r'''
void copy(int cmd, const RenderPass& passInfo) {
''' + snapshot + r'''
}
int main() {
    RenderPass p;
    auto check = [&](uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
        const auto b = gx_draw_bounds(p);
        assert(b.x == x && b.y == y && b.width == w && b.height == h);
        using namespace tex_copy_conv;
        calls = 0;
        copy(9, p);
        assert(calls == (w && h ? 1 : 0));
        if (calls) {
            if (w == 891 && h == 501) assert(!last.width && !last.height);
            else assert(last.x == x && last.y == y && last.width == w && last.height == h);
        }
    };
    auto clip = [&](ClipRect r) { p.commands.push_back({CommandType::SetScissor, {r}}); };
    auto draw = [&]() { p.commands.push_back({CommandType::Draw}); };
    p.commands.push_back({CommandType::CustomDraw});
    check(0, 0, 0, 0);
    draw(); check(0, 0, 891, 501);
    p.commands.pop_back();
    clip({0, 0, 891, 501});  // Replaced before any geometry uses it.
    clip({446, 250, 450, 255});
    draw(); check(446, 250, 445, 251);
    clip({20, 8, 89, 100});
    draw(); check(20, 8, 871, 493);
    clip({-1, 25, 32, 32});
    draw();
    clip({0, 0, 600, 0});
    draw(); check(20, 8, 871, 493);
    p.customDraws = 2;
    check(0, 0, 891, 501);
    p.customDraws = 1;
    p.colorSnapshotTarget = false;
    check(0, 0, 891, 501);
    p.colorSnapshotTarget = true;
    p.depthReadOnly = true;
    check(0, 0, 891, 501);
    p.depthReadOnly = false;
    p.commands.back().data.draw.type = ShaderType::Clear;
    check(0, 0, 891, 501);

    // Only a complete, readable matrix pair may shrink a draw. The worker
    // consumes the recorded rectangle after the uniform stream is gone.
    p.commands.clear();
    p.commands.push_back({CommandType::SetViewport});
    p.commands.back().data.setViewport.left=2;
    draw();
    auto& gx = p.commands.back().data.draw.gx;
    gx.positionBounds.count=7;
    FrameStream stream;
    stream.data[1]=3;
    gx.clipMatrixOffset=4;
    gx.uniformRange={0,115};
    assert(gx_draw_bounds(p,&stream).width==891);
    gx.uniformRange={20,116};
    assert(gx_draw_bounds(p,&stream).width==891);
    gx.uniformRange={0,116};
    p.coverageBounds=gx_draw_bounds(p,&stream);
    stream.data[1]=0;
    check(10,7,3,5);
    p.coverageBounds.reset();
    stream.data[1]=3;
    clip({701,321,40,50});
    draw(); // uncertified geometry keeps its own entire scissor
    p.coverageBounds=gx_draw_bounds(p,&stream);
    check(10,7,731,364);
}
''')

    def test_private_snapshot_reuse_waits_for_the_efb_reader(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        resolve = function(source, 'resolve_pass_impl')
        collect = resolve[resolve.index('  if (!g_inOffscreen && g_passSnapshots.consumed)'):
                          resolve.index('  const bool reuseDepth =')]
        self.native(r'''
#include <cassert>
#include <cstdint>
#include <vector>
namespace wgpu {
struct TextureView {
    int id = 0;
    int Get() const { return id; }
    explicit operator bool() const { return id != 0; }
};
}
struct PassSnapshotEntry {
    struct { wgpu::TextureView view; } color, depth;
};
''' + declaration(source, 'PassSnapshotPool') + r'''
PassSnapshotPool g_passSnapshots;
bool g_recordingFrame = true, g_inOffscreen = false;
unsigned g_currentRenderPass = 0;
struct Pass { wgpu::TextureView unchangedDepthSnapshot; };
Pass passes[1];
Pass* current_render_passes() { return passes; }
''' + function(source, 'retire_effect_snapshot') + r'''
void resolve() {
''' + collect + r'''
}
int main() {
    auto& pool = g_passSnapshots;
    pool.entries.resize(3);
    for (unsigned i = 0; i < 3; ++i) {
        pool.entries[i].color.view.id = i + 10;
        pool.entries[i].depth.view.id = i + 20;
    }
    retire_effect_snapshot({10});
    resolve();
    assert(!pool.used);
    // A decal or a later snapshot can outlive a camera's composite.
    pool.used = 2;
    retire_effect_snapshot({10});
    resolve();
    assert(pool.used == 2);
    passes[0].unchangedDepthSnapshot = {21};
    retire_effect_snapshot({11});
    resolve();
    assert(pool.used == 2);
    passes[0].unchangedDepthSnapshot = {};
    retire_effect_snapshot({11});
    assert(pool.used == 2);
    // An offscreen target may suspend its EFB reader.
    g_inOffscreen = true;
    resolve();
    assert(pool.used == 2);
    ++pool.used;
    g_inOffscreen = false;
    resolve();
    assert(pool.used == 3);
    retire_effect_snapshot({12});
    retire_effect_snapshot({12});
    resolve();
    assert(pool.used == 2);
    resolve();
    assert(pool.used == 2);
    // Several cameras reuse the same private slot after its last read.
    for (int i = 0; i < 8; ++i) {
        retire_effect_snapshot({11});
        resolve();
        assert(pool.used == 1);
        ++pool.used;
    }
}
''')


    def test_android_deferred_msaa_camera_and_coverage(self):
        source = (ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        self.native(r'''
#include <cassert>
#undef _WIN32
#define __ANDROID__ 1
int t_coverageCamera = -1, g_depthWriter = -1;
bool hidden = true, ao = true, compat = false, batch = false;
bool offscreen = false, rt = false, noting = false, worker = false;
unsigned samples = 4;
struct { unsigned depthSamples = 0; } g_coverage;
namespace gfx {
bool ao_compatibility_mode() { return compat; }
unsigned efb_sample_count() { return samples; }
bool is_offscreen() { return offscreen; }
}
bool aurora_frame_hidden() { return hidden; }
bool mp6_ft_noting() { return noting; }
bool mp6_ft_recorded() { return worker; }
bool mp6_rt_active() { return rt; }
bool mp6_rt_batch_enabled() { return batch; }
bool mp6_enh_ambient_occlusion() { return ao; }
''' + function(source, 'defer_hidden_camera') + function(source, 'mp6_coverage_depth_samples') + r'''
int main() {
    assert(defer_hidden_camera());
    hidden = false; assert(!defer_hidden_camera()); hidden = true;
    ao = false; assert(!defer_hidden_camera()); ao = true;
    rt = true; assert(!defer_hidden_camera()); rt = false;
    batch = true; assert(!defer_hidden_camera()); batch = false;
    offscreen = true; assert(!defer_hidden_camera()); offscreen = false;
    samples = 1; assert(!defer_hidden_camera()); samples = 4;
    g_depthWriter = 0; assert(!defer_hidden_camera()); g_depthWriter = -1;
    compat = true; assert(defer_hidden_camera());
    noting = true; assert(!defer_hidden_camera());
    t_coverageCamera = 1;
    assert(!mp6_coverage_depth_samples());
    compat = false;
    assert(mp6_coverage_depth_samples() == 4);
    worker = true; assert(!mp6_coverage_depth_samples()); worker = false;
    t_coverageCamera = -1; assert(!mp6_coverage_depth_samples());
    noting = false;
    g_coverage.depthSamples = 4; assert(mp6_coverage_depth_samples() == 4);
}
''')

    def test_recorded_msaa_uses_the_same_seed_as_the_live_pass(self):
        source=(ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        policy=function(source,'mp6_ft_defer_supported')
        samples=function(source,'mp6_coverage_depth_samples')
        self.native(r'''
#include <cassert>
static bool compat=false,ao=true,rt=true,batch=false,recording=true,worker=false;
static unsigned count=4;
static struct { int camera=0; unsigned depthSamples=4; } g_coverage;
namespace gfx {
bool ao_compatibility_mode() { return compat; }
unsigned efb_sample_count() { return count; }
}
static bool mp6_enh_ambient_occlusion() { return ao; }
static bool mp6_rt_active() { return rt; }
static bool mp6_rt_batch_enabled() { return batch; }
static bool mp6_ft_noting() { return recording; }
static bool mp6_ft_recorded() { return worker; }
'''+policy+'\n'+samples+r'''
int main() {
#ifdef _WIN32
    assert(mp6_ft_defer_supported(0));
    assert(mp6_coverage_depth_samples()==4);
#else
    assert(!mp6_ft_defer_supported(0));
#endif
    assert(!mp6_ft_defer_supported(1));
    worker=true;
    assert(!mp6_coverage_depth_samples());
    worker=false;
    recording=false;
    assert(mp6_coverage_depth_samples()==4);
#ifdef _WIN32
    g_coverage.depthSamples=0;
    assert(!mp6_coverage_depth_samples());
    g_coverage.camera=-1;
    assert(mp6_coverage_depth_samples()==4);
    compat=true;
    assert(!mp6_coverage_depth_samples());
    compat=false;
    count=1;
    assert(!mp6_coverage_depth_samples());
    count=4;
#endif
    recording=true;
    rt=false;
    assert(!mp6_ft_defer_supported(0));
    rt=true;
    batch=true;
    assert(!mp6_ft_defer_supported(0));
    batch=false;
    count=2;
    assert(!mp6_ft_defer_supported(0));
    count=4;
    compat=true;
    assert(!mp6_ft_defer_supported(0));
    count=1;
    assert(!mp6_ft_defer_supported(0) && !mp6_ft_defer_supported(1));
    ao=false;
    assert(mp6_ft_defer_supported(0) && mp6_ft_defer_supported(1));
    assert(!mp6_coverage_depth_samples());
    batch=true;
    assert(!mp6_ft_defer_supported(0) && !mp6_ft_defer_supported(1));
}
''')

    def test_renderer_depth_predicate_and_serial(self):
        path=ROOT/'third_party/aurora/lib/gx/command_processor.cpp'
        if not path.exists(): self.skipTest('configured renderer unavailable')
        source=path.read_text()
        start=source.index('static uint64_t g_efbDepthWriteSerial')
        predicate=function(source,'note_efb_depth_write')
        stop=source.index(predicate,start)+len(predicate)
        self.native(r'''
#include <cstdint>
#include <cassert>
struct { bool depthCompare=true,depthUpdate=true; } g_gxState;
static bool offscreen=false;
namespace gfx { bool is_offscreen() { return offscreen; } }
'''+source[start:stop]+r'''
int main() {
    assert(efb_depth_write_serial()==0);
    for(int test=0;test<8;++test) {
        g_gxState.depthCompare=test&1;g_gxState.depthUpdate=test&2;offscreen=test&4;
        auto before=efb_depth_write_serial();note_efb_depth_write();
        assert(efb_depth_write_serial()-before==uint64_t(test==3));
    }
    g_gxState.depthCompare=g_gxState.depthUpdate=true;offscreen=false;
    auto before=efb_depth_write_serial();
    note_efb_depth_write();note_efb_depth_write(); // merged draws must not lose writes
    assert(efb_depth_write_serial()==before+2);
}
''')
        # Verify both submission paths actually call the tested helper.
        merge_start=source.index('  if (canMerge) {')
        merged=source[merge_start:source.index('static void handle_draw(u8',merge_start)]
        self.assertIn('note_efb_depth_write();\n    return;',merged)
        submitted=source[source.index('static void finish_gx_draw(const PreparedDraw& prepared, GXPrimitive prim'):]
        self.assertIn('  note_efb_depth_write();\n',submitted.split('gfx::push_draw_command(draw);')[0])
        indexed=source[source.index('} else if (subCmd == GX_AURORA_DRAW_INDEXED) {'):]
        self.assertIn('push_gx_draw(',indexed.split('{',1)[1].split('} else if')[0])

    def test_admission_only_and_clear_hooks(self):
        port=(ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        apply=port[port.index('extern "C" void mp6_ao_apply'):port.index('extern "C" void mp6_ao_shutdown')]
        self.assertNotIn('mp6_ao_camera_has_depth',apply) # FI replays admitted markers
        # The tick's half of the frame's begin (mp6_ao_begin_frame runs both).
        begin=port[port.index('extern "C" void mp6_ao_begin_tick'):port.index('extern "C" void mp6_ao_camera_begin')]
        self.assertIn('for (auto &epoch:g_depthEpochs) epoch={};',begin)
        adapter=(ROOT/'src/hsf/mp6_ambient_occlusion.c').read_text()
        camera_end=adapter[adapter.index('void mp6_ao_camera_end(int camera)'):]
        self.assertLess(camera_end.index('const int hasDepth='),camera_end.index('mp6_ao_foliage_render(camera, 0)'))
        self.assertIn('if (!hasDepth)',camera_end)
        self.assertIn('mp6_ao_camera_consume(camera);',camera_end)
        patch=(ROOT/'compat/decomp/src__game__hsfman.c.patch').read_text()
        self.assertIn('+        mp6_fi_capture_camera(Hu3DCameraNo);\n+        mp6_ao_camera_begin(Hu3DCameraNo);',patch)
        # A clear terminates the old 3D depth epoch.  The pending AO pass must
        # be flushed before the clear, then the post-GXEnd hook must retire the
        # epoch.  Checking the order catches the subtle failure where the
        # clear invalidates the source before AO has consumed it.
        clear = patch[patch.index('+    mp6_ao_depth_about_to_clear(Hu3DCameraNo);')-400:]
        self.assertIn('mp6_ao_depth_about_to_clear(Hu3DCameraNo);', clear)
        self.assertLess(clear.index('mp6_ao_depth_about_to_clear(Hu3DCameraNo);'),
                        patch.index('+    GXEnd();\n+    mp6_ao_depth_cleared(Hu3DCameraNo);'))
        self.assertIn('mp6_ao_camera_end(camera);', adapter)
        before_clear = function(adapter, 'mp6_ao_depth_about_to_clear')
        self.assertLess(before_clear.index('mp6_ao_camera_end(camera);'),
                        before_clear.index('mp6_rt_flush();'))
        self.assertIn('+    GXEnd();\n+    mp6_ao_depth_cleared(Hu3DCameraNo);',patch)
        # Hu3DZClear is a depth-destruction boundary, not a new camera
        # configuration.  Its pre-clear flush must retain the last model/view
        # snapshot even while the clear code rewrites projection state.
        original=(Path(build.DECOMP)/'src/game/hsfman.c').read_text(encoding='utf-8')
        current=apply_patches.apply_unified_diff(original,patch)
        # hsfman has a forward declaration as well as the definition; use the
        # function body so ordering checks cannot accidentally inspect the
        # prototype near the file header.
        clear_start=current.rindex('void fn_8002BF48(void)\n{')
        clear_end=current.index('void fn_8002C2AC',clear_start)
        clear_body=current[clear_start:clear_end]
        self.assertIn('mp6_ao_depth_about_to_clear(Hu3DCameraNo);',clear_body)
        self.assertNotIn('mp6_ao_camera_configured',clear_body)
        # Both layer-hook entry points can be Hu3DZClear.  They must retain
        # the saved geometry view for the pre-clear flush instead of replacing
        # it with the clear hook's projection.  Inspect the applied source so
        # a guard cannot exist only in patch context or on a declaration.
        pre_start=current.index('if(layerHook[lbl_802C01A6][layer])')
        pre_end=current.index('if(layerNum[layer])',pre_start)
        post_start=current.index('if(layerHook[lbl_802C01A6][layer+8])')
        post_end=current.index('mp6_ao_camera_end(Hu3DCameraNo);',post_start)
        for label, block, camera in (('pre-layer',current[pre_start:pre_end],'Hu3DCameraNo'),
                                     ('post-layer',current[post_start:post_end],'lbl_802C01A6')):
            compact=''.join(block.split())
            guard='if(hookFunc!=(HU3D_LAYER_HOOK)Hu3DZClear){'
            self.assertIn(guard,compact,msg=label)
            guard_at=compact.index(guard)
            config_at=compact.index('mp6_ao_camera_configured('+camera+');')
            self.assertLess(guard_at,config_at,msg=label)
            self.assertGreater(compact.index('}',guard_at),config_at,msg=label)
            self.assertGreater(compact.rfind('hookFunc=layerHook',0,guard_at),-1,msg=label)
            install_at=compact.index('Hu3DCameraSet(')
            split_at=compact.index('mp6_rt_camera_before_install(Hu3DCameraNo);')
            self.assertLess(split_at,install_at,msg=label)

    def test_foreground_effects_blend_over_the_finished_scene(self):
        """Shade before the switch lightning, snow effects and pointer glow."""
        source = apply_patches.generated_source(build.DECOMP, 'src/game/hsfman.c')
        start = source.index('if(layerNum[layer])')
        end = source.index('Hu3DDrawPreInit();', start)
        block = ''.join(source[start:end].split())
        self.assertIn('if(((layer==4&&omcurovl==DLL_m654dll)||'
                      '(layer==6&&(omcurovl==DLL_m626dll||omcurovl==DLL_m680dll)))&&'
                      'mp6_rt_active()&&mp6_ao_camera_tracking()){'
                      'mp6_ao_camera_end(Hu3DCameraNo);}', block)
        self.assertLess(block.index('mp6_ao_camera_end('), block.index('mp6_rt_camera_before_install('))

    def test_deferred_hook_reinstalls_the_current_camera(self):
        draw = apply_patches.generated_source(build.DECOMP, 'src/game/hsfdraw.c')
        start = draw.index('hookFunc(drawObj->model, &drawObj->matrix);')
        end = draw.index('Hu3DObjInfoP = drawObj->object->constData;', start)
        hook = ''.join(draw[start:end].split())
        split = hook.index('!lbl_802C01B0&&mp6_rt_camera_before_install(Hu3DCameraNo);')
        install = hook.index('Hu3DCameraSet(')
        configured = hook.index('if(newView)mp6_ao_camera_configured(Hu3DCameraNo);')
        self.assertLess(split, install)
        self.assertLess(install, configured)

    def test_2d_scope_exclusion_is_explicit_and_cleared_for_new_3d(self):
        """Feedback/illustration passes cannot inherit the preceding 3D AO."""
        header = (ROOT/'include/mp6_ambient_occlusion.h').read_text()
        self.assertIn('void mp6_ao_camera_exclude(int camera);', header)
        port = (ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        self.assertIn('extern "C" void mp6_ao_camera_exclude(int camera)', port)
        # Exclusion is a scope boundary, not a global feature toggle.  The
        # depth-clear hook must reset it so later geometry in the same camera
        # can be shaded again.
        scope = port[port.index('extern "C" void mp6_ao_camera_begin'):
                     port.index('extern "C" int mp6_ao_camera_has_depth')]
        self.assertLess(scope.index('mp6_ao_camera_exclude'),
                        scope.index('extern "C" void mp6_ao_depth_cleared'))
        self.assertIn('mp6_ao_camera_exclude', scope)
        opening=(ROOT/'compat/decomp/src__REL__bootDll__opening.c.patch').read_text()
        mdsel=(ROOT/'compat/decomp/src__REL__mdseldll__mdsel.c.patch').read_text()
        mdparty=(ROOT/'compat/decomp/src__REL__mdpartydll__stage.c.patch').read_text()
        self.assertIn('mp6_ao_camera_exclude(Hu3DCameraNo);', opening)
        self.assertLess(opening.index('mp6_ao_camera_exclude(Hu3DCameraNo);'),
                        opening.index('mp6_widescreen_camera_native_target(OPENING_CAMERA_BIT, 1);'))
        for patch in (mdsel, mdparty):
            self.assertIn('mp6_ao_camera_end(Hu3DCameraNo);', patch)
            self.assertIn('mp6_ao_camera_exclude(Hu3DCameraNo);', patch)
            self.assertLess(patch.index('mp6_ao_camera_end(Hu3DCameraNo);'),
                            patch.index('mp6_ao_camera_exclude(Hu3DCameraNo);'))

if __name__=='__main__': unittest.main()
