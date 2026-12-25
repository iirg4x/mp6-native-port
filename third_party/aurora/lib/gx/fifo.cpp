#include "fifo.hpp"
#include "command_processor.hpp"
#include "gx.hpp" // aurora_gx_export_vtx_layout (drain-capture consumers seed their walker from live vtx state)
#include "../internal.hpp"
#include "../gfx/common.hpp" // skip_hidden_tail_decode

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace aurora::gx::fifo {
static Module Log("aurora::gx::fifo");

// Drain-capture sink (aurora_gx_set_drain_capture below): when set, every
// drained chunk is handed to the sink -- exact bytes, exact chunk framing --
// immediately BEFORE it is processed. Lets an application retain a frame's
// full command stream (all chunks) and replay it later via
// aurora_gx_submit_raw. Null (the default) keeps drain() bit-identical to
// its prior behavior.
static void (*sDrainCaptureFn)(const void* data, uint32_t size, void* user) = nullptr;
static void* sDrainCaptureUser = nullptr;

namespace detail {
uint8_t* sBufferData = nullptr;
uint32_t sBufferSize = 0;
uint32_t sBufferCapacity = 0;
bool sInDisplayList = false;
uint8_t* sDlBuffer = nullptr;
uint32_t sDlSize = 0;
uint32_t sDlWritePos = 0;
} // namespace detail

static uint32_t sPendingReadEnd = 0; // see note_read()

void init() {
  constexpr uint32_t initialCapacity = 64 * 1024;
  free(detail::sBufferData);
  detail::sBufferData = static_cast<uint8_t*>(malloc(initialCapacity));
  detail::sBufferSize = 0;
  sPendingReadEnd = 0;
  detail::sBufferCapacity = initialCapacity;
  detail::sInDisplayList = false;
  detail::sDlBuffer = nullptr;
  detail::sDlSize = 0;
  detail::sDlWritePos = 0;
}

void write_data_grow(const void* data, uint32_t length) {
  uint32_t needed = detail::sBufferSize + length;
  uint32_t newCap = std::max(detail::sBufferCapacity * 2, needed);
  detail::sBufferData = static_cast<uint8_t*>(realloc(detail::sBufferData, newCap));
  std::memcpy(detail::sBufferData + detail::sBufferSize, data, length);
  detail::sBufferSize = needed;
  detail::sBufferCapacity = newCap;
}

void patch_u32(const uint32_t offset, const uint32_t val) {
  ASSERT(!detail::sInDisplayList && offset + sizeof(uint32_t) <= detail::sBufferSize,
         "fifo::patch_u32: invalid patch offset {} (buffer size {})", offset, detail::sBufferSize);
  const auto out = bswap(val);
  std::memcpy(detail::sBufferData + offset, &out, sizeof(out));
}

void begin_display_list(uint8_t* buf, uint32_t size) {
  detail::sInDisplayList = true;
  detail::sDlBuffer = buf;
  detail::sDlSize = size;
  detail::sDlWritePos = 0;
}

uint32_t end_display_list() {
  detail::sInDisplayList = false;
  uint32_t bytesWritten = detail::sDlWritePos;
  uint32_t padded = (bytesWritten + 31) & ~31u;
  while (detail::sDlWritePos < padded && detail::sDlWritePos < detail::sDlSize) {
    detail::sDlBuffer[detail::sDlWritePos++] = 0;
  }
  detail::sDlBuffer = nullptr;
  detail::sDlSize = 0;
  detail::sDlWritePos = 0;
  return padded;
}

bool in_display_list() { return detail::sInDisplayList; }

// [MP6] aurora_gx_hold_drains(): while held, nothing is decoded; what is
// written stays in the buffer until aurora_gx_take_pending() or the release.
static bool sDrainsHeld = false;
static uint64_t sHeldDrainRequests = 0;

// [MP6] aurora_gx_own_buffer(): the calling thread decodes bytes it submits
// with aurora_gx_submit_raw from a buffer of its own, and its drains never
// touch the buffer the GX calls of another thread are writing. That is the
// frame thread: it builds frames from recorded streams while the game thread
// records the next tick.
struct OwnBuffer {
  std::vector<uint8_t> bytes;
  const uint8_t* recorded = nullptr;
  uint32_t first = 0, end = 0;
};
static thread_local OwnBuffer* tOwnBuffer = nullptr;

// [MP6] note_read(): one past the last reading command among the bytes not
// yet decoded (0: none), and whether any display list ever recorded one.
static bool sDisplayListReads = false;

void note_read() noexcept {
#ifndef AURORA_PLAYER_BUILD
  // MP6_TEST_SKIP_NO_MARKS=1 (tests): no marks, so the decoder's own check
  // ([MP6-SKIP-READ]) must speak up.
  static const bool off = [] {
    const char* env = std::getenv("MP6_TEST_SKIP_NO_MARKS");
    return env != nullptr && env[0] == '1';
  }();
  if (off) return;
#endif
  if (detail::sInDisplayList) {
    sDisplayListReads = true;
    return;
  }
  if (tOwnBuffer == nullptr) sPendingReadEnd = detail::sBufferSize;
}

void note_display_list() noexcept {
  if (sDisplayListReads && !detail::sInDisplayList && tOwnBuffer == nullptr) sPendingReadEnd = detail::sBufferSize;
}

void drain_frame_end(bool (*maySkip)() noexcept) {
  if (tOwnBuffer != nullptr || sDrainsHeld || detail::sBufferSize == 0) {
    drain();
    return;
  }
  if (sDrainCaptureFn != nullptr) {
    sDrainCaptureFn(detail::sBufferData, detail::sBufferSize, sDrainCaptureUser);
  }
  const uint32_t size = detail::sBufferSize;
  const uint32_t head = std::min(sPendingReadEnd, size);
  if (head != 0) process(detail::sBufferData, head, true);
  if (head < size) {
    // Asked only now: the reads above have split the frame's passes.
    const bool skip = maySkip != nullptr && maySkip();
    set_skip_draws(skip);
    process(detail::sBufferData + head, size - head, true);
    set_skip_draws(false);
  }
  detail::sBufferSize = 0;
  sPendingReadEnd = 0;
}

void drain() {
  if (tOwnBuffer != nullptr) {
    auto& own = *tOwnBuffer;
    if (own.recorded) {
      process(own.recorded + own.first, own.end - own.first, true);
      own.recorded = nullptr;
      return;
    }
    auto& bytes = own.bytes;
    if (bytes.empty()) return;
    // Decoding can submit more only from a hook, which runs after it.
    process(bytes.data(), static_cast<uint32_t>(bytes.size()), true);
    bytes.clear();
    return;
  }
  if (detail::sBufferSize == 0) {
    return;
  }
  if (sDrainsHeld) {
    ++sHeldDrainRequests;
    return;
  }
  if (sDrainCaptureFn != nullptr) {
    sDrainCaptureFn(detail::sBufferData, detail::sBufferSize, sDrainCaptureUser);
  }
  process(detail::sBufferData, detail::sBufferSize, true);
  detail::sBufferSize = 0;
  sPendingReadEnd = 0;
}

const uint8_t* get_buffer_data() { return detail::sBufferData; }
uint32_t get_buffer_size() { return detail::sBufferSize; }
void clear_buffer() {
  detail::sBufferSize = 0;
  sPendingReadEnd = 0;
}

} // namespace aurora::gx::fifo

// ---------------------------------------------------------------------------
// C-linkage surface for retained-stream capture/replay (MP6 "Unlocked FPS"
// frame interpolation; aurora-patches/0015). Deliberately additive and
// self-contained in this TU: no header change, consumers declare these
// prototypes themselves.
// ---------------------------------------------------------------------------
extern "C" {

// Register (or clear, fn=nullptr) the drain-capture sink. The sink observes
// every drained chunk verbatim before it is processed; it must not call back
// into the GX fifo.
// [MP6] Decode everything written so far (what every renderer query does first).
void aurora_gx_drain(void) { aurora::gx::fifo::drain(); }

// [MP6] A tick that only records: decoding is held, so the GX calls of the
// whole tick stay in the buffer in the order they were written. A decode
// asked for meanwhile is counted, not done (aurora_gx_held_drains).
void aurora_gx_hold_drains(int hold) { aurora::gx::fifo::sDrainsHeld = hold != 0; }
uint64_t aurora_gx_held_drains(void) { return aurora::gx::fifo::sHeldDrainRequests; }
// The bytes written and not yet decoded.
uint32_t aurora_gx_pending(const uint8_t** data) {
  if (data != nullptr) *data = aurora::gx::fifo::detail::sBufferData;
  return aurora::gx::fifo::detail::sBufferSize;
}
// [MP6] One past the last reading command among the bytes not yet decoded
// (note_read; 0: none), for a caller that takes them and decodes them later.
uint32_t aurora_gx_pending_read_end(void) {
  return std::min(aurora::gx::fifo::sPendingReadEnd, aurora::gx::fifo::detail::sBufferSize);
}
// [MP6] What drain_frame_end asks once the reads are decoded: may the draws
// after them be stepped over (a hidden frame whose last pass nothing reads)?
// Asked with everything before the last read decoded. Yes marks the frame.
int aurora_gx_hidden_tail_skippable(void) { return aurora::gfx::skip_hidden_tail_decode() ? 1 : 0; }
// [MP6] Decode draws (0) or step over them, keeping their state (1).
void aurora_gx_set_skip_draws(int skip) { aurora::gx::fifo::set_skip_draws(skip != 0); }
// A whole deferred tick can become a retained stream without a copy. Both
// allocations are malloc/realloc storage. The caller hands back an unused
// buffer for the next tick, after finishing all reads of its old contents.
// A zero result leaves the pending commands and spare untouched.
uint32_t aurora_gx_swap_pending(uint8_t** spare, uint32_t* capacity) {
  using namespace aurora::gx::fifo;
  if (tOwnBuffer || detail::sInDisplayList || !detail::sBufferSize || !*spare || *capacity < 64 * 1024) return 0;
  const auto size = detail::sBufferSize;
  std::swap(detail::sBufferData, *spare);
  std::swap(detail::sBufferCapacity, *capacity);
  clear_buffer();
  return size;
}

// Hand them to `sink` and forget them, undecoded.
void aurora_gx_take_pending(void (*sink)(const void* data, uint32_t size, void* user), void* user) {
  using namespace aurora::gx::fifo;
  if (detail::sBufferSize == 0) return;
  sink(detail::sBufferData, detail::sBufferSize, user);
  detail::sBufferSize = 0;
  sPendingReadEnd = 0;
}

void aurora_gx_set_drain_capture(void (*fn)(const void* data, uint32_t size, void* user), void* user) {
  aurora::gx::fifo::sDrainCaptureFn = fn;
  aurora::gx::fifo::sDrainCaptureUser = user;
}

// Append raw, already-encoded (big-endian) command-stream bytes to the fifo,
// exactly as if the corresponding GX* calls had written them. They are
// processed by the next drain (typically aurora_end_frame).
void aurora_gx_submit_raw(const void* data, uint32_t size) {
  using namespace aurora::gx::fifo;
  if (tOwnBuffer != nullptr) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    auto& own = *tOwnBuffer;
    if (own.recorded) {
      // A hook appended bytes or skipped part of the recording. Preserve
      // the original drain boundary, including a possible split command.
      own.bytes.assign(own.recorded + own.first, own.recorded + own.end);
      own.recorded = nullptr;
    }
    own.bytes.insert(own.bytes.end(), bytes, bytes + size);
    return;
  }
  write_data(data, size);
  if (!detail::sInDisplayList) sPendingReadEnd = detail::sBufferSize; // may hold a reading command
}

// The frame thread holds this sealed stream until after the final drain.
// Contiguous submissions across no-op hooks form a single decoder input.
void aurora_gx_submit_recorded(const uint8_t* data, uint32_t first, uint32_t end) {
  using namespace aurora::gx::fifo;
  if (tOwnBuffer && tOwnBuffer->bytes.empty()) {
    auto& own = *tOwnBuffer;
    if (!own.recorded || (own.recorded == data && own.end == first)) {
      if (!own.recorded) own.first = first;
      own.recorded = data;
      own.end = end;
      return;
    }
  }
  aurora_gx_submit_raw(data + first, end - first);
}

// [MP6] Give the calling thread a command buffer of its own (see OwnBuffer),
// or take it away again. What it still holds is decoded first.
void aurora_gx_own_buffer(int enable) {
  using namespace aurora::gx::fifo;
  if (enable) {
    if (tOwnBuffer == nullptr) tOwnBuffer = new OwnBuffer;
  } else if (tOwnBuffer != nullptr) {
    drain();
    delete tOwnBuffer;
    tOwnBuffer = nullptr;
  }
}

// Seed the game-thread scanner after a real FIFO drain. A masked
// update in the recorded suffix inherits these live EFB write flags.
void aurora_gx_export_write_state(uint32_t* bpMask, uint32_t* zmode, uint32_t* cmode0) {
  const auto& state = aurora::gx::g_gxState;
  *bpMask = state.bpRegCache[0xFE] & 0x00FFFFFFu;
  *zmode = uint32_t(state.depthCompare) | (uint32_t(state.depthFunc) << 1) | (uint32_t(state.depthUpdate) << 4);
  *cmode0 = (uint32_t(state.colorUpdate) << 3) | (uint32_t(state.alphaUpdate) << 4);
}

// Snapshot the live vertex-layout state (vertex descriptor + per-format
// attribute component types/counts) a command-stream walker needs to compute
// draw-command vertex strides. Covers attrs GX_VA_PNMTXIDX..GX_VA_TEX7 (21
// entries; the ones calculate_last_vtx_size sums). Call between frames --
// i.e. with the fifo drained -- so the snapshot is exactly the state the
// NEXT stream starts from.
void aurora_gx_export_vtx_layout(uint8_t* vtxDescOut /*21*/, uint8_t* vatCntOut /*8x21*/,
                                 uint8_t* vatTypeOut /*8x21*/) {
  using aurora::gx::g_gxState;
  for (int attr = GX_VA_PNMTXIDX; attr <= GX_VA_TEX7; ++attr) {
    vtxDescOut[attr] = static_cast<uint8_t>(g_gxState.vtxDesc[attr]);
    for (int fmt = 0; fmt < GX_MAX_VTXFMT; ++fmt) {
      vatCntOut[fmt * 21 + attr] = static_cast<uint8_t>(g_gxState.vtxFmts[fmt].attrs[attr].cnt);
      vatTypeOut[fmt * 21 + attr] = static_cast<uint8_t>(g_gxState.vtxFmts[fmt].attrs[attr].type);
    }
  }
}

} // extern "C"
