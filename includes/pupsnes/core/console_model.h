#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace pupsnes {

enum class ConsoleModel : uint8_t { kThreeChip, kEarlyThreeChip, kOneChip };

struct ConsoleModelInfo {
  ConsoleModel model;
  const char* label;
  std::string_view setting;
  uint8_t cpu_version;
  uint8_t ppu1_version;
  uint8_t ppu2_version;
  bool inidisp_early_blank_blocks_obj_fetch;
};

// See https://snes.nesdev.org/wiki/Version_differences. Late 3-chip and
// 1-CHIP hardware share 2/1/3; the version nibbles don't identify the board.
inline constexpr std::array<ConsoleModelInfo, 3> kConsoleModels{{
    {ConsoleModel::kThreeChip, "3-chip (2/1/3)", "3chip", 2U, 1U, 3U, true},
    {ConsoleModel::kEarlyThreeChip, "Early 3-chip (1/1/1)", "early-3chip", 1U, 1U, 1U, true},
    {ConsoleModel::kOneChip, "1-CHIP (2/1/3)", "1chip", 2U, 1U, 3U, false},
}};

[[nodiscard]] constexpr const ConsoleModelInfo& GetConsoleModelInfo(ConsoleModel model) {
  for (const auto& info : kConsoleModels) {
    if (info.model == model) return info;
  }
  return kConsoleModels.front();
}

[[nodiscard]] constexpr std::optional<ConsoleModel> ParseConsoleModel(std::string_view setting) {
  for (const auto& info : kConsoleModels) {
    if (info.setting == setting) return info.model;
  }
  return std::nullopt;
}

}  // namespace pupsnes
