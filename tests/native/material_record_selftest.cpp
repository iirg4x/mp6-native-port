// third_party/aurora/lib/gx/material.cpp: which writes a capture takes, how
// they coalesce, and that equal blocks share a record.
#include "gx/fifo.hpp"
#include "gx/material.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// The FIFO buffer the uncaptured writes land in (fifo.cpp's, without the
// command processor behind it).
namespace aurora::gx::fifo {
namespace detail {
uint8_t* sBufferData = nullptr;
uint32_t sBufferSize = 0;
uint32_t sBufferCapacity = 0;
bool sInDisplayList = false;
uint8_t* sDlBuffer = nullptr;
uint32_t sDlSize = 0;
uint32_t sDlWritePos = 0;
} // namespace detail
void write_data_grow(const void* data, uint32_t length) {
  detail::sBufferCapacity = (detail::sBufferSize + length) * 2;
  detail::sBufferData = static_cast<uint8_t*>(realloc(detail::sBufferData, detail::sBufferCapacity));
  std::memcpy(detail::sBufferData + detail::sBufferSize, data, length);
  detail::sBufferSize += length;
}
bool in_display_list() { return detail::sInDisplayList; }
} // namespace aurora::gx::fifo

using namespace aurora::gx;

static uint32_t bp(uint32_t reg, uint32_t value) { return (reg << 24) | (value & 0x00FFFFFF); }

static uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// Independent last-write model. Exercise overlapping partial masks, full XF
// payloads, and BP and XF registers with the same number.
static void mixed_blocks() {
  struct Expected {
    bool xf;
    uint32_t reg, mask, value;
  };
  uint32_t seed = 0x3aa9e8d1;
  auto next = [&] {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
  };
  for (int block = 0; block < 500; ++block) {
    const uint32_t start = seed;
    uint32_t handle = 0;
    for (unsigned repeat = 0; repeat < 2; ++repeat) {
      seed = start;
      std::vector<Expected> expected;
      material::capture_begin();
      for (unsigned i = 0; i < 54; ++i) {
        const bool xf = next() % 3 == 0;
        const uint32_t reg = 0x40 + (next() & 3);
        const uint32_t value = next();
        const uint32_t mask = xf ? UINT32_MAX : next() & 0x00ffffff;
        if (xf) {
          fifo::write_xf_reg(reg, value);
        } else {
          fifo::write_bp_reg(bp(0xfe, mask));
          fifo::write_bp_reg(bp(reg, value));
        }
        Expected merged{xf, reg, mask, value & mask};
        const auto old = std::find_if(expected.begin(), expected.end(), [&](const Expected& e) {
          return e.xf == xf && e.reg == reg;
        });
        if (old != expected.end()) {
          merged.value |= old->value & ~mask;
          merged.mask |= old->mask;
          expected.erase(old);
        }
        expected.push_back(merged);
      }
      const uint32_t result = material::capture_end();
      if (repeat) assert(result == handle);
      handle = result;
      const auto* rec = material::find(result);
      assert(rec && rec->entries.size() == expected.size());
      for (size_t i = 0; i < expected.size(); ++i) {
        const auto& e = expected[i];
        const auto& actual = rec->entries[i];
        assert(actual.xf == e.xf && actual.reg == e.reg && actual.value == e.value);
        if (!e.xf) {
          assert(actual.mask == e.mask);
          if (e.reg == 0x40) assert(rec->zmask == e.mask && rec->zmode == e.value);
          if (e.reg == 0x41) assert(rec->cmask == e.mask && rec->cmode0 == e.value);
        }
      }
    }
  }
}

int main() {
  fifo::detail::sBufferSize = 0;

  // Captured and live writes; repeated registers coalesce at their last write.
  material::capture_begin();
  fifo::write_bp_reg(bp(0xC0, 0x111111));
  fifo::write_bp_reg(bp(0xC1, 0x222222));
  fifo::write_bp_reg(bp(0x80, 0xABCDEF)); // texture register: live
  fifo::write_xf_reg(0x40, 0x1234);       // texgen: captured
  fifo::write_xf_reg(0x18, 0x5678);       // matrix index: live
  fifo::write_bp_reg(bp(0xC0, 0x333333)); // rewrites 0xC0 after 0xC1
  fifo::write_bp_reg(bp(0x40, 0x000017)); // z mode
  const uint32_t a = material::capture_end();
  assert(a != 0);
  const auto* ra = material::find(a);
  assert(ra && ra->entries.size() == 4);
  assert(ra->entries[0].reg == 0xC1 && ra->entries[0].value == 0x222222);
  assert(ra->entries[1].xf == 1 && ra->entries[1].reg == 0x40 && ra->entries[1].value == 0x1234);
  assert(ra->entries[2].reg == 0xC0 && ra->entries[2].value == 0x333333);
  assert(ra->entries[3].reg == 0x40 && ra->zmode == 0x17 && ra->zmask == 0x00FFFFFF && ra->cmask == 0);
  // Only the live writes reached the stream: BP 0x80, then XF 0x1018.
  assert(fifo::detail::sBufferSize == 5 + 9);
  assert(fifo::detail::sBufferData[0] == 0x61 && be32(fifo::detail::sBufferData + 1) == bp(0x80, 0xABCDEF));
  assert(fifo::detail::sBufferData[5] == 0x10 && be32(fifo::detail::sBufferData + 6) == 0x1018 &&
         be32(fifo::detail::sBufferData + 10) == 0x5678);

  // The same block again: the same record.
  fifo::detail::sBufferSize = 0;
  material::capture_begin();
  fifo::write_bp_reg(bp(0xC0, 0x111111));
  fifo::write_bp_reg(bp(0xC1, 0x222222));
  fifo::write_xf_reg(0x40, 0x1234);
  fifo::write_bp_reg(bp(0xC0, 0x333333));
  fifo::write_bp_reg(bp(0x40, 0x000017));
  assert(material::capture_end() == a);

  // A mask goes with the write after it; composed with a later full write.
  fifo::detail::sBufferSize = 0;
  material::capture_begin();
  fifo::write_bp_reg(bp(0xFE, 0x080000));
  fifo::write_bp_reg(bp(0x00, 0x0FFFFF));
  const uint32_t m = material::capture_end();
  const auto* rm = material::find(m);
  assert(rm && rm->entries.size() == 1 && rm->entries[0].mask == 0x080000 && rm->entries[0].value == 0x080000);
  assert(fifo::detail::sBufferSize == 0);
  // A mask before a live register is written to the stream with it.
  material::capture_begin();
  fifo::write_bp_reg(bp(0xFE, 0x0000FF));
  fifo::write_bp_reg(bp(0x80, 0x000001));
  assert(material::capture_end() == 0); // nothing captured
  assert(fifo::detail::sBufferSize == 10 && be32(fifo::detail::sBufferData + 1) == bp(0xFE, 0x0000FF) &&
         be32(fifo::detail::sBufferData + 6) == bp(0x80, 0x000001));

  // 0xE0-0xE7 hold a TEV colour register or a K colour (bit 23): two entries.
  fifo::detail::sBufferSize = 0;
  material::capture_begin();
  fifo::write_bp_reg(bp(0xE0, 0x000010));
  fifo::write_bp_reg(bp(0xE0, 0x800020));
  const auto* rk = material::find(material::capture_end());
  assert(rk && rk->entries.size() == 2 && rk->entries[0].value == 0x000010 && rk->entries[1].value == 0x800020);

  // Inside a display list nothing is captured.
  fifo::detail::sInDisplayList = true;
  material::capture_begin();
  assert(!material::capturing());
  fifo::detail::sInDisplayList = false;

  const auto s = material::stats();
  assert(s.records == 3 && s.captures == 4);
  // Two blocks with the same weighted hash must stay distinct. In the
  // second block, increasing the first BP value by 3 offsets a decrease
  // of 1 in the second value, which has weight 3. Both masks are full.
  uint32_t collision[2];
  for (unsigned repeat = 0; repeat < 2; ++repeat) {
    for (unsigned i = 0; i < 2; ++i) {
      const uint64_t writes = material::stats().writes;
      material::capture_begin();
      fifo::write_bp_reg(bp(0xC0, 8 + 3 * i));
      fifo::write_bp_reg(bp(0xC1, 8 - i));
      assert(material::stats().writes == writes + 2);
      const uint32_t id = material::capture_end();
      assert(material::stats().writes == writes + 2);
      assert(id && material::find(id)->entries[0].value == 8 + 3 * i);
      if (!repeat) collision[i] = id;
      else assert(collision[i] == id);
    }
    assert(collision[0] != collision[1]);
  }
  const uint64_t beforeRestart = material::stats().writes;
  material::capture_begin();
  fifo::write_bp_reg(bp(0x40, 1));
  fifo::write_bp_reg(bp(0x40, 2));
  material::capture_begin();
  assert(material::capture_end() == 0);
  assert(material::stats().writes == beforeRestart + 2);
  mixed_blocks();
  std::puts("material records: PASS");
  return 0;
}
