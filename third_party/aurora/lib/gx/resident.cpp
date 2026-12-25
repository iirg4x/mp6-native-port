// [MP6] Resident geometry registry, see resident.hpp.
#include "resident.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <utility>

namespace aurora::gx::resident {
namespace {

// First-fit free list over one heap; ranges are 256-byte aligned (storage and
// index offsets need 4, the dynamic-offset rules of some backends 256).
class Heap {
public:
  explicit Heap(uint64_t capacity) { m_free.push_back({0, capacity}); }

  bool allocate(uint64_t size, uint64_t& offset) {
    size = (size + 255) & ~uint64_t{255};
    for (auto it = m_free.begin(); it != m_free.end(); ++it) {
      if (it->size < size) continue;
      offset = it->offset;
      it->offset += size;
      it->size -= size;
      if (it->size == 0) m_free.erase(it);
      return true;
    }
    return false;
  }

  void release(uint64_t offset, uint64_t size) {
    size = (size + 255) & ~uint64_t{255};
    auto it = std::lower_bound(m_free.begin(), m_free.end(), offset,
                               [](const Range& r, uint64_t o) { return r.offset < o; });
    it = m_free.insert(it, {offset, size});
    // Join with the following and then the preceding neighbour.
    if (auto next = it + 1; next != m_free.end() && it->offset + it->size == next->offset) {
      it->size += next->size;
      m_free.erase(next);
    }
    if (it != m_free.begin()) {
      auto prev = it - 1;
      if (prev->offset + prev->size == it->offset) {
        prev->size += it->size;
        m_free.erase(it);
      }
    }
  }

private:
  struct Range {
    uint64_t offset, size;
  };
  std::vector<Range> m_free;
};

struct Slot {
  std::shared_ptr<const Entry> entry;
  uint32_t generation = 0;
  uint32_t retireIn = 0; // nonzero: released, reclaimed when it reaches zero
};

std::mutex g_mutex;
Heap g_vertexHeap{VertexHeapBytes};
Heap g_indexHeap{IndexHeapBytes};
std::vector<Slot> g_slots;
std::vector<uint32_t> g_freeSlots;
std::vector<Upload> g_uploads;
uint64_t g_created = 0, g_failed = 0, g_live = 0;
#ifndef AURORA_PLAYER_BUILD
std::atomic<unsigned long long> g_drawsResident{0}, g_drawsStaged{0};
#endif

// The resident arrays' CPU ranges sorted by start, with the running maximum
// of their ends, so a cache flush finds the arrays it touches with a binary
// search: the game flushes vertex memory many times a tick (every skinned
// mesh), and scanning every entry for each flush cost the board 20% of its
// game thread. Rebuilt on the next flush after the set of entries changed.
struct Interval {
  uintptr_t lo, hi;
  uint32_t slot;
};
std::vector<Interval> g_intervals;
std::vector<uintptr_t> g_maxEnd; // g_maxEnd[i] = max(hi of g_intervals[0..i])
bool g_intervalsDirty = false;

void rebuild_intervals() {
  g_intervals.clear();
  for (uint32_t i = 0; i < g_slots.size(); ++i) {
    const auto& entry = g_slots[i].entry;
    if (!entry) continue;
    for (const auto& array : entry->arrays) {
      const auto lo = reinterpret_cast<uintptr_t>(array.key);
      g_intervals.push_back({lo, lo + array.size, i});
    }
  }
  std::sort(g_intervals.begin(), g_intervals.end(), [](const Interval& a, const Interval& b) { return a.lo < b.lo; });
  g_maxEnd.resize(g_intervals.size());
  uintptr_t best = 0;
  for (size_t i = 0; i < g_intervals.size(); ++i) {
    best = std::max(best, g_intervals[i].hi);
    g_maxEnd[i] = best;
  }
  g_intervalsDirty = false;
}

constexpr uint32_t SlotBits = 20;
constexpr uint32_t SlotMask = (1u << SlotBits) - 1;

uint32_t make_handle(uint32_t slot, uint32_t generation) {
  return ((generation & 0xFFFu) << SlotBits) | ((slot + 1) & SlotMask);
}

Slot* slot_of(uint32_t handle) {
  const uint32_t index = (handle & SlotMask);
  if (index == 0 || index > g_slots.size()) return nullptr;
  Slot& slot = g_slots[index - 1];
  if ((slot.generation & 0xFFFu) != (handle >> SlotBits) || !slot.entry) return nullptr;
  return &slot;
}

} // namespace

uint32_t create(const void* vertexBytes, uint32_t vertexSize, const uint32_t* indices, uint32_t indexCount,
                const ArrayDesc* arrays, uint32_t arrayCount, MsaaDraw msaa) {
  if (vertexBytes == nullptr || vertexSize == 0 || indices == nullptr || indexCount == 0 || indexCount % 3 != 0) {
    std::lock_guard lock{g_mutex};
    ++g_failed;
    return 0;
  }
  auto entry = std::make_shared<Entry>();
  entry->bytes.assign(static_cast<const uint8_t*>(vertexBytes), static_cast<const uint8_t*>(vertexBytes) + vertexSize);
  entry->indexCount = indexCount;
  // Ignore malformed optional partitions without losing the original draw.
  if (msaa.count <= indexCount && msaa.count % 3 == 0 && msaa.begin <= msaa.end && msaa.end <= msaa.count &&
      msaa.begin % 3 == 0 && msaa.end % 3 == 0 && (msaa.begin < msaa.end || msaa.end == 0))
    entry->msaa = msaa;
  // The GX vertex fetch reads the vertex buffer as u32 words; each array
  // follows the vertices on a word boundary in the same allocation.
  uint64_t vertexAlloc = (uint64_t{vertexSize} + 3) & ~uint64_t{3};
  for (uint32_t i = 0; arrays != nullptr && i < arrayCount; ++i) {
    if (arrays[i].data == nullptr || arrays[i].size == 0) continue;
    entry->arrays.push_back({arrays[i].attr, arrays[i].data, arrays[i].size, vertexAlloc});
    vertexAlloc += (uint64_t{arrays[i].size} + 3) & ~uint64_t{3};
  }
  entry->allocSize = vertexAlloc;
  const uint64_t indexBytes = uint64_t{indexCount} * sizeof(uint32_t);
  Upload vertexUpload{.index = false};
  vertexUpload.bytes.resize(vertexAlloc, 0);
  std::memcpy(vertexUpload.bytes.data(), vertexBytes, vertexSize);
  for (const auto& array : entry->arrays) {
    std::memcpy(vertexUpload.bytes.data() + array.offset, array.key, array.size);
  }
  Upload indexUpload{.index = true};
  indexUpload.bytes.resize(indexBytes);
  std::memcpy(indexUpload.bytes.data(), indices, indexBytes);

  std::lock_guard lock{g_mutex};
  if (!g_vertexHeap.allocate(vertexAlloc, entry->vertexOffset)) {
    ++g_failed;
    return 0;
  }
  if (!g_indexHeap.allocate(indexBytes, entry->indexOffset)) {
    g_vertexHeap.release(entry->vertexOffset, vertexAlloc);
    ++g_failed;
    return 0;
  }
  vertexUpload.offset = entry->vertexOffset;
  indexUpload.offset = entry->indexOffset;
  g_uploads.push_back(std::move(vertexUpload));
  g_uploads.push_back(std::move(indexUpload));
  uint32_t index;
  if (!g_freeSlots.empty()) {
    index = g_freeSlots.back();
    g_freeSlots.pop_back();
  } else {
    if (g_slots.size() >= SlotMask - 1) {
      g_vertexHeap.release(entry->vertexOffset, vertexAlloc);
      g_indexHeap.release(entry->indexOffset, indexBytes);
      ++g_failed;
      return 0;
    }
    index = static_cast<uint32_t>(g_slots.size());
    g_slots.emplace_back();
  }
  Slot& slot = g_slots[index];
  ++slot.generation;
  if (!entry->arrays.empty()) g_intervalsDirty = true;
  slot.entry = std::move(entry);
  slot.retireIn = 0;
  ++g_created;
  ++g_live;
  return make_handle(index, slot.generation);
}

void release(uint32_t handle) {
  std::lock_guard lock{g_mutex};
  Slot* slot = slot_of(handle);
  if (slot == nullptr || slot->retireIn != 0) return;
  slot->retireIn = RetireAfter;
}

void collect() {
  std::lock_guard lock{g_mutex};
  for (uint32_t i = 0; i < g_slots.size(); ++i) {
    Slot& slot = g_slots[i];
    if (!slot.entry || slot.retireIn == 0 || --slot.retireIn != 0) continue;
    const auto& entry = *slot.entry;
    g_vertexHeap.release(entry.vertexOffset, entry.allocSize);
    g_indexHeap.release(entry.indexOffset, uint64_t{entry.indexCount} * sizeof(uint32_t));
    if (!slot.entry->arrays.empty()) g_intervalsDirty = true;
    slot.entry.reset();
    g_freeSlots.push_back(i);
    --g_live;
  }
}

void note_written(const void* begin, const void* end) {
  const auto* lo = static_cast<const uint8_t*>(begin);
  const auto* hi = static_cast<const uint8_t*>(end);
  std::lock_guard lock{g_mutex};
  if (g_live == 0) return;
  if (g_intervalsDirty) rebuild_intervals();
  const auto flushLo = reinterpret_cast<uintptr_t>(lo), flushHi = reinterpret_cast<uintptr_t>(hi);
  // Arrays starting before the flush ends; of those, walk back while one of
  // them (or an earlier one) still reaches past the flush's start.
  size_t i = static_cast<size_t>(std::lower_bound(g_intervals.begin(), g_intervals.end(), flushHi,
                                                  [](const Interval& r, uintptr_t v) { return r.lo < v; }) -
                                 g_intervals.begin());
  while (i > 0 && g_maxEnd[i - 1] > flushLo) {
    --i;
    const auto& r = g_intervals[i];
    if (r.hi > flushLo) {
      const auto& entry = g_slots[r.slot].entry;
      if (entry) entry->stale.store(true, std::memory_order_relaxed);
    }
  }
}

#ifndef AURORA_PLAYER_BUILD
void note_draw(bool residentArrays) {
  (residentArrays ? g_drawsResident : g_drawsStaged).fetch_add(1, std::memory_order_relaxed);
}

void draw_stats(unsigned long long& fromResidentArrays, unsigned long long& withStagedArrays) {
  fromResidentArrays = g_drawsResident.load(std::memory_order_relaxed);
  withStagedArrays = g_drawsStaged.load(std::memory_order_relaxed);
}
#endif

std::shared_ptr<const Entry> find(uint32_t handle) {
  std::lock_guard lock{g_mutex};
  const Slot* slot = slot_of(handle);
  return slot ? slot->entry : nullptr;
}

std::vector<Upload> take_uploads() {
  std::lock_guard lock{g_mutex};
  return std::exchange(g_uploads, {});
}

void counts(uint64_t& created, uint64_t& failed, uint64_t& live) {
  std::lock_guard lock{g_mutex};
  created = g_created;
  failed = g_failed;
  live = g_live;
}

} // namespace aurora::gx::resident
