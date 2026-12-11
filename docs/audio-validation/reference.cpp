// Standalone snes_spc 0.9.0 driver for the little-endian validation host.
// Build against the upstream checkout only, outside the PupSNES build.
#include <SNES_SPC.h>

#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <string_view>

int main(int argc, char** argv) {
  static_assert(std::endian::native == std::endian::little && sizeof(short) == 2);
  if (argc != 3) return 1;
  const std::string_view duration(argv[2]);
  int seconds = 0;
  const auto end = duration.data() + duration.size();
  const auto parsed = std::from_chars(duration.data(), end, seconds);
  if (parsed.ec != std::errc{} || parsed.ptr != end || seconds < 1 || seconds > 600) return 1;

  SNES_SPC spc{};
  std::array<char, SNES_SPC::spc_file_size> snapshot{};
  std::ifstream input(argv[1], std::ios::binary);
  input.read(snapshot.data(), snapshot.size());
  if (input.bad() || spc.init() || spc.load_spc(snapshot.data(), input.gcount())) return 1;
  spc.clear_echo();

  std::array<short, 2 * SNES_SPC::sample_rate> pcm{};
  if (spc.play(8, pcm.data())) return 1;  // Discard four buffered stereo frames.
  for (int i = 0; i < seconds; ++i) {
    if (spc.play(pcm.size(), pcm.data())) return 1;
    if (std::fwrite(pcm.data(), sizeof(short), pcm.size(), stdout) != pcm.size()) return 1;
  }
  return std::fflush(stdout) == 0 ? 0 : 1;
}
