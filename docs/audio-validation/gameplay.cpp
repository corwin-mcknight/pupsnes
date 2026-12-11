// Optional private-ROM probe. Compile once per core (see README.md).
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

#ifdef USE_SNES9X
#include "libretro.h"
#else
#include "pupsnes/core/snes.h"
#include "pupsnes/hw/input/joypad.h"
#include "pupsnes/memory/wram.h"
#include "pupsnes/tools/trace_runner.h"
#endif

namespace {
bool start, b;
std::vector<int16_t> pcm;
constexpr int kJump = 2100;
}  // namespace

int main(int argc, char** argv) {
  if (argc != 4) return 1;
  const std::string_view run(argv[2]);
  if (run != "boot" && run != "idle" && run != "jump") return 1;
  std::ifstream input(argv[1], std::ios::binary);
  std::vector<uint8_t> rom{std::istreambuf_iterator<char>(input), {}};
  if (rom.empty()) return 1;
#ifdef USE_SNES9X
  retro_set_environment([](unsigned cmd, void*) { return cmd == RETRO_ENVIRONMENT_SET_PIXEL_FORMAT; });
  retro_set_video_refresh([](const void*, unsigned, unsigned, size_t) {});
  retro_set_input_poll([] {});
  retro_set_input_state([](unsigned port, unsigned device, unsigned, unsigned id) -> int16_t {
    return port == 0 && device == RETRO_DEVICE_JOYPAD &&
           ((id == RETRO_DEVICE_ID_JOYPAD_START && start) || (id == RETRO_DEVICE_ID_JOYPAD_B && b));
  });
  retro_set_audio_sample_batch([](const int16_t* samples, size_t count) {
    pcm.insert(pcm.end(), samples, samples + 2 * count);
    return count;
  });
  retro_init();
  retro_game_info game{argv[1], rom.data(), rom.size(), nullptr};
  if (!retro_load_game(&game)) return 1;
  retro_system_av_info av{};
  retro_get_system_av_info(&av);
  if (av.timing.sample_rate != 32040) return 1;
  auto* ram = static_cast<uint8_t*>(retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM));
  auto peek = [&](unsigned addr) { return ram[addr]; };
#else
  pupsnes::StripSmcCopierHeader(rom);
  pupsnes::SNES snes;
  snes.SetSdspModePending(pupsnes::SdspMode::kAccurate);
  snes.SetSdspBackendPending(pupsnes::SdspBackend::kThirdParty);
  if (!snes.LoadRom(rom).ok) return 1;
  snes.Reset();
  snes.SetAudioSampleCallback([](int16_t left, int16_t right) {
    pcm.push_back(left);
    pcm.push_back(right);
  });
  auto peek = [&](unsigned addr) { return snes.GetWram().Peek(addr); };
#endif
  int first_motion = -1;
  for (int f = 0; f < kJump + 60; ++f) {
    start = run != "boot" && f >= 180 && f < 540 && f % 60 < 6;
    b = run != "boot" &&
        ((f >= 1380 && f < 1386) || (f >= 1800 && f < 1806) || (run == "jump" && f >= kJump && f < kJump + 12));
    if (f == kJump) std::fprintf(stderr, "event %zu\n", pcm.size() / 2);
#ifdef USE_SNES9X
    retro_run();
#else
    using Button = pupsnes::Joypad::Button;
    snes.GetJoypad().SetButton(Button::kStart, start);
    snes.GetJoypad().SetButton(Button::kB, b);
    if (auto error = pupsnes::tools::DriveMachineToMasterTime(snes, (f + 1) * pupsnes::tools::kMasterCyclesPerFrame)) {
      std::fprintf(stderr, "%s\n", error->c_str());
      return 1;
    }
#endif
    // Check game state independently of the audio. The boot control runs the title demo.
    if (run != "boot" && f >= kJump - 1) {
      if (peek(0x100) != 0x14) return 1;
      if ((f == kJump - 1 || f == kJump + 30 || run == "idle") && peek(0x96) != 0x60) return 1;
      if (peek(0x96) < 0x60 && first_motion == -1) first_motion = f;
    }
  }
#ifdef USE_SNES9X
  retro_unload_game();
  retro_deinit();
#endif
  if (run == "jump" && (first_motion < kJump || first_motion > kJump + 4)) return 1;
  std::fprintf(stderr, "motion %d\n", first_motion);
  auto* out = std::fopen(argv[3], "wbx");
  if (!out) return 1;
  const auto written = std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), out);
  return std::fclose(out) != 0 || written != pcm.size();
}
