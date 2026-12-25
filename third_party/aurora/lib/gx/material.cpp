#include "material.hpp"

#include "fifo.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <type_traits>

namespace aurora::gx::fifo::detail {
bool sMaterialCapture = false;
} // namespace aurora::gx::fifo::detail

namespace aurora::gx::material {
namespace {

constexpr uint32_t MaxRecords = 1u << 16;
// Handles are index + 1. Published with release, read with acquire; a record
// never changes after it is published.
std::atomic<const Record*> g_records[MaxRecords];
uint32_t g_recordCount = 0;
// Game thread only: records by hash. Each bucket holds the newest record's
// handle; g_next chains to the next record in the bucket (0 ends it), and
// g_hash keeps each record's hash, so a lookup compares entries only for a
// record whose hash is the same. (A node-based map cost a division and a
// pointer chase per material block; most blocks only find a record.)
constexpr uint32_t BucketCount = 1u << 14;
uint32_t g_bucket[BucketCount];
uint32_t g_next[MaxRecords];
uint64_t g_hash[MaxRecords];

// Keys: BP 0-255; BP 0xE0-0xE7 written as K colours 256-263 (the same
// register ids hold TEV colour registers and K colours, told apart by bit
// 23); XF 512-767. A block holds at most one entry per key.
constexpr uint32_t KeyCount = 768;

struct Pending {
  Entry entry;
  uint32_t seq;
};
Pending g_capture[KeyCount];
uint32_t g_captureCount = 0;
// Index of each register's entry in g_capture, valid while g_slotGen[key] ==
// g_gen.
uint16_t g_slot[KeyCount];
uint32_t g_slotGen[KeyCount];
uint32_t g_gen = 0;
uint32_t g_seq = 0;
bool g_havePendingMask = false;
uint32_t g_pendingMask = 0;

#ifndef AURORA_PLAYER_BUILD
Stats g_stats;
#endif

uint32_t bp_key(uint32_t reg, uint32_t value) noexcept {
  if (reg >= 0xE0 && reg <= 0xE7 && (value & (1u << 23)) != 0) return 256 + (reg - 0xE0);
  return reg;
}

void add(uint32_t key, uint8_t xf, uint8_t reg, uint32_t mask, uint32_t value) noexcept {
  if (g_slotGen[key] == g_gen) {
    Pending& p = g_capture[g_slot[key]];
    // A later write keeps the bits it does not write.
    p.entry.value = (p.entry.value & ~mask) | (value & mask);
    p.entry.mask |= mask;
    p.seq = g_seq++;
    return;
  }
  g_slotGen[key] = g_gen;
  g_slot[key] = static_cast<uint16_t>(g_captureCount);
  g_capture[g_captureCount++] = {Entry{xf, reg, mask, value & (xf ? 0xFFFFFFFFu : mask)}, g_seq++};
}

// Weight each register by its position without chaining multiplies across
// the whole block. This only chooses a bucket. same() checks all fields.
uint64_t hash_entries(const Pending* entries, uint32_t count) noexcept {
  uint64_t h = count;
  for (uint32_t i = 0; i < count; ++i) {
    const Entry& e = entries[i].entry;
    const uint32_t word = e.value ^ e.mask ^ (uint32_t(e.reg) << 24);
    h += word * (2 * i + 1);
  }
  h *= 0xD6E8FEB86659FD93ull;
  return h ^ (h >> 29);
}

uint32_t bucket_of(uint64_t h) noexcept { return static_cast<uint32_t>(h ^ (h >> 32)) & (BucketCount - 1); }

bool same(const std::vector<Entry>& a, const Pending* b, uint32_t count) noexcept {
  static_assert(std::has_unique_object_representations_v<Entry>);
  if (a.size() != count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (std::memcmp(&a[i], &b[i].entry, sizeof(Entry)) != 0) return false;
  }
  return true;
}

// The registry is full: the captured writes go to the stream as the commands
// they were, in the coalesced order (equivalent, as for a record).
void write_live(const Pending* entries, uint32_t count) noexcept {
  for (uint32_t i = 0; i < count; ++i) {
    const Entry& e = entries[i].entry;
    if (e.xf) {
      fifo::write_u8(0x10);
      fifo::write_u32(0x1000 + e.reg);
      fifo::write_u32(e.value);
    } else {
      if (e.mask != 0x00FFFFFFu) {
        fifo::write_u8(0x61);
        fifo::write_u32((0xFEu << 24) | e.mask);
      }
      fifo::write_u8(0x61);
      fifo::write_u32((uint32_t(e.reg) << 24) | (e.value & 0x00FFFFFFu));
    }
  }
}

} // namespace

namespace {
constexpr bool bp_is_material_slow(uint32_t reg) noexcept {
  return reg == 0x00 ||                    // GENMODE: stage, texgen and channel counts, cull
         (reg >= 0x06 && reg <= 0x1F) ||   // indirect matrices, mask, per-stage indirect
         (reg >= 0x25 && reg <= 0x2F) ||   // indirect scale/order, TEV order
         (reg >= 0x40 && reg <= 0x43) ||   // z mode, blend, destination alpha, pixel control
         (reg >= 0xC0 && reg <= 0xE7) ||   // TEV combiners, colour registers, K colours
         reg == 0xF3 ||                    // alpha compare
         (reg >= 0xF6 && reg <= 0xFD);     // swap table, K selects
}

// One load per BP write instead of the range tests.
struct BpMaterialTable {
  bool is[256];
  constexpr BpMaterialTable() : is{} {
    for (uint32_t reg = 0; reg < 256; ++reg) is[reg] = bp_is_material_slow(reg);
  }
};
constexpr BpMaterialTable kBpMaterial{};
} // namespace

bool bp_is_material(uint32_t reg) noexcept { return reg < 256 && kBpMaterial.is[reg]; }

bool xf_is_material(uint32_t reg) noexcept {
  return (reg >= 0x09 && reg <= 0x11) || // channel count, ambient/material colours, channel control
         (reg >= 0x3F && reg <= 0x47) || // texgen count and texgens
         (reg >= 0x50 && reg <= 0x57);   // post-transform texgens
}

void capture_begin() noexcept {
  if (fifo::in_display_list()) return; // a display list keeps its commands
  g_captureCount = 0;
  if (++g_gen == 0) {
    std::fill(std::begin(g_slotGen), std::end(g_slotGen), 0u);
    g_gen = 1;
  }
  // Carry the preceding block's count forward before resetting the
  // sequence. This also accounts for a capture restarted before its end.
#ifndef AURORA_PLAYER_BUILD
  g_stats.writes += g_seq;
#endif
  g_seq = 0;
  g_havePendingMask = false;
  fifo::detail::sMaterialCapture = true;
}

bool capturing() noexcept { return fifo::detail::sMaterialCapture; }

bool capture_bp(uint32_t value) noexcept {
  const uint32_t reg = value >> 24;
  if (reg == 0xFE) {
    // The mask applies to the next BP write: held until that write shows
    // where it goes.
    g_havePendingMask = true;
    g_pendingMask = value & 0x00FFFFFFu;
    return true;
  }
  const uint32_t mask = g_havePendingMask ? g_pendingMask : 0x00FFFFFFu;
  if (!bp_is_material(reg)) {
    if (g_havePendingMask) {
      g_havePendingMask = false;
      fifo::write_u8(0x61);
      fifo::write_u32((0xFEu << 24) | mask);
    }
    return false;
  }
  g_havePendingMask = false;
  add(bp_key(reg, value), 0, static_cast<uint8_t>(reg), mask, value & 0x00FFFFFFu);
  return true;
}

bool capture_xf(uint32_t reg, uint32_t value) noexcept {
  if (!xf_is_material(reg)) return false;
  add(512 + reg, 1, static_cast<uint8_t>(reg), 0xFFFFFFFFu, value);
  return true;
}

uint32_t capture_end() noexcept {
  if (!fifo::detail::sMaterialCapture) return 0;
  fifo::detail::sMaterialCapture = false;
  if (g_havePendingMask) {
    // No BP write followed in the block: the mask stays for the next one.
    g_havePendingMask = false;
    fifo::write_u8(0x61);
    fifo::write_u32((0xFEu << 24) | g_pendingMask);
  }
  const uint32_t count = g_captureCount;
  if (count == 0) return 0;
#ifndef AURORA_PLAYER_BUILD
  ++g_stats.captures;
#endif
  // Order of last write. Entries arrive in that order except the ones written
  // again later, so an insertion sort moves only those (a block is a few dozen
  // entries; seq values are unique, so the order is the one any sort gives).
  for (uint32_t i = 1; i < count; ++i) {
    if (g_capture[i - 1].seq < g_capture[i].seq) continue;
    const Pending moving = g_capture[i];
    uint32_t j = i;
    for (; j > 0 && g_capture[j - 1].seq > moving.seq; --j) g_capture[j] = g_capture[j - 1];
    g_capture[j] = moving;
  }
  // Most blocks match a record made earlier: found from the capture itself,
  // and only a new record gets a list of its own.
  const uint64_t h = hash_entries(g_capture, count);
  uint32_t& head = g_bucket[bucket_of(h)];
  for (uint32_t handle = head; handle != 0; handle = g_next[handle - 1]) {
    if (g_hash[handle - 1] == h &&
        same(g_records[handle - 1].load(std::memory_order_relaxed)->entries, g_capture, count)) {
      return handle;
    }
  }
  if (g_recordCount >= MaxRecords) {
#ifndef AURORA_PLAYER_BUILD
    ++g_stats.overflow;
#endif
    write_live(g_capture, count);
    return 0;
  }
  auto* rec = new Record;
  rec->entries.reserve(count);
  for (uint32_t i = 0; i < count; ++i) rec->entries.push_back(g_capture[i].entry);
  for (const Entry& e : rec->entries) {
    if (e.xf) continue;
    if (e.reg == 0x40) {
      rec->zmode = e.value;
      rec->zmask = e.mask;
    } else if (e.reg == 0x41) {
      rec->cmode0 = e.value;
      rec->cmask = e.mask;
    }
  }
#ifndef AURORA_PLAYER_BUILD
  ++g_stats.records;
  g_stats.entries += rec->entries.size();
#endif
  const uint32_t handle = ++g_recordCount;
  g_hash[handle - 1] = h;
  g_next[handle - 1] = head;
  head = handle;
  g_records[handle - 1].store(rec, std::memory_order_release);
  return handle;
}

const Record* find(uint32_t handle) noexcept {
  if (handle == 0 || handle > MaxRecords) return nullptr;
  return g_records[handle - 1].load(std::memory_order_acquire);
}

#ifndef AURORA_PLAYER_BUILD
Stats stats() noexcept {
  Stats result = g_stats;
  result.writes += g_seq;
  return result;
}
#endif

} // namespace aurora::gx::material
