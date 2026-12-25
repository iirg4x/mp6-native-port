#pragma once

// [MP6] Material records: the game's material builders run as before, but the
// registers they set for a material (TEV stages, swap table, K colours,
// colour registers, alpha compare, blend, z mode, cull and stage counts,
// colour channels, texture coordinate generation) are kept out of the command
// stream. Each distinct set becomes a record once: its registers coalesced to
// one entry each, in the order of their last write, masks composed. The
// stream carries GX2_SET_MATERIAL and the record's handle; the decoder
// applies the entries through the same register handlers, so the state that
// results is the state the commands would have left.
//
// Everything else the material block writes (texture loads, texture and
// position matrices, lights, vertex arrays and formats, texture coordinate
// scale, fog) still goes into the stream where it was written. Those
// registers update other state fields than the captured ones, so moving the
// captured writes to the end of the block does not change what any draw sees.

#include <cstdint>
#include <vector>

namespace aurora::gx::material {

struct Entry {
  // Fill the two bytes of alignment padding so the complete entry can
  // be compared at once. BP and XF still carry eight-bit register IDs.
  uint16_t xf;    // 0: BP register, 1: XF register (0x1000 + reg)
  uint16_t reg;
  uint32_t mask;  // BP: bits written (0x00FFFFFF unless a mask register preceded); XF: unused
  uint32_t value; // BP: the 24 data bits; XF: the register value
};

struct Record {
  std::vector<Entry> entries;
  // BP z mode (0x40) and blend/colour mode (0x41) as the record leaves them,
  // for stream readers that follow those registers (frame interpolation's
  // scanner): register = (register & ~mask) | (value & mask).
  uint32_t zmode = 0, zmask = 0, cmode0 = 0, cmask = 0;
};

// Game thread. Between begin and end, material register writes are captured.
void capture_begin() noexcept;
bool capturing() noexcept;
// Ends the capture. Returns the record's handle (0 when nothing was captured;
// when no record can be made, the captured writes are written to the stream
// as ordinary commands and 0 is returned).
uint32_t capture_end() noexcept;

// Any thread. Records are immutable once made and are never freed.
const Record* find(uint32_t handle) noexcept;

// Called by the BP/XF write paths while capturing (fifo.hpp). True when the
// write was taken; false when it is to be written to the stream.
bool capture_bp(uint32_t value) noexcept;
bool capture_xf(uint32_t reg, uint32_t value) noexcept;

// The registers a material record may hold.
bool bp_is_material(uint32_t reg) noexcept;
bool xf_is_material(uint32_t reg) noexcept;

struct Stats {
  uint64_t records = 0;   // distinct records made
  uint64_t captures = 0;  // material blocks captured
  uint64_t entries = 0;   // entries in all records made
  uint64_t writes = 0;    // register writes captured
  uint64_t overflow = 0;  // blocks written to the stream because the registry was full
};
Stats stats() noexcept;

} // namespace aurora::gx::material
