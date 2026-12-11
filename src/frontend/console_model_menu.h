#pragma once

#include "imgui.h"
#include "pupsnes/core/snes.h"

namespace pupsnes::frontend {

inline bool RenderConsoleModelMenu(SNES& snes) {
  if (!ImGui::BeginMenu("Console model")) return false;

  bool changed = false;
  for (const auto& info : kConsoleModels) {
    const bool selected = info.model == snes.GetConsoleModelPending();
    if (ImGui::MenuItem(info.label, nullptr, selected) && !selected) {
      snes.SetConsoleModelPending(info.model);
      changed = true;
    }
  }
  ImGui::Separator();
  ImGui::TextDisabled("Active: %s", GetConsoleModelInfo(snes.GetConsoleModelLive()).label);
  if (snes.GetConsoleModelPending() != snes.GetConsoleModelLive()) {
    ImGui::TextDisabled("Applies on reset or ROM load");
  }
  ImGui::EndMenu();
  return changed;
}

}  // namespace pupsnes::frontend
