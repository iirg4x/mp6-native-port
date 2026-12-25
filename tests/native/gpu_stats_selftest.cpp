// The production non-Tracy implementation, with deterministic deferred queries.
#include <aurora/aurora.h>
#include <aurora/gpu_timing_snapshot.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>
namespace wgpu {
enum class FeatureName { TimestampQuery };
enum class QueryType { Timestamp };
enum class BufferUsage { QueryResolve=1,CopySrc=2,MapRead=4,CopyDst=8 };
inline BufferUsage operator|(BufferUsage a,BufferUsage b) { return BufferUsage(int(a)|int(b)); }
enum class MapMode { Read };
enum class CallbackMode { AllowSpontaneous };
enum class MapAsyncStatus { Success,Error };
using StringView=std::string_view;
struct QuerySetDescriptor { const char* label;QueryType type;uint32_t count; };
struct BufferDescriptor { const char* label;BufferUsage usage;uint64_t size; };
struct QuerySet { std::shared_ptr<std::vector<uint64_t>> data; explicit operator bool() const{return bool(data);} };
std::vector<std::function<void(MapAsyncStatus,StringView)>> callbacks;
struct Buffer {
    std::shared_ptr<std::vector<uint64_t>> data;
    explicit operator bool() const{return bool(data);}
    const void* GetConstMappedRange(uint64_t,uint64_t) { return data->data(); }
    void Unmap() {}
    void Destroy() {}
    template<class F> void MapAsync(MapMode,int,uint64_t,CallbackMode,F callback) {callbacks.push_back(callback);}
};
struct Device {
    bool supported=true;
    int allocations=0;
    bool HasFeature(FeatureName)const{return supported;}
    QuerySet CreateQuerySet(const QuerySetDescriptor* d) {++allocations;return {std::make_shared<std::vector<uint64_t>>(d->count)};}
    Buffer CreateBuffer(const BufferDescriptor* d) {++allocations;return {std::make_shared<std::vector<uint64_t>>(d->size/8)};}
};
struct CommandEncoder {
    void ResolveQuerySet(QuerySet q,int,uint32_t count,Buffer b,int)const {std::copy_n(q.data->begin(),count,b.data->begin());}
    void CopyBufferToBuffer(Buffer a,int,Buffer b,int,uint64_t size)const {std::copy_n(a.data->begin(),size/8,b.data->begin());}
};
struct PassTimestampWrites {QuerySet querySet;uint32_t beginningOfPassWriteIndex,endOfPassWriteIndex;};
}
namespace aurora::webgpu {
wgpu::Device g_device;
namespace gpu_prof {
class Zone {public:Zone(const wgpu::CommandEncoder&,std::string_view);~Zone();};
void frame_end(const wgpu::CommandEncoder&, uint64_t frameSeq = 0);
}
}
namespace aurora::gfx::raytracing {
struct GpuTiming {
    double accelerationNs, dispatchNs;
    uint32_t measuredRays, expectedRays;
};
GpuTiming take_gpu_timing(uint64_t seq) {
    if (seq == 12) return {2'000'000, 4'000'000, 1, 1};
    if (seq == 13) return {2'000'000, 4'000'000, 1, 2};
    return {};
}
}
#include "gpu_stats_subject.inc"
using namespace aurora::webgpu::gpu_prof;
static wgpu::CommandEncoder encoder;
// Readback slots in flight: the production ring depth, so the fixture follows it.
static constexpr size_t Depth = RingDepth;
static void pass(const char* name,uint64_t start,uint64_t end) {
    auto* writes=pass_writes(name);
    assert(writes);
    auto& q=*writes->querySet.data;
    q[writes->beginningOfPassWriteIndex]=start;
    q[writes->endOfPassWriteIndex]=end;
}
static void finish_callback(size_t i,bool success=true) {
    wgpu::callbacks.at(i)(success?wgpu::MapAsyncStatus::Success:wgpu::MapAsyncStatus::Error,{});
}
static void capture_stream() {
    AuroraGpuFrameTiming frames[4]{};
    AuroraGpuPassTimeline timeline{};
    AuroraGpuStats live{};
    uint32_t dropped = 0;
    aurora_gpu_stats_set_enabled(false);
    initialize();
    assert(aurora_gpu_capture_status() == AURORA_GPU_CAPTURE_DISABLED);
    aurora_gpu_capture_set_enabled(true);
    aurora_gpu_capture_set_pass_intervals(true);
    assert(aurora_gpu_capture_status() == AURORA_GPU_CAPTURE_COLLECTING);
    const size_t first = wgpu::callbacks.size();
    for (uint64_t seq = 10; seq < 10 + Depth; ++seq) {
        frame_begin(encoder);
        assert(capture_frame_active());
        pass("EFB", 10'000'000, 13'000'000);
        pass("AO", 12'000'000, 15'000'000);
        pass("EFB", 17'000'000, 18'000'000);
        pass("Quantized away", 18'000'000, 18'000'000);
        frame_end(encoder, seq);
        after_submit();
    }
    aurora_gpu_capture_set_pass_intervals(false); // submitted frames retain their recording mode
    frame_begin(encoder);
    assert(!capture_frame_active()); // every query slot busy
    frame_end(encoder, 10 + Depth);
    after_submit();
    assert(aurora_gpu_capture_drain(nullptr, 0, &dropped) == 0 && dropped == 1);
    finish_callback(first + 2);
    finish_callback(first + 3);
    frame_begin(encoder);
    aurora_gpu_stats_read(&live);
    assert(live.sampleCount == 0);
    assert(aurora_gpu_capture_status() == AURORA_GPU_CAPTURE_READY);
    assert(aurora_gpu_capture_drain_frame(frames, &timeline, &dropped) && dropped == 1);
    assert(aurora_gpu_capture_drain(frames + 1, 3, &dropped) == 1 && dropped == 1);
    assert(frames[0].frameSeq == 12 && frames[1].frameSeq == 13);
    assert(timeline.firstGpuNs == 10'000'000 && timeline.passCount == 4);
    assert(std::strcmp(timeline.passes[0].name, "EFB") == 0);
    assert(timeline.passes[0].offsetNs == 0 && timeline.passes[0].durationNs == 3'000'000);
    assert(std::strcmp(timeline.passes[1].name, "AO") == 0);
    assert(timeline.passes[1].offsetNs == 2'000'000 && timeline.passes[1].durationNs == 3'000'000);
    assert(std::strcmp(timeline.passes[2].name, "EFB") == 0);
    assert(timeline.passes[2].offsetNs == 7'000'000 && timeline.passes[2].durationNs == 1'000'000);
    assert(std::strcmp(timeline.passes[3].name, "Quantized away") == 0);
    assert(timeline.passes[3].offsetNs == 8'000'000 && timeline.passes[3].durationNs == 0);
    assert(frames[0].spanMs == 8 && frames[0].betweenMs == 2);
    assert(frames[0].rowCount == 2 && std::strcmp(frames[0].rows[0].name, "EFB") == 0);
    assert(frames[0].rows[0].ms == 4 && frames[0].rows[1].ms == 3);
    assert(frames[0].dxrAccelerationMs == 2 && frames[0].dxrDispatchMs == 4);
    assert(frames[0].dxrMeasured == 1 && frames[0].dxrExpected == 1);
    assert(frames[1].dxrMeasured == 1 && frames[1].dxrExpected == 2);
    assert(frames[1].dxrAccelerationMs == 0 && frames[1].dxrDispatchMs == 0);
    pass("Invalid", 20, 10);
    frame_end(encoder, 15);
    after_submit();
    finish_callback(first + Depth);
    after_submit();
    assert(aurora_gpu_capture_status() == AURORA_GPU_CAPTURE_FAILED);
    assert(aurora_gpu_capture_drain(frames, 4, &dropped) == 0 && dropped == 2);

    aurora_gpu_stats_set_enabled(true);
    aurora_gpu_capture_set_enabled(false);
    aurora_gpu_capture_set_enabled(true);
    finish_callback(first);
    finish_callback(first + 1, false); // both belong to a previous capture
    frame_begin(encoder);
    assert(aurora_gpu_capture_status() == AURORA_GPU_CAPTURE_COLLECTING);
    assert(aurora_gpu_capture_drain(frames, 4, &dropped) == 0 && dropped == 0);
    pass("EFB", 1'000'000, 2'000'000);
    frame_end(encoder, 16);
    after_submit();
    const size_t last = wgpu::callbacks.size() - 1;
    aurora_gpu_stats_set_enabled(false); // live toggle leaves capture and pending results available
    finish_callback(last);
    frame_begin(encoder);
    assert(aurora_gpu_capture_status() == AURORA_GPU_CAPTURE_READY);
    assert(aurora_gpu_capture_drain_frame(frames, &timeline, &dropped) && frames[0].frameSeq == 16);
    assert(timeline.passCount == 0 && timeline.firstGpuNs == 0);
    frame_end(encoder); // unsequenced internal submission never enters capture
    assert(aurora_gpu_capture_drain(frames, 4, &dropped) == 0 && dropped == 0);
    shutdown();
}
int main() {
    initialize();
    AuroraGpuStats out{};
    frame_begin(encoder);frame_end(encoder);after_submit();
    assert(!pass_writes("off") && aurora::webgpu::g_device.allocations==0);
    aurora_gpu_stats_set_enabled(true);
    for(size_t i=0;i<Depth;++i) {
        frame_begin(encoder);
        pass("GTAO",10'000'000,11'000'000);
        pass("Blur",13'000'000,15'000'000);
        pass("GTAO",15'000'000,17'000'000);
        frame_end(encoder);after_submit();
    }
    frame_begin(encoder);
    assert(!pass_writes("backpressure"));
    assert(wgpu::callbacks.size()==Depth); // no wait and no unbounded fifth buffer
    finish_callback(2); // out-of-order completion is safe
    frame_begin(encoder);
    aurora_gpu_stats_read(&out);
    assert(out.sampleCount==1 && out.status==2 && out.rowCount==2);
    assert(out.spanAverageMs==7 && out.betweenAverageMs==2);
    assert(std::strcmp(out.rows[0].name,"GTAO")==0 && out.rows[0].averageMs==3);
    assert(out.rows[1].averageMs==2 && out.droppedFrames==1);
    frame_end(encoder);
    aurora_gpu_stats_set_enabled(false);
    aurora_gpu_stats_set_enabled(true); // off/on before the next frame changes generation
    for(size_t i=0;i<Depth;++i) if(i!=2) finish_callback(i);
    frame_begin(encoder);aurora_gpu_stats_read(&out);
    assert(!out.sampleCount); // never publish pre-toggle samples
    pass("Invalid",20,10);frame_end(encoder);after_submit();
    finish_callback(Depth);
    frame_begin(encoder);aurora_gpu_stats_read(&out);
    assert(!out.sampleCount && out.droppedFrames==1);
    pass("Failed",10,20);frame_end(encoder);after_submit();finish_callback(Depth+1,false);
    frame_begin(encoder);aurora_gpu_stats_read(&out);
    assert(out.status==3 && out.droppedFrames==2);
    for(uint32_t i=0;i<MaxPasses;++i) pass("Capacity",10+i*2,11+i*2);
    assert(!pass_writes("overflow"));
    frame_end(encoder);after_submit();finish_callback(Depth+2);
    frame_begin(encoder);aurora_gpu_stats_read(&out);
    assert(!out.sampleCount && out.droppedFrames==3);
    pass("Pending on shutdown",10,20);frame_end(encoder);after_submit();
    shutdown();initialize();
    finish_callback(Depth+3); // touches only an old Completion object, not a reused slot
    frame_begin(encoder);aurora_gpu_stats_read(&out);
    assert(!out.sampleCount);
    frame_end(encoder);shutdown();
    capture_stream();
    aurora::webgpu::g_device.supported=false;
    initialize();frame_begin(encoder);aurora_gpu_stats_read(&out);
    assert(!out.status && !pass_writes("unsupported"));
    aurora_gpu_capture_set_enabled(true);
    assert(aurora_gpu_capture_status() == AURORA_GPU_CAPTURE_UNSUPPORTED);
    shutdown();
    puts("PASS: async queries, backpressure, aggregation, generations, invalid data, shutdown, unsupported");
}
