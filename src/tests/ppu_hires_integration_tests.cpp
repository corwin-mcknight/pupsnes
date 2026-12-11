#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#include "pupsnes/core/snes.h"
#include "pupsnes/hw/sppu/ppu.h"
#include "pupsnes/tools/trace_runner.h"

namespace {

// Independent scene description. No tilemap, plane, or PPU helpers.
uint16_t ExpectedSample(unsigned mode, uint32_t x, uint32_t y, bool woven) {
  uint32_t u = x + 6U;
  uint32_t v = y + (woven ? 4U : 3U);
  if (mode == 6U && u >= 16U) {
    const auto lookup = u / 16U - 1U;
    if (lookup % 2U == 0U) u += 32U;
    if (lookup % 4U >= 2U) v += 7U;
  }
  const auto column = u / 16U;
  const auto height = mode == 6U ? 16U : 8U;
  if (column % 4U >= 2U) u ^= 15U;
  if ((v / height) % 2U != 0U) v ^= height - 1U;
  const auto ink = u % 2U + 2U * ((u / 8U) % 2U) + 4U * (v % 2U) + 8U * ((v % height) / 8U);
  auto index = ink == 0U ? 0U : 16U * (1U + column % 2U) + ink;
  if (mode == 5U && (ink == 0U || column % 8U < 4U)) index = 5U + (x / 8U) % 2U;
  return static_cast<uint16_t>(index % 32U + 256U * (index / 16U) + 4096U * (index % 8U));
}
}  // namespace

TEST_CASE("Hires ROMs match the full priority, flip, fine scroll and offset patterns",
          "[unit][ppu][integration][hires]") {
  struct Scene {
    unsigned mode;
    bool woven;
    const char* name;
  };
  for (const auto& [mode, woven, name] :
       {Scene{5U, false, "ppu_mode5.sfc"}, Scene{6U, false, "ppu_mode6.sfc"}, Scene{5U, true, "ppu_mode5i.sfc"}}) {
    CAPTURE(name);
    std::ifstream input(std::filesystem::path(PUPSNES_TEST_ROM_DIR) / name, std::ios::binary);
    REQUIRE(input.good());
    const std::vector<uint8_t> rom{std::istreambuf_iterator<char>(input), {}};
    pupsnes::SNES snes;
    REQUIRE(snes.LoadRom(rom).ok);
    snes.Reset();
    std::vector<pupsnes::TimeMasterT> boundaries;
    snes.SetFrameReadyCallback(
        [&](const pupsnes::FrameBufferView&) { boundaries.push_back(snes.GetPpu().GetCursor().local_time); });
    const auto error = pupsnes::tools::DriveMachineToMasterTime(snes, (5U * 262U + 2U) * 1364U);
    INFO(error.value_or(""));
    REQUIRE_FALSE(error.has_value());
    const auto view = snes.GetPpu().BuildFrontView();
    REQUIRE(view.width == 512U);
    REQUIRE(view.height == (woven ? 448U : 224U));
    REQUIRE(boundaries.size() == 5U);
    if (woven) {
      REQUIRE(boundaries[2] - boundaries[1] == 263U * 1364U);
      REQUIRE(boundaries[3] - boundaries[2] == 262U * 1364U);
      REQUIRE(boundaries[4] - boundaries[3] == 263U * 1364U);
    }
    for (uint32_t y = 0; y < view.height; ++y) {
      for (uint32_t x = 0; x < view.width; ++x) {
        const auto sample = view.pixels[y * view.stride + x];
        if (sample != ExpectedSample(mode, x, y, woven)) {
          CAPTURE(x, y);
          REQUIRE(sample == ExpectedSample(mode, x, y, woven));
        }
      }
    }
  }
}

TEST_CASE("Both frontend fits preserve display geometry across sample densities", "[unit][ppu][hires]") {
  using pupsnes::sppu::FitDisplay;
  for (auto width : {256U, 512U}) {
    for (auto height : {224U, 448U}) {
      const auto fit = FitDisplay(width, height, 1024.0F, 672.0F, false);
      REQUIRE(fit.width == 768.0F);
      REQUIRE(fit.height == 672.0F);
      const auto small = FitDisplay(width, height, 128.0F, 200.0F, true);
      REQUIRE(small.width == 128.0F);
      REQUIRE(small.height == 112.0F);
    }
  }
  const auto overscan = FitDisplay(512U, 478U, 900.0F, 600.0F, true);
  REQUIRE(overscan.width == 512.0F);
  REQUIRE(overscan.height == 478.0F);
}
