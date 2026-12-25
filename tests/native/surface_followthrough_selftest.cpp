#include <cassert>
#include <cstdint>
#include <cstdio>
#include <utility>

#include "frame_output.hpp"
#define ZoneScopedN(x) ((void)0)
namespace wgpu {
enum class SurfaceGetCurrentTextureStatus { SuccessOptimal,SuccessSuboptimal,Timeout,Outdated,Lost,Error };
enum class Status { Error,Success };
struct ConvertibleStatus {
    Status value;
    ConvertibleStatus(Status s):value(s) {}
    operator bool() const { return value==Status::Success; }
};
struct TextureView { bool valid=false;operator bool() const { return valid; } };
struct Texture {
    bool valid=false;
    operator bool() const { return valid; }
    TextureView CreateView() { return {valid}; }
};
struct SurfaceTexture { SurfaceGetCurrentTextureStatus status;Texture texture; };
}
using Status=wgpu::SurfaceGetCurrentTextureStatus;
Status suppliedStatus=Status::SuccessOptimal;
bool suppliedTexture=true,presentSuccess=true;
int acquired=0,presented=0,refreshes=0,released=0,completed=0;
namespace window {
bool presentable=true;
struct SurfaceLock {};
enum class CustomEvent { RefreshSurface };
bool is_presentable() { return presentable; }
void push_custom_event(CustomEvent) { assert(presented==0||presentSuccess);++refreshes; }
}
struct Surface {
    bool valid=false;
    operator bool() const { return valid; }
    void GetCurrentTexture(wgpu::SurfaceTexture* texture) {
        ++acquired;*texture={suppliedStatus,{suppliedTexture}};
    }
    wgpu::ConvertibleStatus Present() {
        ++presented;
        return presentSuccess?wgpu::Status::Success:wgpu::Status::Error;
    }
} g_surface;
namespace webgpu { void release_surface() { ++released;g_surface={}; } }
namespace gfx {
using aurora::gfx::FrameOutput;
using aurora::gfx::FrameOutputRecovery;
FrameOutputRecovery recovery;
FrameOutput output;
FrameOutput worker_frame_output() { return output; }
bool frame_output_allows_present(const FrameOutput& frame) { return recovery.allows_present(frame); }
void frame_output_presented(const FrameOutput& frame) { recovery.presented(frame); }
void after_present() { ++completed; }
struct WorkerTiming { uint64_t generation; };
WorkerTiming worker_frame_timing() { return {7}; }
}
namespace magic_enum { template<class T> int enum_name(T) { return 0; } }
struct Logger {
    template<class... T> void warn(const char*,T...) {}
    template<class... T> void info(const char*,T...) {}
    template<class... T> void error(const char*,T...) {}
} Log;
static bool skipPresent=false; // a hidden (never presented) frame
static bool holdPresent=false; // a held frame composes into its own image, not the surface
static std::atomic_bool g_hasPresentedFrame = false;
static std::atomic<uint64_t> g_presentedFrames{0}; // aurora_presented_frames()
// aurora.cpp keeps two held frames (image and bind group are not under test).
struct HeldFrame {
    uint64_t seq=0;
    bool ready=false;
    uint64_t timingGeneration=0;
    gfx::FrameOutput output;
};
static HeldFrame g_held[2];
static int g_heldWrite=0;
static HeldFrame* oldest_held_frame() {
    HeldFrame* oldest=nullptr;
    for(auto& held:g_held) {
        if(held.ready&&(oldest==nullptr||held.seq<oldest->seq)) oldest=&held;
    }
    return oldest;
}
static int heldTargets=0;
static void held_frame_target(wgpu::Texture& texture,wgpu::TextureView& view) {
    ++heldTargets;
    texture.valid=true;
    view.valid=true;
}
static uint64_t endSeq=1;      // aurora.cpp's end_frame sequence (present log)
static int64_t note_present(uint64_t seq,uint64_t generation) {
    assert(seq==endSeq&&generation==7);
    return 123;
}
static int64_t presentNs=0;
static int64_t endNs=0;        // when end_frame() ran
static void note_present_latency(int64_t) {}
// Surface acquisition timing (aurora.cpp: note_acquire, the worker's timing
// record) is not under test.
static int64_t steady_ns() { return 0; }
static void note_acquire(int64_t, wgpu::SurfaceGetCurrentTextureStatus) {}
static int64_t g_workerAcquireStartNs=0,g_workerAcquireEndNs=0,g_workerPresentCallNs=0;
#include "subject.inc"
int main() {
    for(Status status:{Status::SuccessOptimal,Status::SuccessSuboptimal,Status::Timeout,
                       Status::Outdated,Status::Lost,Status::Error}) {
        for(bool success:{false,true}) {
            suppliedStatus=status;presentSuccess=success;g_surface.valid=true;
            acquired=presented=refreshes=released=completed=0;
            presentNs=0;
            g_hasPresentedFrame=false;
            present_frame();
            const bool usable=status==Status::SuccessOptimal||status==Status::SuccessSuboptimal;
            assert(acquired==1 && presented==int(usable));
            assert(completed==int(usable&&success));
            assert(presentNs==(usable&&success?123:0));
            assert(g_hasPresentedFrame==bool(usable&&success));
            assert(refreshes==int(status==Status::Outdated||(status==Status::SuccessSuboptimal&&success)));
            assert(released==int(status==Status::Lost||(usable&&!success)));
        }
    }
    suppliedStatus=Status::SuccessSuboptimal;presentSuccess=true;
    g_surface.valid=true;suppliedTexture=false;presented=refreshes=0;
    present_frame();assert(presented==0&&refreshes==1);
    window::presentable=false;g_surface.valid=true;acquired=presented=0;
    present_frame();assert(acquired==0&&presented==0);
    window::presentable=true;skipPresent=true;g_surface.valid=true;acquired=presented=0;
    present_frame();assert(acquired==0&&presented==0);

    suppliedStatus=Status::SuccessOptimal;suppliedTexture=true;skipPresent=false;
    gfx::output=gfx::recovery.open(0);
    gfx::output.rejected=true;
    g_hasPresentedFrame=true;released=0;presentNs=0;
    present_frame();
    assert(acquired==0&&presented==0&&released==0&&presentNs==0&&g_hasPresentedFrame);

    holdPresent=true;
    present_frame();
    assert(heldTargets==0&&!g_held[0].ready&&!g_held[1].ready&&acquired==0);
    gfx::output=gfx::recovery.open(0);
    present_frame();
    assert(heldTargets==1&&acquired==0);
    // The rejected frame passed through slot 0 without becoming ready; the frame
    // composed next waits in slot 1, ready, and is the oldest held frame.
    assert(!g_held[0].ready&&g_held[1].ready&&g_held[1].seq==endSeq&&g_held[1].timingGeneration==7);
    assert(g_heldWrite==0&&oldest_held_frame()==&g_held[1]);
    acquire_held_frame();
    assert(acquired==1);

    const auto pending=gfx::recovery.request();
    acquired=0;
    acquire_held_frame();
    assert(acquired==0);
    holdPresent=false;
    present_frame();
    assert(acquired==0&&presented==0&&gfx::recovery.pending()==pending);

    gfx::output=gfx::recovery.open(pending);
    presentSuccess=false;
    present_frame();
    assert(acquired==1&&presented==1&&gfx::recovery.pending()==pending&&!g_hasPresentedFrame);
    presentSuccess=true;
    g_surface.valid=true;
    present_frame();
    assert(acquired==2&&presented==2&&gfx::recovery.pending()==0&&g_hasPresentedFrame);
    puts("PASS: surface recovery, rejected and stale output, and successful raster acknowledgement");
}
