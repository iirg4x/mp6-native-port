// [MP6] Resident geometry: vertex bytes and triangle indices uploaded once and
// drawn with GX2DrawResident, instead of a display list's bytes being copied
// into the frame's vertex stream and its indices regenerated on every decode.
//
// The vertex bytes have the layout of the current GX vertex format (the
// caller makes sure of it, and the decoder checks the size), so a resident
// draw uses the same pipeline, shader and uniforms as the GX draw it
// replaces; only bind group 0's vertex buffer and the index buffer differ.
//
// This file is the CPU side (registry, heap offsets, pending uploads) and has
// no GPU calls, so the command processor's unit tests can link it. The GPU
// buffers live in gfx/common.cpp.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace aurora::gx::resident {

// Heap sizes. A failed allocation makes GX2ResidentCreate return 0 and the
// caller keeps drawing that geometry through GX.
constexpr uint64_t VertexHeapBytes = 16ull << 20;
constexpr uint64_t IndexHeapBytes = 8ull << 20;
// collect() calls (one a tick) before a released range is reused: frames in
// flight and the frame thread's replays of earlier ticks may still draw it.
constexpr uint32_t RetireAfter = 8;

// A static vertex array uploaded with the geometry (into the vertex heap).
struct Array {
  uint32_t attr = 0; // GXAttr
  const void* key = nullptr;
  uint32_t size = 0;
  uint64_t offset = 0;
};

struct ArrayDesc {
  uint32_t attr;
  const void* data;
  uint32_t size;
};

// A validated partition of the initial index run. No extra FIFO state
// is needed, so cached and interpolated draws use the same boundaries.
struct MsaaDraw {
  uint16_t count = 0;
  uint16_t begin = 0;
  uint16_t end = 0;
};

struct Entry {
  MsaaDraw msaa;
  std::vector<uint8_t> bytes; // CPU copy: early rejection, bounds and motion read it
  uint64_t vertexOffset = 0;  // bytes into the vertex heap
  uint64_t indexOffset = 0;   // bytes into the index heap (u32 indices)
  uint32_t indexCount = 0;
  uint64_t allocSize = 0;     // vertex heap bytes: vertices then arrays
  std::vector<Array> arrays;
  // A cache flush touched one of the arrays: the game writes them, so the
  // draws stage the bound arrays again from now on.
  mutable std::atomic<bool> stale{false};
};

struct Upload {
  bool index = false; // the index heap, else the vertex heap
  uint64_t offset = 0;
  std::vector<uint8_t> bytes;
};

// 0 when the heaps are full or the input is malformed.
uint32_t create(const void* vertexBytes, uint32_t vertexSize, const uint32_t* indices, uint32_t indexCount,
                const ArrayDesc* arrays = nullptr, uint32_t arrayCount = 0, MsaaDraw msaa = {});
// A CPU write to [begin, end) was flushed (DCFlushRange/DCStoreRange).
void note_written(const void* begin, const void* end);
void note_draw(bool residentArrays);
void draw_stats(unsigned long long& fromResidentArrays, unsigned long long& withStagedArrays);
void release(uint32_t handle);
// Once a tick: reclaims ranges released RetireAfter calls ago.
void collect();
// Null for an unknown, released or reused handle. Entries are immutable.
std::shared_ptr<const Entry> find(uint32_t handle);
// Render worker: the uploads queued since the last call, in order.
std::vector<Upload> take_uploads();
void counts(uint64_t& created, uint64_t& failed, uint64_t& live);

} // namespace aurora::gx::resident
