#include "motion.hpp"

#include "command_processor.hpp"

#include "../gfx/common.hpp"
#include "../gfx/uniform_writer.hpp"
#include "../gfx/upscale.hpp"

#include <absl/container/flat_hash_map.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace aurora::gx::motion {
namespace {
// A position matrix as last frame drew it, with the (unjittered) projection
// that went with it.
struct Entry {
  Mat3x4<float> pos;
  Mat4x4<float> proj;
  u32 remaining = 1;
};
// Draws are named by their geometry and matrix slot. Instances of one mesh
// share both, so each key holds every matrix drawn under it.
struct Key {
  uintptr_t geometry;
  u32 slot;
  bool operator==(const Key& rhs) const { return geometry == rhs.geometry && slot == rhs.slot; }
  template <typename H>
  friend H AbslHashValue(H h, const Key& key) {
    return H::combine(std::move(h), key.geometry, key.slot);
  }
};
using Table = absl::flat_hash_map<Key, std::vector<Entry>>;
Table g_previous;
Table g_current;
bool g_active = false;
// Geometry of the draw being recorded (note_draw_vertices); 0 = none.
uintptr_t g_drawGeometry = 0;

// Position array snapshots in upload order, per array address: a frame's kth
// upload pairs with the kth of the frame before.
struct PosArray {
  std::vector<std::vector<u8>> snapshots;
  u32 used = 0;
  // Storage offset of the latest upload's previous positions.
  u32 prevStart = 0;
};
absl::flat_hash_map<uintptr_t, PosArray> g_posPrevious;
absl::flat_hash_map<uintptr_t, PosArray> g_posCurrent;
// Previous-position array start of the draw being recorded.
u32 g_drawPrevPosStart = 0;

float translation_distance2(const Mat3x4<float>& a, const Mat3x4<float>& b) noexcept {
  const float dx = a.m0[3] - b.m0[3];
  const float dy = a.m1[3] - b.m1[3];
  const float dz = a.m2[3] - b.m2[3];
  return dx * dx + dy * dy + dz * dz;
}

// Last frame's partner for this matrix: the untaken entry under the same key
// whose translation is nearest. Null when the draw is new.
const Entry* pair(const Key& key, const Mat3x4<float>& pos) noexcept {
  const auto it = g_previous.find(key);
  if (it == g_previous.end()) {
    return nullptr;
  }
  Entry* best = nullptr;
  float bestDistance = std::numeric_limits<float>::max();
  for (auto& entry : it->second) {
    if (!entry.remaining) {
      continue;
    }
    const float d = translation_distance2(entry.pos, pos);
    if (d < bestDistance) {
      bestDistance = d;
      best = &entry;
      if (d == 0.f) break;
    }
  }
  if (best != nullptr) {
    --best->remaining;
  }
  return best;
}

// Pairs a draw's matrices with last frame's and notes them for the next.
void pair_block(uintptr_t geometry, u32 first, u32 count, u32 current, const Mat3x4<float>* posIn,
                const Mat4x4<float>& plain, Mat3x4<float>* prevPos, Mat4x4<float>& prevProj) noexcept {
  // The projection comes from the partner of the draw's current matrix.
  prevProj = plain;
  for (u32 i = 0; i < count; ++i) {
    const u32 slot = first + i;
    const auto& pos = posIn[i];
    prevPos[i] = pos;
    if (geometry == 0) {
      continue; // no identity: no motion of its own
    }
    const Key key{geometry, slot};
    if (const Entry* partner = pair(key, pos)) {
      prevPos[i] = partner->pos;
      if (slot == current) {
        prevProj = partner->proj;
      }
    }
    auto& entries = g_current[key];
    // Preserve submission order and each matrix bit. A run returns the same
    // previous pose once per original draw when nearest translations tie.
    if (!entries.empty() && std::memcmp(&entries.back().pos, &pos, sizeof(pos)) == 0 &&
        std::memcmp(&entries.back().proj, &plain, sizeof(plain)) == 0 &&
        entries.back().remaining != std::numeric_limits<u32>::max()) {
      ++entries.back().remaining;
    } else {
      entries.push_back(Entry{.pos = pos, .proj = plain});
    }
  }
}

// The upload ordinal a decode would give the next upload of this array, and
// last frame's snapshot it is compared with (null: none of that size).
const std::vector<u8>* previous_snapshot(uintptr_t address, u32 index, u32 size) noexcept {
  const auto previous = g_posPrevious.find(address);
  if (previous == g_posPrevious.end() || index >= previous->second.used) return nullptr;
  const auto& before = previous->second.snapshots[index];
  return before.size() == size ? &before : nullptr;
}

u32 used_count(uintptr_t address) noexcept {
  const auto it = g_posCurrent.find(address);
  return it == g_posCurrent.end() ? 0 : it->second.used;
}

struct SavedState {
  Table previous, current;
  absl::flat_hash_map<uintptr_t, PosArray> posPrevious, posCurrent;
  bool active = false;
};
SavedState g_saved;
} // namespace

// A recording that pushed last frame's positions for an upload that is now
// unchanged (a skinned mesh posed once a tick: the tick's first frame moves,
// the frames after it do not) is still reused: a decode would read the
// current positions as the previous ones, and the reuse writes the current
// positions where the recording kept the previous, so every draw reads the
// same bytes. The other way (moving now, still when recorded) leaves no place
// for the previous bytes, and is decoded.
bool replay_uploads_match(const ReplayUpload* uploads, size_t count) noexcept {
  if (!g_active || !gfx::upscale::frame_motion()) return false;
  // Ordinals the region's own earlier uploads take.
  absl::flat_hash_map<uintptr_t, u32> taken;
  for (size_t i = 0; i < count; ++i) {
    const auto& upload = uploads[i];
    const u32 index = used_count(upload.address) + taken[upload.address]++;
    const auto* before = previous_snapshot(upload.address, index, upload.size);
    const bool push = before != nullptr && std::memcmp(before->data(), upload.source, upload.size) != 0;
    if (push && !upload.pushed) {
#ifndef AURORA_PLAYER_BUILD
      static const bool why = [] {
        const char* env = std::getenv("MP6_RETAIN_WHY");
        return env != nullptr && env[0] == '1';
      }();
      static uint64_t movingNow = 0;
      if (why && ++movingNow % 100 == 0) {
        std::fprintf(stderr, "[MP6-RETAIN-WHY] motion: recorded still, now moving=%llu\n",
                     (unsigned long long)movingNow);
      }
#endif
      return false;
    }
  }
  return true;
}

bool g_replayCollapsed = false;
bool replay_collapsed() noexcept { return g_replayCollapsed; }

bool replay_uploads(const ReplayUpload* uploads, size_t count, u8* storage, u32 storageBase,
                    u32 storageSize) noexcept {
  g_replayCollapsed = false;
  const auto place = [&](const ReplayUpload& upload, const u8* bytes) {
    if (upload.prevOffset < storageBase || upload.prevOffset - storageBase > storageSize ||
        upload.size > storageSize - (upload.prevOffset - storageBase)) {
      return false;
    }
    std::memcpy(storage + (upload.prevOffset - storageBase), bytes, upload.size);
    return true;
  };
  for (size_t i = 0; i < count; ++i) {
    const auto& upload = uploads[i];
    auto& current = g_posCurrent[upload.address];
    const u32 index = current.used++;
    if (current.snapshots.size() <= index) current.snapshots.resize(index + 1);
    const auto* bytes = static_cast<const u8*>(upload.source);
    current.prevStart = upload.offset;
    auto& snapshot = current.snapshots[index];
    const auto previous = g_posPrevious.find(upload.address);
    bool pushNow = false;
    if (previous != g_posPrevious.end() && index < previous->second.used) {
      auto& before = previous->second.snapshots[index];
      if (before.size() == upload.size) {
        if (std::memcmp(before.data(), bytes, upload.size) == 0) {
          // Unchanged: the decode keeps the snapshot (and pushes nothing).
          if (upload.pushed) {
            if (!place(upload, bytes)) return false;
            g_replayCollapsed = true;
          }
          snapshot.swap(before);
          continue;
        }
        if (!upload.pushed || !place(upload, before.data())) return false; // replay_uploads_match refused this
        current.prevStart = upload.prevOffset;
        pushNow = true;
      }
    }
    if (!pushNow && upload.pushed) { // no partner now: current as previous
      if (!place(upload, bytes)) return false;
      g_replayCollapsed = true;
    }
    snapshot.assign(bytes, bytes + upload.size);
  }
  return true;
}

void replay_block(uintptr_t geometry, u32 first, u32 count, u32 current, const Mat3x4<float>* pos,
                  const Mat4x4<float>& plain, u8* block) noexcept {
  Mat4x4<float> prevProj;
  std::array<Mat3x4<float>, MaxPnMtx> prevPos;
  pair_block(geometry, first, count, current, pos, plain, prevPos.data(), prevProj);
  if (block == nullptr) return;
  std::memcpy(block + BlockPrevProj, &prevProj, sizeof(prevProj));
  std::memcpy(block + BlockPrevPos, prevPos.data(), sizeof(Mat3x4<float>) * count);
}

void save_state() noexcept {
  g_saved.previous = g_previous;
  g_saved.current = g_current;
  g_saved.posPrevious = g_posPrevious;
  g_saved.posCurrent = g_posCurrent;
  g_saved.active = g_active;
}

void restore_state() noexcept {
  g_previous = std::move(g_saved.previous);
  g_current = std::move(g_saved.current);
  g_posPrevious = std::move(g_saved.posPrevious);
  g_posCurrent = std::move(g_saved.posCurrent);
  g_active = g_saved.active;
  g_saved = {};
}

void begin_frame(bool active) noexcept {
  if (!active) {
    if (g_active) {
      reset();
    }
    g_active = false;
    return;
  }
  if (g_active) {
    std::swap(g_previous, g_current);
    // Keep allocations for recurring draws. Immediate geometry can have a
    // new key every frame, so release entries unused on the last rotation.
    for (auto it = g_current.begin(); it != g_current.end();) {
      if (it->second.empty()) {
        g_current.erase(it++);
      } else {
        it->second.clear();
        ++it;
      }
    }
    std::swap(g_posPrevious, g_posCurrent);
    // Arrays not drawn the frame before are forgotten; the rest keep their
    // buffers to be overwritten in place.
    absl::erase_if(g_posCurrent, [](const auto& item) { return item.second.used == 0; });
    for (auto& [address, array] : g_posCurrent) {
      array.used = 0;
    }
  }
  g_active = true;
}

void note_draw_vertices(const u8* data, u32 size) noexcept {
  if (!g_active) {
    return;
  }
  const auto posType = g_gxState.vtxDesc[GX_VA_POS];
  if (posType == GX_INDEX8 || posType == GX_INDEX16) {
    g_drawGeometry = reinterpret_cast<uintptr_t>(g_gxState.arrays[GX_VA_POS].data);
    return;
  }
  // Immediate mode reads no previous positions: drop a start left by a draw
  // that never consumed it (one rejected before its uniform), so the block
  // is the same whatever was drawn before it (retained replay compares it).
  g_drawPrevPosStart = 0;
  // Immediate mode: the vertex bytes themselves (their first 64 are plenty
  // to tell meshes apart), tagged so they can never equal an array address.
  g_drawGeometry = data != nullptr && size != 0
                       ? static_cast<uintptr_t>(xxh3_hash_s(data, std::min<u32>(size, 64), size)) | 1
                       : 0;
}

void note_resident_pos(u32 offset) noexcept { g_drawPrevPosStart = offset; }

void note_pos_array(const void* data, const void* source, u32 size, const gfx::Range& range,
                    bool uploaded) noexcept {
  g_drawPrevPosStart = range.offset;
  if (!g_active || !gfx::upscale::frame_motion() || data == nullptr || size == 0) {
    return;
  }
  const auto address = reinterpret_cast<uintptr_t>(data);
  auto& current = g_posCurrent[address];
  if (!uploaded) {
    if (current.used != 0) {
      g_drawPrevPosStart = current.prevStart;
    }
    return;
  }
  const u32 index = current.used++;
  if (current.snapshots.size() <= index) {
    current.snapshots.resize(index + 1);
  }
  const auto* bytes = static_cast<const u8*>(source);
  current.prevStart = range.offset;
  auto& snapshot = current.snapshots[index];
  const auto previous = g_posPrevious.find(address);
  bool pushed = false;
  if (previous != g_posPrevious.end() && index < previous->second.used) {
    auto& before = previous->second.snapshots[index];
    if (before.size() == size) {
      if (std::memcmp(before.data(), bytes, size) == 0) {
        // The upload ordinal only advances, so no later draw reads this slot.
        snapshot.swap(before);
        if (fifo::g_retainRecording) {
          fifo::retained_note_motion_upload(address, source, size, range.offset, false, 0);
        }
        return;
      }
      // A retained recording writes these bytes itself on reuse (they are not
      // an array it re-reads).
      gfx::retained_skip_storage(true);
      current.prevStart = gfx::push_storage(before.data(), size).offset;
      gfx::retained_skip_storage(false);
      pushed = true;
    }
  }
  snapshot.assign(bytes, bytes + size);
  g_drawPrevPosStart = current.prevStart;
  if (fifo::g_retainRecording) {
    fifo::retained_note_motion_upload(address, source, size, range.offset, pushed, current.prevStart);
  }
}

void reset() noexcept {
  g_previous.clear();
  g_current.clear();
  g_posPrevious.clear();
  g_posCurrent.clear();
}

Mat4x4<float> jitter_projection(const Mat4x4<float>& proj, Mat4x4<float>& plain) noexcept {
  plain = proj;
  if (!gfx::upscale::frame_motion()) {
    return proj;
  }
  const auto& vp = g_gxState.renderViewport;
  if (vp.width <= 0.f || vp.height <= 0.f) {
    return proj;
  }
  // Move the image by the jitter in render pixels: x' = x + j * w in clip
  // space, scaled from pixels to this viewport's NDC (y points up).
  const auto jitter = gfx::upscale::frame_jitter();
  const float jx = 2.f * jitter.x / vp.width;
  const float jy = -2.f * jitter.y / vp.height;
  Mat4x4<float> out = proj;
  out.m0 = proj.m0 + proj.m3 * Vec4<float>{jx, jx, jx, jx};
  out.m1 = proj.m1 + proj.m3 * Vec4<float>{jy, jy, jy, jy};
  return out;
}

void write_uniform(gfx::UniformWriter& buf, const Mat4x4<float>& plain, bool full) noexcept {
  const auto& vp = g_gxState.renderViewport;
  const auto target = gfx::get_render_target_size();
  const auto jitter = gfx::upscale::frame_jitter();
  const float vw = std::max(vp.width, 1.f);
  const float vh = std::max(vp.height, 1.f);
  // The shader works in this draw's NDC; zw scale NDC deltas to UV deltas of
  // the whole render target.
  const Vec4<float> jitterScale{2.f * jitter.x / vw, -2.f * jitter.y / vh,
                                0.5f * vw / static_cast<float>(std::max(target.x, 1u)),
                                -0.5f * vh / static_cast<float>(std::max(target.y, 1u))};
  const uintptr_t geometry = std::exchange(g_drawGeometry, 0);
  const u32 first = full ? 0 : std::min<u32>(g_gxState.currentPnMtx, MaxPnMtx - 1);
  const u32 count = full ? MaxPnMtx : 1;
  const u32 current = std::min<u32>(g_gxState.currentPnMtx, MaxPnMtx - 1);
  if (fifo::g_retainRecording) fifo::retained_note_motion_block(buf.offset(), geometry, first, count, current, plain);
  std::array<Mat3x4<float>, MaxPnMtx> pos;
  for (u32 i = 0; i < count; ++i) pos[i] = g_gxState.pnMtx[first + i].pos;
  Mat4x4<float> prevProj;
  std::array<Mat3x4<float>, MaxPnMtx> prevPos;
  pair_block(geometry, first, count, current, pos.data(), plain, prevPos.data(), prevProj);
  buf.append(prevProj);
  buf.append(jitterScale);
  buf.append(std::array<u32, 4>{std::exchange(g_drawPrevPosStart, 0), 0, 0, 0});
  for (u32 i = 0; i < count; ++i) {
    buf.append(prevPos[i]);
  }
}
} // namespace aurora::gx::motion
