#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

// Canonical SNES PPU output conversion. The PPU emits BGR555 (5:5:5) pixels;
// every front-end (emulator window, debugger preview, screenshot tool) needs to
// expand those to 8-bit-per-channel for display or file output. Keeping the
// conversion here means a colour/gamma/brightness correctness fix lands in
// exactly one place instead of drifting across three reimplementations.

namespace pupsnes::sppu {

inline constexpr std::size_t kMaxLogicalPixels = 512U * 478U;

// High resolution doubles sample density within the same display area.
constexpr uint32_t DisplayLines(uint32_t height) { return height > 239U ? height / 2U : height; }
struct DisplaySize {
  float width;
  float height;
};

// Fit in square low-resolution pixels. For integer scaling use a doubled
// grid whenever either axis has extra samples. A small viewport still fits.
constexpr DisplaySize FitDisplay(uint32_t width, uint32_t height, float available_w, float available_h,
                                 bool integer_scale) {
  const float density = (width == 512U || height > 239U) ? 2.0F : 1.0F;
  const float w = 256.0F * density;
  const float h = static_cast<float>(DisplayLines(height)) * density;
  float scale = std::min(available_w / w, available_h / h);
  if (integer_scale && scale >= 1.0F) scale = static_cast<float>(static_cast<int>(scale));
  return {w * scale, h * scale};
}

// 5-to-8 bit expansion: replicate the high bits into the low bits so the 5-bit
// value 31 maps to 255, not 248. The low 5 bits of `v5` are used; higher bits
// are ignored, so callers may pass an unshifted/unmasked channel field.
constexpr uint32_t Expand5To8(uint32_t v5) {
  const uint32_t c = v5 & 0x1FU;
  return (c << 3U) | (c >> 2U);
}

// Convert a BGR555 pixel to packed little-endian RGBA8 ([R][G][B][A] in memory).
// IM_COL32 and glTexSubImage2D(GL_RGBA, GL_UNSIGNED_BYTE) both expect this byte
// order on little-endian hosts.
constexpr uint32_t Bgr555ToRgba8(uint16_t c) {
  const uint32_t r = Expand5To8(static_cast<uint32_t>(c));
  const uint32_t g = Expand5To8(static_cast<uint32_t>(c) >> 5U);
  const uint32_t b = Expand5To8(static_cast<uint32_t>(c) >> 10U);
  return r | (g << 8U) | (b << 16U) | (0xFFU << 24U);
}

}  // namespace pupsnes::sppu
