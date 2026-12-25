#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace aurora::gx {
// A periodic, wind-biased height field. Integer wave numbers and wrapped
// differences keep the slope and curvature continuous across tile edges.
// Generate once on first use. No disc asset or per-frame upload is needed.
struct WaterMap {
  static constexpr uint32_t Side = 128;
  static constexpr uint32_t Levels = 8;
  using Pixel = std::array<uint8_t, 4>;
  std::vector<Pixel> pixels;

  WaterMap() : pixels(Side * Side) {
    std::array<float, Side> sine{};
    for (unsigned i = 0; i < Side; ++i) sine[i] = std::sin(6.283185307f * i / Side);
    std::vector<float> height(Side * Side);
    uint32_t seed = 131;
    const auto random = [&seed]() {
      seed = seed * 1664525u + 1013904223u;
      return seed >> 16;
    };
    for (int wave = 0; wave < 64; ++wave) {
      const int z = 3 + int(random() % 19);
      const int x = int(random() % (z * 2 + 7)) - z - 3;
      const unsigned phase = random();
      const float amplitude = 1.f / std::sqrt(float(x * x + z * z));
      for (unsigned j = 0; j < Side; ++j) {
        for (unsigned i = 0; i < Side; ++i)
          height[j * Side + i] += amplitude * sine[(phase + x * i + z * j) & (Side - 1)];
      }
    }
    const auto h = [&](unsigned x, unsigned z) {
      return height[(z & (Side - 1)) * Side + (x & (Side - 1))];
    };
    const auto pack = [](float x) { return uint8_t(std::clamp(128.f + x, 0.f, 255.f)); };
    for (unsigned j = 0; j < Side; ++j) {
      for (unsigned i = 0; i < Side; ++i) {
        const float l = h(i - 1, j), r = h(i + 1, j);
        const float u = h(i, j - 1), d = h(i, j + 1);
        const float y = h(i, j);
        pixels[j * Side + i] = {pack((l - r) * 125.f), pack((u - d) * 85.f),
                                pack(y * 83.f), pack((4.f * y - l - r - u - d) * 120.f)};
      }
    }
  }

  void downsample(unsigned size) {
    for (unsigned y = 0; y < size / 2; ++y) {
      for (unsigned x = 0; x < size / 2; ++x) {
        const auto* src = pixels.data() + 2 * (y * size + x);
        auto& dst = pixels[y * (size / 2) + x];
        for (unsigned i = 0; i < 4; ++i)
          dst[i] = uint8_t((src[0][i] + src[1][i] + src[size][i] + src[size + 1][i] + 2) / 4);
      }
    }
  }
};
} // namespace aurora::gx
