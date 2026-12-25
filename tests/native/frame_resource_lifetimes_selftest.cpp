#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#define ZoneScoped ((void)0)
#define CHECK(x, ...) assert(x)
#define ASSERT(x, ...) assert(x)
#define AURORA_ALIGN(x, a) (((x)+(a)-1)&~((a)-1))

template<class T> struct ArrayRef { const T* data; size_t size; };
static std::array<std::pair<const uint8_t*, size_t>, 2> writeOnlyPrefixes;
static void* checked_host_copy(void* target, const void* source, size_t length) {
    const auto address = reinterpret_cast<uintptr_t>(source);
    for (const auto& [prefix, size] : writeOnlyPrefixes) {
        const auto first = reinterpret_cast<uintptr_t>(prefix);
        assert(size == 0 || length == 0 || address >= first + size ||
               (address < first && length <= first - address));
    }
    return std::memcpy(target, source, length);
}
#include "buffer.inc"

namespace wgpu { struct Buffer; }
struct Handle {
    std::shared_ptr<int> value;
    Handle() = default;
    Handle(int id): value(std::make_shared<int>(id)) {}
    Handle(const wgpu::Buffer& buffer);
    operator bool() const { return bool(value); }
    int id() const { return value ? *value : 0; }
    bool operator==(const Handle& rhs) const { return value == rhs.value; }
    Handle CreateView() const { return *this; }
};
namespace wgpu {
using BindGroup = Handle;
using TextureView = Handle;
struct Buffer {
    std::shared_ptr<std::vector<uint8_t>> bytes;
    Handle handle; // identity when a Handle stands in for a buffer (uniform buffers)
    Buffer() = default;
    Buffer(std::shared_ptr<std::vector<uint8_t>> data): bytes(std::move(data)) {}
    Buffer(const Handle& stand_in): handle(stand_in) {}
    explicit operator bool() const { return bool(bytes); }
    size_t GetSize() const { return bytes->size(); }
};
enum class BufferUsage { Index=1, Storage=2, CopyDst=4, Uniform=8 };
BufferUsage operator|(BufferUsage left, BufferUsage right) {
    return static_cast<BufferUsage>(int(left) | int(right));
}
struct BufferDescriptor { const char* label; BufferUsage usage; uint64_t size; };
enum class StoreOp { Store, Discard };
enum TextureUsage { RenderAttachment=1, TextureBinding=2 };
struct Extent3D { uint32_t width=0,height=0,depthOrArrayLayers=1; };
struct TextureDescriptor { const char* label; int usage; Extent3D size; int format; };
struct BindGroupEntry {
    uint32_t binding=0; Handle buffer; uint64_t offset=0,size=0; Handle sampler,textureView;
};
struct BindGroupDescriptor {
    Handle layout; size_t entryCount; const BindGroupEntry* entries;
};
}
inline Handle::Handle(const wgpu::Buffer& buffer): value(buffer.handle.value) {}
using WGPUBindGroupDescriptor=wgpu::BindGroupDescriptor;
struct Device {
    int textures=0,bindings=0,buffers=0;
    Handle CreateTexture(const wgpu::TextureDescriptor*) { return Handle(++textures); }
    Handle CreateBindGroup(const wgpu::BindGroupDescriptor*) { return Handle(++bindings); }
    wgpu::Buffer CreateBuffer(const wgpu::BufferDescriptor* desc) {
        ++buffers;
        return {std::make_shared<std::vector<uint8_t>>(desc->size, 0xcd)};
    }
} g_device;
static wgpu::BindGroup create_static_bind_group(const wgpu::Buffer&) { return Handle(501); }
static std::array<wgpu::Buffer, 3> g_stagingBuffers;
struct FrameEncoder {
    unsigned stagingCopies = 0;
    void CopyBufferToBuffer(const wgpu::Buffer& source, size_t from, const wgpu::Buffer& target,
                            size_t to, size_t length) {
        assert((from | to | length) % 4 == 0);
        assert(from + length <= source.GetSize() && to + length <= target.GetSize());
        std::memcpy(target.bytes->data() + to, source.bytes->data() + from, length);
        ++stagingCopies;
    }
};
struct Viewport { float x=0,y=0,width=0,height=0,minDepth=0,maxDepth=1,left=0,top=0; };
struct ClipRect { int32_t x=0,y=0,width=0,height=0; };
enum class CommandType { SetViewport,SetScissor };
struct Command {
    struct Data { Viewport setViewport; ClipRect setScissor; } data;
    std::shared_ptr<int> ownershipProbe;
};
using CommandList=std::vector<Command>;
struct RenderPass {
    std::string label;
    Handle colorView,depthStencilView,copySourceTexture,copySourceView,copySourceDepthView;
    wgpu::Extent3D targetSize;
    uint32_t msaaSamples=1;
    std::array<float,4> clearColorValue{};
    float clearDepthValue=1;
    bool clearColor=false,clearDepth=false,hasDepth=false,hasStencil=false;
    bool depthReadOnly=false;
    bool colorSnapshotTarget=false, deferredOffscreen=false;
    Handle resolveTarget,resolveView;
    wgpu::StoreOp stencilStoreOp=wgpu::StoreOp::Store,colorStoreOp=wgpu::StoreOp::Store;
    CommandList commands;
};
struct TextureUpload { int serial=0; };
struct TextureCopy { int serial=0; };
struct EncoderTask { bool interop=false; };
struct StagingHighWater {
    uint32_t verts=0,uniforms=0,indices=0,storage=0,textureUpload=0;
    size_t textureUploadCount=0;
};
enum class FrameOpType { RenderPass,TextureCopy,EncoderTask };
struct FrameOp {
    FrameOpType type; uint32_t index;
    RenderPass* renderPass=nullptr; TextureCopy* textureCopy=nullptr; EncoderTask* encoderTask=nullptr;
    StagingHighWater highWater;
    std::vector<const TextureUpload*> textureUploads;
};
struct Range { uint32_t offset=0,size=0; };
static bool g_retainRecording=false;
struct { template<class... T> [[noreturn]] void fatal(T&&...) const { std::abort(); } } Log;
#include "frame_stream.inc"

struct FramePacket {
    std::deque<RenderPass> renderPasses;
    std::deque<TextureCopy> textureCopies;
    std::deque<EncoderTask> encoderTasks;
    std::vector<FrameOp> deferredOps;
    bool deferHidden = false; // a hidden frame's passes wait for its end (drop_hidden_tail); not under test
    uint32_t nextOpIndex=0;
    size_t capturedTextureUploads=0;
    std::vector<CommandList> recycledCommands;
    std::deque<TextureUpload> textureUploads;
    ByteBuffer textureUpload;
    FrameStream verts,uniforms,indices,storage;
    std::vector<std::shared_ptr<const void>> retainedFrameResources;
    FrameEncoder encoder;
    size_t stagingBuffer=0;
    uint64_t frameId=0;
};
std::array<FramePacket,3> g_framePackets;
size_t g_recordingFrameSlot=0;
auto& current_frame_packet() { return g_framePackets[g_recordingFrameSlot]; }
auto& current_render_passes() { return current_frame_packet().renderPasses; }
namespace render_worker {
std::vector<std::function<void()>> work;
std::vector<uint32_t> indices;
template<class F> void enqueue_encode_pass(uint64_t, uint32_t index,F&& fn) {
    indices.push_back(index); work.emplace_back(std::forward<F>(fn));
}
}
std::vector<int> uploaded;
void encode_op(FrameEncoder&,FramePacket&,const FrameOp& op) {
    for(auto* upload:op.textureUploads) uploaded.push_back(upload->serial);
}
constexpr uint32_t VertexStagingSize = 24, UniformStagingSize = 32;
constexpr uint32_t IndexBufferSize = 16, StorageBufferSize = 24;
#include "frame_ops.inc"

bool g_inOffscreen=false;
uint32_t g_currentRenderPass=0;
std::optional<RenderPass> g_suspendedEfbPass;
Viewport g_cachedViewport,g_suspendedEfbViewport;
ClipRect g_cachedScissor,g_suspendedEfbScissor;
namespace gx { constexpr bool UseReversedZ=false; }
namespace webgpu {
struct TextureWithSampler { Handle texture,view; wgpu::Extent3D size; int format=0; };
struct { int depthFormat=1; } g_graphicsConfig;
}
webgpu::TextureWithSampler g_offscreenColor,g_offscreenDepth,g_snapshotPassDepth;
struct Targets { webgpu::TextureWithSampler color,depth; } snapshot,legacy;
int legacyAllocations=0,snapshotAllocations=0,enqueued=0;
Targets& acquire_pass_snapshot(uint32_t w,uint32_t h,bool color,bool depth) {
    assert(color && !depth);
    if(!snapshot.color.texture || snapshot.color.size.width!=w || snapshot.color.size.height!=h) {
        snapshot.color={Handle(++snapshotAllocations),Handle(100),{w,h,1},1};
    }
    return snapshot;
}
Targets get_offscreen_textures(uint32_t w,uint32_t h) {
    if(!legacy.color.texture || legacy.color.size.width!=w || legacy.color.size.height!=h) {
        ++legacyAllocations;
        legacy.color={Handle(101),Handle(102),{w,h,1},1};
        legacy.depth={Handle(103),Handle(104),{w,h,1},1};
    }
    return legacy;
}
std::string pass_label(const char* text) { return text; }
void enqueue_pass(FramePacket&,size_t,uint32_t) { ++enqueued; }
void push_command(CommandType,const Command::Data&) {}
bool begin_shadow_candidate() { return false; }
#include "offscreen_target.inc"

static struct {
    bool valid=false;
    std::vector<int> ops,bindGroups;
    size_t startPass=0,startPassCount=0,startCommandCount=0;
    wgpu::Extent3D targetSize;
    uint32_t msaaSamples=1;
    bool materialPass=false;
    bool motion=false;
    bool motionPass=false;
    struct Array { const uint8_t* data; uint32_t size; uint32_t offset; };
    std::vector<Array> arrays;
    Viewport startViewport;
    ClipRect startScissor;
    StagingHighWater start;
    size_t textureCopies=0,encoderTasks=0,paletteConvs=0;
    int drawCalls=0,mergedDrawCalls=0;
} g_retained;
static decltype(g_retained)* g_retainedCur = &g_retained; // the current slot (one here)
static FramePacket* g_recordingFrame=nullptr;
static int g_drawCallCount=0,g_mergedDrawCallCount=0;
static bool g_retainTainted=false;
static std::array<ByteBuffer, 4> g_retainHost;
static size_t count_palette_convs(const FramePacket&) { return 0; }
namespace upscale { bool frame_motion() { return false; } }
static bool retained_motion_blocked() noexcept { return false; }
static bool retained_refuse(int) noexcept { return false; }
static bool recording_material_pass() { return false; }
static bool recording_motion_pass() { return false; }
#include "retained_streams.inc"

// Device/resource creation is mocked; production cache and expiry functions run unchanged.
// Hash keys include every semantic field consumed by these call sites.
uint64_t xxh3_hash(const WGPUBindGroupDescriptor& desc) {
    uint64_t key=desc.layout.id();
    auto mix=[&](uint64_t x){ key=(key^x)*1099511628211ull; };
    mix(desc.entryCount);
    for(size_t i=0;i<desc.entryCount;++i) {
        const auto& e=desc.entries[i];
        mix(e.binding);mix(e.buffer.id());mix(e.offset);mix(e.size);mix(e.sampler.id());mix(e.textureView.id());
    }
    return key;
}
std::atomic_uint32_t g_frameIndex{0};
std::mutex g_bindGroupCacheMutex;
struct CachedBindGroup { Handle bindGroup; uint32_t lastUsedFrame; };
std::unordered_map<uint64_t,CachedBindGroup> g_cachedBindGroups;
constexpr uint32_t BindGroupCacheSweepPeriod=16,BindGroupCacheRetainFrames=32;
#include "bindings.inc"
namespace gfx {
using ::cached_bind_group;
namespace render_worker { bool is_worker_thread() { return true; } }
}
struct ResampleUniformBlock { uint32_t samplerMode=0;float frameWidth=0,frameHeight=0;uint32_t postAaMode=0;float frameLeft=0,frameTop=0,rcasSharpness=0,bloomStrength=0,fxaaFlatSkip=0; };
ResampleUniformBlock g_lastResampleUniform;
bool g_hasResampleUniform=false;
int g_Resampler=0;
static uint32_t g_lastResampleModes=255;
// The A/B twin path stays inert here; the lifetimes under test are the normal path's.
static int g_resampleAb=0;
static wgpu::Buffer g_ResampleUniformBufferAb;
static bool fxaa_flat_skip_enabled() { return false; }
std::atomic_int g_PostAa{0};
Handle g_ResampleUniformBuffer(71),g_ResampleBindGroupLayout(72);
namespace wgpu {
enum class BackendType { D3D12, Vulkan };
enum class TextureFormat { BGRA8Unorm, RGBA8Unorm, RGBA16Float };
}
wgpu::BackendType g_backendType=wgpu::BackendType::D3D12;
struct { uint32_t vendorID=0x8086; } g_adapterInfo;
struct {
    Handle sampler=Handle(73),view=Handle(74);
    wgpu::TextureFormat format=wgpu::TextureFormat::BGRA8Unorm;
    struct { uint32_t width=2340,height=1080; } size;
} presentSource;
auto& present_source() { return presentSource; }
// No upscaler output stands in for the EFB in this fixture.
const void* g_presentOverride=nullptr;
bool g_presentRcas=false;
// Bloom off: the black stand-in is bound.
const Handle* g_presentBloom=nullptr;
namespace post { float bloom_strength() { return 0.f; } Handle blackView(75); const Handle& black_view() { return blackView; } }
auto& present_input() { return presentSource; }
uint32_t viewport_extent(float x) { return uint32_t(x); }
uint32_t sampler_mode(int x) { return x; }
uint32_t post_aa_mode(int x) { return x; }
struct Queue {
    int writes=0;
    void WriteBuffer(Handle,size_t,const void*,size_t) { ++writes; }
    void WriteBuffer(const wgpu::Buffer& buffer, size_t offset, const void* data, size_t length) {
        assert((offset | length) % 4 == 0 && offset + length <= buffer.GetSize());
        checked_host_copy(buffer.bytes->data() + offset, data, length);
    }
} g_queue;
#include "overflow.inc"
#include "present_bindings.inc"

void frame_tests() {
    auto& frame=g_framePackets[0];
    frame.frameId=42;
    for(int i=0;i<1000;++i) {
        frame.renderPasses.emplace_back();
        frame.textureUploads.push_back({i});
        frame.verts.prefix.append(uint8_t(i));
        auto op=capture_frame_op(frame,FrameOpType::RenderPass,i);
        assert(op.textureUploads.size()==1 && op.highWater.textureUploadCount==size_t(i+1));
        assert(op.highWater.verts==uint32_t(i+1));
        enqueue_op(frame,0,std::move(op));
    }
    frame.textureCopies.emplace_back();
    frame.encoderTasks.emplace_back();
    auto copy=capture_frame_op(frame,FrameOpType::TextureCopy,0);
    auto task=capture_frame_op(frame,FrameOpType::EncoderTask,0);
    assert(copy.textureCopy==&frame.textureCopies.front() && copy.textureUploads.empty());
    assert(task.encoderTask==&frame.encoderTasks.front() && task.textureUploads.empty());
    for(auto& fn:render_worker::work) fn();
    render_worker::work.clear();
    assert(uploaded.size()==1000);
    for(int i=0;i<1000;++i) assert(uploaded[i]==i && render_worker::indices[i]==uint32_t(i));
    // The first native GPU task must wait for staging to unmap. Keep later
    // operations in order behind it and retain their captured upload slices.
    frame.encoderTasks.front().interop = true;
    enqueue_op(frame, 0, std::move(task));
    frame.textureUploads.push_back({1000});
    enqueue_op(frame, 0, capture_frame_op(frame, FrameOpType::TextureCopy, 0));
    assert(render_worker::work.empty() && frame.deferredOps.size() == 2);
    assert(frame.deferredOps[0].encoderTask == &frame.encoderTasks.front());
    assert(frame.deferredOps[1].textureCopy == &frame.textureCopies.front());
    for (const auto& op : frame.deferredOps) encode_op(frame.encoder, frame, op);
    assert(uploaded.size() == 1001 && uploaded.back() == 1000);
    // Vectors may retain capacity, never command ownership/content from the old frame.
    auto probe=std::make_shared<int>(11);
    std::weak_ptr<int> weak=probe;
    for(auto& pass:frame.renderPasses) { pass.commands.reserve(64); pass.commands.push_back({{},probe}); }
    frame.renderPasses.front().commands.reserve(4*1024*1024/sizeof(Command));
    auto resource=std::make_shared<int>(12);
    std::weak_ptr<int> resourceWeak=resource;
    frame.retainedFrameResources.reserve(16);
    const auto resourceCapacity=frame.retainedFrameResources.capacity();
    frame.retainedFrameResources.push_back(resource);
    resource.reset();
    assert(!resourceWeak.expired());
    probe.reset();
    recycle_frame_packet(frame);
    assert(weak.expired() && frame.renderPasses.empty() && frame.textureUploads.empty());
    assert(resourceWeak.expired() && frame.retainedFrameResources.empty());
    assert(frame.retainedFrameResources.capacity()==resourceCapacity);
    assert(frame.nextOpIndex==0 && frame.capturedTextureUploads==0);
    assert(frame.deferredOps.empty());
    assert(frame.recycledCommands.size()<=32 && !frame.recycledCommands.empty());
    size_t retained=0;
    for(auto& list:frame.recycledCommands) { assert(list.empty()); retained+=list.capacity()*sizeof(Command); }
    assert(retained<=2*1024*1024);
    for(int i=0;i<1000;++i) {
        frame.renderPasses.emplace_back();
        auto& commands=frame.renderPasses.back().commands;
        commands=std::move(frame.recycledCommands.back());frame.recycledCommands.pop_back();
        const auto capacity=commands.capacity();
        commands.push_back({});
        assert(commands.capacity()==capacity);
        recycle_frame_packet(frame);
    }
    for (auto [stream, capacity] : {std::pair{&frame.verts, VertexStagingSize},
                                   std::pair{&frame.uniforms, UniformStagingSize},
                                   std::pair{&frame.indices, IndexBufferSize},
                                   std::pair{&frame.storage, StorageBufferSize}}) {
        frame.renderPasses.emplace_back();
        stream->prefix.append_zeroes(capacity);
        enqueue_op(frame, 0, capture_frame_op(frame, FrameOpType::RenderPass, 0));
        assert(render_worker::work.size() == 1 && frame.deferredOps.empty());
        const uint8_t byte = 1;
        append_frame_stream(*stream, &byte, 1, 0, capacity);
        frame.renderPasses.emplace_back();
        enqueue_op(frame, 0, capture_frame_op(frame, FrameOpType::RenderPass, 1));
        frame.textureCopies.emplace_back();
        enqueue_op(frame, 0, capture_frame_op(frame, FrameOpType::TextureCopy, 0));
        assert(render_worker::work.size() == 1 && frame.deferredOps.size() == 2);
        assert(frame.deferredOps[0].renderPass == &frame.renderPasses.back());
        assert(frame.deferredOps[1].textureCopy == &frame.textureCopies.front());
        render_worker::work.front()();
        render_worker::work.clear();
        recycle_frame_packet(frame);
    }
}
void overflow_stream_tests() {
    auto& frame = current_frame_packet();
    auto mapped = std::make_shared<std::vector<uint8_t>>(IndexBufferSize + StorageBufferSize, 0xcd);
    auto* indices = mapped->data();
    auto* storage = indices + IndexBufferSize;
    frame.indices.prefix = ByteBuffer(indices, IndexBufferSize);
    frame.storage.prefix = ByteBuffer(storage, StorageBufferSize);

    std::vector<uint8_t> expectedIndices(13, 0x18), expectedStorage(22, 0x29);
    append_frame_stream(frame.indices, expectedIndices.data(), expectedIndices.size(), 0, IndexBufferSize);
    append_frame_stream(frame.storage, expectedStorage.data(), expectedStorage.size(), 0, StorageBufferSize);
    writeOnlyPrefixes = {{{indices, IndexBufferSize}, {storage, StorageBufferSize}}};
    const uint8_t earlierStorage[] = {0xa0, 0xa1, 0xa2};
    const auto preceding = append_frame_stream(frame.storage, earlierStorage, sizeof(earlierStorage),
                                               0, StorageBufferSize);
    assert(preceding.offset == 22 && preceding.size == 3);

    // Retained recording starts after a spilled range and continues at absolute offsets.
    frame.renderPasses.emplace_back();
    g_recordingFrame = &frame;
    g_currentRenderPass = 0;
    assert(retained_begin_record());
    assert(g_retained.start.indices == 13 && g_retained.start.storage == 25);
    const auto direct = reserve_frame_stream(frame.indices, 6, 2, IndexBufferSize);
    assert(direct.range.offset == 14 && direct.range.size == 6 && direct.data == frame.indices.prefix.data() + 14);
    const uint8_t indexPayload[] = {9, 8, 7, 6, 5, 4};
    std::memcpy(direct.data, indexPayload, sizeof(indexPayload));
    const uint8_t storagePayload[] = {0x61, 0x62, 0x63};
    const auto appended = append_frame_stream(frame.storage, storagePayload, sizeof(storagePayload),
                                              4, StorageBufferSize);
    assert(appended.offset == 28 && appended.size == 3 && frame.storage.tail.size() == 3);
    const auto end = current_high_water(frame);
    assert(end.indices == 20 && end.storage == 31);
    g_retainRecording = false;
    retained_restore_buffers(frame);
    assert(current_high_water(frame).indices == end.indices && current_high_water(frame).storage == end.storage);
    assert(frame.indices.prefix.data() == indices && frame.storage.prefix.data() == storage);
    assert(frame.indices.prefix.size() == 13 && frame.storage.prefix.size() == 22);
    assert(frame.indices.tail.size() == 7 && frame.storage.tail.size() == 9);
    std::vector<uint8_t> retained;
    copy_region(retained, g_retainHost[2], g_retained.start.indices, end.indices);
    assert((retained == std::vector<uint8_t>{0, 9, 8, 7, 6, 5, 4}));
    copy_region(retained, g_retainHost[3], g_retained.start.storage, end.storage);
    assert((retained == std::vector<uint8_t>{0, 0, 0, 0x61, 0x62, 0x63}));

    // Real overlap preparation and upload must reassemble both GPU streams.
    // Only the encoder's staging blit is allowed to read the mapped prefix.
    const auto indexPrefix = prepare_frame_overflow(frame.indices);
    const auto storagePrefix = prepare_frame_overflow(frame.storage);
    assert(indexPrefix == 16 && storagePrefix == 24);
    g_stagingBuffers[0] = {mapped};
    OverflowBuffer indexOverflow, storageOverflow;
    upload_frame_overflow(frame, frame.indices, indexOverflow, 0, indexPrefix, 64,
                          wgpu::BufferUsage::Index, "index");
    upload_frame_overflow(frame, frame.storage, storageOverflow, IndexBufferSize, storagePrefix, 64,
                          wgpu::BufferUsage::Storage, "storage");
    assert(frame.encoder.stagingCopies == 2 && g_device.buffers == 2);
    assert(!indexOverflow.bindGroup && storageOverflow.bindGroup);
    expectedIndices.insert(expectedIndices.end(), {0, 9, 8, 7, 6, 5, 4});
    expectedStorage.insert(expectedStorage.end(), {0xa0, 0xa1, 0xa2, 0, 0, 0, 0x61, 0x62, 0x63, 0});
    assert(std::equal(expectedIndices.begin(), expectedIndices.end(), indexOverflow.buffer.bytes->begin()));
    assert(std::equal(expectedStorage.begin(), expectedStorage.end(), storageOverflow.buffer.bytes->begin()));
    assert((*indexOverflow.buffer.bytes)[expectedIndices.size()] == 0xcd);
    const auto firstOverflow = indexOverflow.buffer.bytes;
    frame.frameId = 43;
    upload_frame_overflow(frame, frame.indices, indexOverflow, 0, indexPrefix, 64,
                          wgpu::BufferUsage::Index, "index");
    assert(indexOverflow.buffer.bytes == firstOverflow && g_device.buffers == 2);
    assert(indexOverflow.lastFrame == 43 && frame.encoder.stagingCopies == 3);
    FrameStream ordinary;
    append_frame_stream(ordinary, indexPayload, sizeof(indexPayload), 0, IndexBufferSize);
    assert(prepare_frame_overflow(ordinary) == 0 && ordinary.prefix.size() == sizeof(indexPayload));

    writeOnlyPrefixes = {};
    g_stagingBuffers[0] = {};
    g_recordingFrame = nullptr;
    recycle_frame_packet(frame);
}
void shared_buffer_tail_tests() {
    auto& frame = current_frame_packet();
    // A tail can start at any byte. A short uniform payload may fit in
    // staging even though the original capacity reservation did not.
    for (unsigned used : {0u, 13u, 14u, 15u, 16u, UniformStagingSize}) {
        for (unsigned count : {1u, 2u, 7u, 23u, 80u}) {
            for (unsigned copied : {0u, used/2, used}) {
                constexpr unsigned base = 16;
                auto mapped = std::make_shared<std::vector<uint8_t>>(base + UniformStagingSize, 0xcd);
                auto* prefix = mapped->data() + base;
                auto& stream = frame.uniforms;
                g_stagingBuffers[0] = {mapped};
                stream.prefix = ByteBuffer(prefix, UniformStagingSize);
                std::vector<uint8_t> expected(used, 0x12);
                append_frame_stream(stream, expected.data(), used, 0, UniformStagingSize);
                writeOnlyPrefixes[0] = {prefix, UniformStagingSize};
                auto& tail = frame_stream_target(stream, used, 128, UniformStagingSize);
                assert(&tail == &stream.tail);
                std::memset(tail.append_uninitialized(count), 0x34, count);
                expected.insert(expected.end(), count, 0x34);
                assert(frame_stream_data(stream,used,count)==stream.tail.data());
                if (used) {
                    assert(frame_stream_data(stream,0,used)==prefix);
                    assert(!frame_stream_data(stream,used-1,2));
                }
                assert(!frame_stream_data(stream,used+count,1));
                uint8_t last = 0x56;
                auto range = append_frame_stream(stream, &last, 1, 0, UniformStagingSize);
                assert(range.offset == expected.size() && stream.prefix.size() == used);
                expected.push_back(last);
                assert(current_high_water(frame).uniforms == expected.size());
                auto target = std::make_shared<std::vector<uint8_t>>(128, 0xcd);
                // The already encoded copy is executed after overlap preparation.
                auto covered = prepare_frame_overflow(stream);
                if (copied) std::memcpy(target->data(), prefix, AURORA_ALIGN(copied,4));
                upload_frame_tail(frame, stream, wgpu::Buffer{target}, base, covered, copied);
                assert(std::equal(expected.begin(),expected.end(),target->begin()));
                assert((*target)[AURORA_ALIGN(expected.size(),4)] == 0xcd);
                assert(g_device.buffers == 2);
                writeOnlyPrefixes = {};
                g_stagingBuffers[0] = {};
                recycle_frame_packet(frame);
            }
        }
    }
}
void target_tests() {
    auto prepare=[] {
        current_render_passes().clear();current_render_passes().emplace_back();
        g_currentRenderPass=0;g_inOffscreen=false;g_suspendedEfbPass.reset();
    };
    for(int i=0;i<1000;++i) {
        prepare();begin_offscreen_target(2048,2048,false);
        assert(!current_render_passes().back().colorSnapshotTarget);
        prepare();begin_offscreen_target(2340,1080,true);
        assert(current_render_passes().back().colorSnapshotTarget);
        assert(current_render_passes().back().copySourceView==snapshot.color.view);
    }
    assert(legacyAllocations==1 && snapshotAllocations==1 && g_device.textures==1);
    prepare();begin_offscreen_target(1920,1080,true);
    assert(g_device.textures==2 && snapshotAllocations==2 && legacyAllocations==1);
    ++webgpu::g_graphicsConfig.depthFormat;
    prepare();begin_offscreen_target(1920,1080,true);assert(g_device.textures==3);
    // Borrowed coverage does not allocate or clear private depth, even after
    // resize/format changes. Each queued pass retains its own attachment view.
    for(int i=0;i<50;++i) {
        prepare();
        Handle depth(700+i);
        begin_offscreen_target(511+i,257,true,depth);
        const auto& pass=current_render_passes().back();
        assert(pass.depthReadOnly && !pass.clearDepth && pass.clearColor);
        assert(pass.depthStencilView==depth && pass.copySourceDepthView==depth);
        assert(pass.msaaSamples==1 && pass.hasDepth && pass.colorSnapshotTarget);
        depth={};
        assert(pass.depthStencilView.id()==700+i && g_device.textures==3);
        assert(!g_offscreenDepth.view);
    }
    prepare();begin_offscreen_target(511,257,true);
    assert(!current_render_passes().back().depthReadOnly && current_render_passes().back().clearDepth);
    assert(g_device.textures==4);
    for(int finalUse=0;finalUse<2;++finalUse) for(int resolve=0;resolve<2;++resolve) {
        prepare();auto& pass=current_render_passes().back();pass.hasStencil=true;
        if(resolve)pass.resolveView=Handle(7);
        end_color_pass(finalUse);
        assert(pass.stencilStoreOp==(finalUse?wgpu::StoreOp::Discard:wgpu::StoreOp::Store));
        assert(pass.colorStoreOp==((finalUse&&resolve)?wgpu::StoreOp::Discard:wgpu::StoreOp::Store));
        assert(g_currentRenderPass==UINT32_MAX);
    }
    const int count=enqueued;end_color_pass(true);assert(enqueued==count);
}
void binding_tests() {
    wgpu::BindGroupEntry entry{.binding=0,.buffer=Handle(8),.size=16};
    wgpu::BindGroupDescriptor desc{Handle(5),1,&entry};
    auto first=cached_bind_group(desc);
    for(int i=0;i<1000;++i) assert(cached_bind_group(desc)==first);
    assert(g_device.bindings==1);
    entry.offset=256;assert(!(cached_bind_group(desc)==first));
    entry.size=32;cached_bind_group(desc);
    entry.textureView=Handle(10);cached_bind_group(desc);
    assert(g_device.bindings==4);
    g_frameIndex=32;expire_cached_bind_groups();assert(g_cachedBindGroups.size()==4);
    g_frameIndex=48;expire_cached_bind_groups();assert(g_cachedBindGroups.empty());
    assert(first.id()==1); // callers retain ownership after expiry/reset
    g_frameIndex=UINT32_MAX-15;cached_bind_group(desc);
    g_frameIndex=16;expire_cached_bind_groups();assert(!g_cachedBindGroups.empty());
    g_frameIndex=32;expire_cached_bind_groups();assert(g_cachedBindGroups.empty());
    Viewport viewport{0,0,2340,1080,0,1};
    const auto initial=resample_present_bind_group(viewport,false);
    assert(g_lastResampleModes==0);
    for(int i=0;i<1000;++i) assert(resample_present_bind_group(viewport,false)==initial);
    assert(g_queue.writes==1);
    ++g_Resampler;resample_present_bind_group(viewport,false);
    assert(g_lastResampleModes==1);
    ++g_PostAa;resample_present_bind_group(viewport,false);
    assert(g_lastResampleModes==3);
    viewport.width=1920;resample_present_bind_group(viewport,false);
    viewport.height=720;resample_present_bind_group(viewport,false);
    assert(g_queue.writes==5);
    presentSource.view=Handle(81);
    assert(!(resample_present_bind_group(viewport,false)==initial) && g_queue.writes==5);
    g_hasResampleUniform=false;g_ResampleUniformBuffer=Handle(82);
    resample_present_bind_group(viewport,false);assert(g_queue.writes==6);
    // Drawn into the surface, the letterbox offset is part of the uniform.
    viewport.left=6;resample_present_bind_group(viewport,false);assert(g_queue.writes==6);
    resample_present_bind_group(viewport,true);assert(g_queue.writes==7);
    resample_present_bind_group(viewport,true);assert(g_queue.writes==7);
    resample_present_bind_group(viewport,false);assert(g_queue.writes==8);

    // A different shader can use the same bind group and uniforms. Verify
    // that mode selection follows the current frame even on a cache hit.
    g_adapterInfo.vendorID=0x10de;
    resample_present_bind_group(viewport,false);assert(g_lastResampleModes==3);
    presentSource.size={1920,720};
    resample_present_bind_group(viewport,false);assert(g_lastResampleModes==6 && g_queue.writes==8);
    presentSource.format=wgpu::TextureFormat::RGBA16Float;
    resample_present_bind_group(viewport,false);assert(g_lastResampleModes==3);
    presentSource.format=wgpu::TextureFormat::RGBA8Unorm;
    resample_present_bind_group(viewport,true);assert(g_lastResampleModes==6);
    viewport.left=6.5f;
    resample_present_bind_group(viewport,true);assert(g_lastResampleModes==3);
    g_backendType=wgpu::BackendType::Vulkan;
    resample_present_bind_group(viewport,false);assert(g_lastResampleModes==3);
    g_backendType=wgpu::BackendType::D3D12;
    presentSource.size.width=4097;viewport.width=4097;
    resample_present_bind_group(viewport,false);assert(g_lastResampleModes==3);
}

// Compile the production bloom setup and pass loop above a small recording device.
namespace bloom_test {
namespace wgpu {
enum BufferUsage { Uniform };
enum TextureUsage { RenderAttachment=1, TextureBinding=2 };
struct Size { unsigned width, height, layers; };
struct BufferDescriptor { const char *label; unsigned usage; size_t size; bool mappedAtCreation; };
struct TextureDescriptor { const char *label; unsigned usage; Size size; int format; };
struct TextureView { int id; Size size; explicit operator bool() const {return id != 0;} };
struct Texture { TextureView view; TextureView CreateView() const {return view;} };
struct BindGroup { TextureView view; int generation; };
struct CommandEncoder {};
struct Buffer {
    bool mapped;
    std::vector<uint8_t> bytes;
    explicit operator bool() const {return !bytes.empty();}
    uint8_t *GetMappedRange(size_t offset, size_t length) {
        assert(mapped && offset==0 && bytes.size()==length);
        return bytes.data();
    }
    void Unmap() {assert(mapped); mapped=false;}
};
}
int generation, created, passes, binds, strength, g_prefilter, g_down=2, g_up=3;
bool compact, legacy, g_legacy, fail;
struct {
    wgpu::Buffer CreateBuffer(const wgpu::BufferDescriptor *d) {
        assert(d->mappedAtCreation);
        if (fail) return {};
        ++generation;
        return {true, std::vector<uint8_t>(d->size)};
    }
    wgpu::Texture CreateTexture(const wgpu::TextureDescriptor *d) {
        assert(d->format==legacy);
        return {{++created, d->size}};
    }
} g_device;
struct TextureWithSampler { wgpu::TextureView view; wgpu::Size size; };
int bloom_level() {return strength;}
int level_format() {return g_legacy;}
bool compact_chain() {return compact;}
bool legacy_chain() {return g_legacy;}
bool wanted_legacy() {return legacy;}
void create_pipelines() {g_prefilter=1;}
#include "bloom_resources.inc"
wgpu::BindGroup bind(const wgpu::TextureView &view, bool rotating) {
    assert(!g_uniforms.mapped && rotating==(view.id<0));
    ++binds;
    return {view,generation};
}
void run_pass(const wgpu::CommandEncoder&, const Level &dst, int pipeline, const wgpu::BindGroup &input,
              unsigned slot, bool load, const char*) {
    assert(input.generation==generation && !g_uniforms.mapped);
    Params p;
    assert(slot*UniformStride+sizeof(p)<=g_uniforms.bytes.size());
    std::memcpy(&p, g_uniforms.bytes.data()+slot*UniformStride, sizeof(p));
    assert(p.pad[0]==1.f/dst.view.size.width && p.pad[1]==1.f/dst.view.size.height);
    assert(p.scale==(legacy?1.f:0.5f));
    assert(load==(pipeline==g_up));
    if (!passes) {
        assert(pipeline==g_prefilter && input.view.id==-1);
        assert(p.threshold==(strength==2?0.72f:0.82f) && p.knee==(strength==2?0.2f:0.12f));
    } else {
        const auto *prev=pipeline==g_up ? &dst+1 : &dst-1;
        assert(input.view.id==prev->view.id);
    }
    ++passes;
}
#include "bloom_passes.inc"
void test() {
    TextureWithSampler src{{-1,{}},{1921,1081,1}};
    auto render=[&](int level, unsigned n, bool rebuild) {
        int before=binds, old=generation;
        passes=0; strength=level;
        const auto *result=bloom({},src);
        assert(g_levelCount==n && (result!=nullptr)==(n>0));
        assert(generation-old==int(rebuild));
        assert(binds-before==int((rebuild?n:0)+(n?1:0)) && passes==int(n?2*n-1:0));
        if (!n) assert(!g_uniforms && !g_levels[0].view);
    };
    render(0,0,false);
    render(1,6,true);
    for(int i=0;i<100;++i) render(1+i%2,6,false);
    legacy=true;
    render(2,6,true);
    src.size={17,15,1};
    render(1,2,true);
    render(0,0,false);
    compact=true;
    src.size={2340,1080,1};
    fail=true;
    render(2,0,false);
    fail=false;
    render(2,4,true);
    render(1,4,false);
    render(0,0,false);
}
}
// A page stays mapped while the producer appends rows. Uploads must
// still own the same ranges after the page is sealed or replaced.
namespace upload_test {
namespace wgpu {
enum BufferUsage { MapWrite=1, CopySrc=2 };
struct BufferDescriptor { const char* label; unsigned usage; uint64_t size; bool mappedAtCreation; };
struct TexelCopyBufferLayout { uint64_t offset; uint32_t bytesPerRow, rowsPerImage; };
struct TexelCopyTextureInfo { unsigned id; };
struct Extent3D { uint32_t width, height; };
struct Storage { std::vector<uint8_t> bytes; bool mapped = true; };
struct Buffer {
    std::shared_ptr<Storage> storage;
    explicit operator bool() const { return bool(storage); }
    void* GetMappedRange(uint64_t offset, uint64_t size) {
        assert(storage->mapped && offset == 0 && size == storage->bytes.size());
        return storage->bytes.data();
    }
    void Unmap() { assert(storage->mapped); storage->mapped = false; }
};
}
static struct {
    unsigned allocations = 0;
    wgpu::Buffer CreateBuffer(const wgpu::BufferDescriptor* desc) {
        assert(desc->mappedAtCreation && desc->usage == (wgpu::MapWrite | wgpu::CopySrc));
        ++allocations;
        auto storage = std::make_shared<wgpu::Storage>();
        storage->bytes.resize(desc->size, 0xcd);
        return {std::move(storage)};
    }
} g_device;
#include "upload_page.inc"

struct TestFrame { std::deque<TextureUpload> textureUploads; };
static TestFrame* g_recordingFrame;
static std::mutex g_unframedUploadsMutex;
static std::vector<TextureUpload> g_unframedUploads;
static uint32_t g_currentRenderPass = UINT32_MAX;
struct TestPass { bool sealed = false; };
static std::array<TestPass, 1> passes;
static auto& current_render_passes() { return passes; }
static auto& current_frame_packet() { assert(g_recordingFrame); return *g_recordingFrame; }
static struct {
    unsigned writes = 0;
    const uint8_t* expected = nullptr;
    void WriteTexture(const wgpu::TexelCopyTextureInfo* dst, const uint8_t* bytes, size_t length,
                      const wgpu::TexelCopyBufferLayout* layout, const wgpu::Extent3D* size) {
        assert(dst->id == 8 && size->width == 32 && size->height == 32);
        assert(!layout->offset && layout->bytesPerRow == 128 && layout->rowsPerImage == 32);
        assert(expected == bytes && length == 4096);
        for (size_t i = 0; i < length; ++i) assert(bytes[i] == static_cast<uint8_t>(i));
        ++writes;
    }
} g_queue;
#include "packed_upload.inc"

void test_packed(bool prefetch) {
    TestFrame frame;
    g_recordingFrame = prefetch ? nullptr : &frame;
    g_currentRenderPass = prefetch ? UINT32_MAX : 0;
    const unsigned before = g_queue.writes;
    {
        ByteBuffer pixels{4096};
        for (size_t i = 0; i < pixels.size(); ++i) pixels.data()[i] = static_cast<uint8_t>(i);
        g_queue.expected = pixels.data();
        TextureUpload upload{{0,128,32}, {8}, {32,32}};
        upload.packed = std::move(pixels);
        queue_texture_upload(std::move(upload));
        assert(upload.packed.empty() && pixels.empty() && g_queue.writes == before);
    }
    assert(g_unframedUploads.size() == (prefetch ? 1u : 0u));
    for (auto& upload : g_unframedUploads) frame.textureUploads.emplace_back(std::move(upload));
    g_unframedUploads.clear();
    g_recordingFrame = nullptr;
    g_currentRenderPass = UINT32_MAX;
    assert(frame.textureUploads.size() == 1 && g_queue.writes == before);
    assert(write_packed_texture(frame.textureUploads.front()));
    assert(!write_packed_texture(TextureUpload{{0,256,32}, {9}, {32,32}}));
    assert(g_queue.writes == before + 1);
}

void test() {
    test_packed(true);
    test_packed(false);
    TextureUploadPage page;
    const uint8_t narrow[] = {5, 6, 7, 8, 9, 10};
    auto a = page.stage(narrow, 3, 2, {1}, {3, 2});
    const auto first = a.buffer.storage;
    assert(first->mapped && a.layout.offset == 0 && a.tex.id == 1);
    std::vector<uint8_t> packed(512, 0x4a);
    auto b = page.stage(packed.data(), 256, 2, {2}, {256, 2});
    assert(first == b.buffer.storage && b.layout.offset == 512 && b.layout.rowsPerImage == 2);
    const auto rows = TextureUploadPage::PageSize / 256;
    std::vector<uint8_t> large(256 * (rows + 1), 0x5e);
    auto c = page.stage(large.data(), 256, rows - 3, {3}, {256, rows - 3});
    assert(!first->mapped && c.buffer.storage->mapped && c.layout.offset == 0);
    assert(g_device.allocations == 2 && c.buffer.storage != first);
    assert(!std::memcmp(first->bytes.data(), narrow, 3) && first->bytes[3] == 0xcd);
    assert(!std::memcmp(first->bytes.data() + 256, narrow + 3, 3) && first->bytes[259] == 0xcd);
    assert(!std::memcmp(first->bytes.data() + b.layout.offset, packed.data(), packed.size()));
    auto d = page.stage(large.data(), 256, 3, {4}, {256, 3});
    assert(d.buffer.storage == c.buffer.storage && !d.buffer.storage->mapped);
    assert(!page.buffer && !page.data && !page.used);
    auto e = page.stage(large.data(), 256, rows + 1, {5}, {256, rows + 1});
    assert(!e.buffer.storage->mapped && e.buffer.storage->bytes == large);
    auto f = page.stage(narrow, 3, 2, {6}, {3, 2});
    assert(f.buffer.storage->mapped && f.layout.offset == 0);
    page.seal();
    page.seal();
    assert(!f.buffer.storage->mapped && g_device.allocations == 4);
}
}
int main() {
    upload_test::test();
    bloom_test::test();
    frame_tests();overflow_stream_tests();shared_buffer_tail_tests();target_tests();binding_tests();
    puts("PASS: upload deltas/order, native overflow, bounded command reuse, target separation, final stores, binding ownership/expiry, uniform reuse");
}
