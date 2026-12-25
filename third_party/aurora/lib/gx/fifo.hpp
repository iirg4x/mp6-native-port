#pragma once

#include "../internal.hpp"

#include <cstring>

namespace aurora::gx::fifo {

namespace detail {
extern uint8_t* sBufferData;
extern uint32_t sBufferSize;
extern uint32_t sBufferCapacity;
extern bool sInDisplayList;
extern uint8_t* sDlBuffer;
extern uint32_t sDlSize;
extern uint32_t sDlWritePos;
} // namespace detail

void init();

// Out-of-line slow path: grows internal buffer then appends data
void write_data_grow(const void* data, uint32_t length);

inline void write_data(const void* data, const uint32_t length) {
  if (!detail::sInDisplayList)
    LIKELY {
      if (detail::sBufferSize + length <= detail::sBufferCapacity)
        LIKELY {
          std::memcpy(detail::sBufferData + detail::sBufferSize, data, length);
          detail::sBufferSize += length;
          return;
        }
      write_data_grow(data, length);
    }
  else if (detail::sDlWritePos + length <= detail::sDlSize) {
    std::memcpy(detail::sDlBuffer + detail::sDlWritePos, data, length);
    detail::sDlWritePos += length;
  }
}

inline void write_u8(const uint8_t val) {
  if (!detail::sInDisplayList)
    LIKELY {
      if (detail::sBufferSize < detail::sBufferCapacity)
        LIKELY {
          detail::sBufferData[detail::sBufferSize++] = val;
          return;
        }
      write_data_grow(&val, 1);
    }
  else if (detail::sDlWritePos < detail::sDlSize) {
    detail::sDlBuffer[detail::sDlWritePos++] = val;
  }
}

inline void write_u16(const uint16_t val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

inline void write_u32(const uint32_t val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

inline void write_u64(const uint64_t val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

inline void write_f32(const float val) {
  const auto out = bswap(val);
  write_data(&out, sizeof(out));
}

// [MP6] BP and XF register writes. While a material block is captured
// (lib/gx/material.hpp), writes to material registers are kept for its
// record instead of entering the stream.
namespace detail {
extern bool sMaterialCapture;
} // namespace detail
} // namespace aurora::gx::fifo
namespace aurora::gx::material {
bool capture_bp(uint32_t value) noexcept;
bool capture_xf(uint32_t reg, uint32_t value) noexcept;
} // namespace aurora::gx::material
namespace aurora::gx::fifo {

inline void write_bp_reg(const uint32_t value) {
  if (detail::sMaterialCapture)
    UNLIKELY {
      if (material::capture_bp(value)) return;
    }
  write_u8(0x61);
  write_u32(value);
}

inline void write_xf_reg(const uint32_t reg, const uint32_t value) {
  if (detail::sMaterialCapture)
    UNLIKELY {
      if (material::capture_xf(reg, value)) return;
    }
  write_u8(0x10);
  write_u32(0x1000 + reg);
  write_u32(value);
}

// Overwrites a u32 previously written to the FIFO buffer at the given offset.
// Not valid during display list recording.
void patch_u32(uint32_t offset, uint32_t val);

// Display list recording
void begin_display_list(uint8_t* buf, uint32_t size);
uint32_t end_display_list();
bool in_display_list();

// Drain the internal FIFO buffer through the command processor
void drain();
// [MP6] While set, a decode applies every state change and steps over the
// draws: their vertices are not placed and no draw command is made.
void set_skip_draws(bool skip) noexcept;
// [MP6] The command just written reads what was drawn before it (a texture
// copy, an offscreen target, a depth snapshot, a foreground capture): the
// draws written so far are not to be stepped over.
void note_read() noexcept;
// A display list was written into the buffer: it may hold such a command.
void note_display_list() noexcept;
// The frame's last decode. Everything up to the last reading command is
// decoded as usual; `maySkip` is then asked once, and if it agrees the draws
// after it are stepped over.
void drain_frame_end(bool (*maySkip)() noexcept);

// Internal buffer inspection
const uint8_t* get_buffer_data();
uint32_t get_buffer_size();
void clear_buffer();

} // namespace aurora::gx::fifo
