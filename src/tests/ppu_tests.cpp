#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <vector>

#include "pupsnes/core/scheduler.h"
#include "pupsnes/core/snes.h"
#include "pupsnes/hw/5a22/cpu_mmio.h"
#include "pupsnes/hw/sppu/ppu.h"
#include "pupsnes/hw/sppu/ppu_regs.h"
#include "pupsnes/memory/systembus.h"
#include "pupsnes/tools/trace_runner.h"

// PPU register / port behavior tests. Every test goes through the SystemBus
// so it exercises the real lazy-replay path: writes enqueue without catch-up,
// reads force a catch-up Tick that drains the log before sampling state.
//
// SNES-internal bus address for a PPU register: upper 8 bits = 0, middle 8 =
// $21 (the B-bus page), low 8 = the register offset. That resolves to the PPU
// device via SystemBus::MapPage done inside SNES::SNES().

using namespace pupsnes;  // NOLINT(google-build-using-namespace)

namespace {

void BusWrite(SNES& snes, SnesAddrT address, uint8_t data, TimeMasterT now) {
  BusPlan plan = snes.system_bus->Plan(address, BusAccessType::kWrite, data);
  REQUIRE(plan.outcome == BusPlanOutcome::kInlineComplete);
  (void)snes.system_bus->Follow(plan, now, 0);
}

[[nodiscard]] BusFollowResult BusRead(SNES& snes, SnesAddrT address, TimeMasterT now) {
  BusPlan plan = snes.system_bus->Plan(address, BusAccessType::kRead);
  REQUIRE(plan.outcome == BusPlanOutcome::kInlineComplete);
  return snes.system_bus->Follow(plan, now, 0);
}

}  // namespace

TEST_CASE("PPU Reset leaves INIDISP in forced-blank with brightness 0", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  REQUIRE(ppu.IsForcedBlank());
  REQUIRE(ppu.GetBrightness() == 0);
  REQUIRE(ppu.IsOverscan() == false);
  REQUIRE(ppu.GetPendingWriteCount() == 0);
  REQUIRE(ppu.GetOphct() == 0x01FFU);
  REQUIRE(ppu.GetOpvct() == 0x01FFU);
  REQUIRE(ppu.GetM7Product() == 0x000001U);
}

TEST_CASE("INIDISP write queues, decoded only after a read catches up", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // Disable forced blank, brightness = 0xF.
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, /*now=*/100);
  REQUIRE(ppu.GetPendingWriteCount() == 1);
  // Decoded fields still carry the reset defaults — writes don't force
  // catch-up under the lazy-replay rule.
  REQUIRE(ppu.IsForcedBlank());
  REQUIRE(ppu.GetBrightness() == 0);

  // Any read of a PPU register triggers catch-up, which drains the log.
  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/200);

  REQUIRE(ppu.IsForcedBlank() == false);
  REQUIRE(ppu.GetBrightness() == 0x0F);
  REQUIRE(ppu.GetPendingWriteCount() == 0);
}

TEST_CASE("INIDISP write renders its first dot from the preceding bus byte", "[unit][ppu][inidisp]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();

  // Backdrop (CGRAM word 0) is white, so brightness and blanking are visible.
  const auto scene = [&snes]() {
    snes.GetPpu().Reset();
    BusWrite(snes, sppu::regs::kCgAdd, 0, /*now=*/0);
    BusWrite(snes, sppu::regs::kCgData, 0xFF, /*now=*/1);
    BusWrite(snes, sppu::regs::kCgData, 0x7F, /*now=*/2);
  };
  const auto pixel = [&ppu](uint32_t h, uint32_t v) {
    return ppu.GetBackBuffer()[static_cast<std::size_t>(v) * sppu::regs::kFrameBufferWidth + h];
  };
  // Dot 100 of line 40 is inside the visible window and late enough that no
  // earlier write can be replayed to the same dot.
  const TimeMasterT dot_cycle = 40U * sppu::regs::kNormalLineCycles + 100U * 4U;

  SECTION("brightness: stale 0xF lasts one dot, written 0 follows") {
    scene();
    BusWrite(snes, sppu::regs::kInidisp, 0x0F, /*now=*/10);
    // Leave 0x0F on the data bus, then write brightness 0 at dot 100.
    BusWrite(snes, 0x7E0000, 0x0F, dot_cycle - 8U);
    BusWrite(snes, sppu::regs::kInidisp, 0x00, dot_cycle);
    ppu.CatchUpTo(dot_cycle + 12U);
    REQUIRE(pixel(100, 40) == 0x7FFFU);
    REQUIRE(pixel(101, 40) == Ppu::BrightnessScale(0x7FFFU, 0));
  }

  SECTION("blanking: stale blank bit hides one dot of an unblanked write") {
    scene();
    BusWrite(snes, 0x7E0000, 0x8F, dot_cycle - 8U);
    BusWrite(snes, sppu::regs::kInidisp, 0x0F, dot_cycle);
    ppu.CatchUpTo(dot_cycle + 12U);
    REQUIRE(pixel(100, 40) == 0x0000U);
    REQUIRE(pixel(101, 40) == 0x7FFFU);
  }

  SECTION("blanking: stale clear bit shows one dot of a blanked write") {
    scene();
    BusWrite(snes, sppu::regs::kInidisp, 0x0F, /*now=*/10);
    BusWrite(snes, 0x7E0000, 0x0F, dot_cycle - 8U);
    BusWrite(snes, sppu::regs::kInidisp, 0x8F, dot_cycle);
    ppu.CatchUpTo(dot_cycle + 12U);
    REQUIRE(pixel(100, 40) == 0x7FFFU);
    REQUIRE(pixel(101, 40) == 0x0000U);
  }
}

TEST_CASE("SETINI bit 2 decodes overscan flag", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  BusWrite(snes, sppu::regs::kSetini, sppu::regs::kSetiniOverscanMask, /*now=*/10);
  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/20);
  REQUIRE(ppu.IsOverscan());

  BusWrite(snes, sppu::regs::kSetini, 0x00, /*now=*/30);
  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/40);
  REQUIRE(ppu.IsOverscan() == false);
}

TEST_CASE("Write-only PPU reads select PPU1 or CPU open bus by address", "[unit][ppu]") {
  SNES snes;
  TimeMasterT now = 0;
  BusWrite(snes, sppu::regs::kM7A, 0xD6, now++);
  BusWrite(snes, sppu::regs::kM7A, 0, now++);
  BusWrite(snes, sppu::regs::kM7B, 1, now++);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, now++).data == 0xD6);
  REQUIRE(BusRead(snes, sppu::regs::kStat78, now++).data == 0x03);

  constexpr std::array<uint16_t, 18> kPpu1Ports{0x2104, 0x2105, 0x2106, 0x2108, 0x2109, 0x210A, 0x2114, 0x2115, 0x2116,
                                                0x2118, 0x2119, 0x211A, 0x2124, 0x2125, 0x2126, 0x2128, 0x2129, 0x212A};
  for (uint16_t reg = 0x2100; reg <= 0x2133; ++reg) {
    CAPTURE(reg);
    BusWrite(snes, sppu::regs::kVmain, 0xA5, now++);
    const bool ppu1 = std::find(kPpu1Ports.begin(), kPpu1Ports.end(), reg) != kPpu1Ports.end();
    REQUIRE(BusRead(snes, reg, now++).data == (ppu1 ? 0xD6 : 0xA5));
  }
  REQUIRE(BusRead(snes, sppu::regs::kStat77, now++).data == 0x11);
  BusWrite(snes, 0x7E0000, 0x00, now++);
  REQUIRE(BusRead(snes, sppu::regs::kVmain, now++).data == 0x11);
  REQUIRE(BusRead(snes, sppu::regs::kInidisp, now++).data == 0x11);
}

TEST_CASE("CGDATA write-twice stores 15-bit word and auto-increments CGADD", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // Target CGRAM word #5. Two CGDATA writes (low then high) commit one word.
  BusWrite(snes, sppu::regs::kCgAdd, 5, /*now=*/0);
  BusWrite(snes, sppu::regs::kCgData, 0x34, /*now=*/1);  // low byte
  BusWrite(snes, sppu::regs::kCgData, 0xFF, /*now=*/2);  // high byte; bit 7 dropped

  // Drain via any read.
  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/3);

  // Low byte of [5] should be 0x34; high byte is 0xFF masked to 0x7F. Read
  // RDCGRAM twice: low, high. CGADD wrapped back to 5 after the write
  // committed one word, so CGADD is now 6. Rewind to 5 to read back.
  BusWrite(snes, sppu::regs::kCgAdd, 5, /*now=*/4);

  BusFollowResult low = BusRead(snes, sppu::regs::kRdCgram, /*now=*/5);
  BusFollowResult high = BusRead(snes, sppu::regs::kRdCgram, /*now=*/6);

  REQUIRE(low.data == 0x34);
  REQUIRE(high.data == 0x7F);  // 0xFF with bit 7 cleared
}

TEST_CASE("Writing CGADD resets the CGDATA write-twice latch", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  BusWrite(snes, sppu::regs::kCgAdd, 1, /*now=*/0);
  BusWrite(snes, sppu::regs::kCgData, 0x11, /*now=*/1);  // low byte latched
  // Interrupt the write-twice by setting CGADD again.
  BusWrite(snes, sppu::regs::kCgAdd, 2, /*now=*/2);
  // Next CGDATA write should start from the low byte again at CGADD=2.
  BusWrite(snes, sppu::regs::kCgData, 0x44, /*now=*/3);
  BusWrite(snes, sppu::regs::kCgData, 0x55, /*now=*/4);

  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/5);  // drain

  // CGRAM[2] should be 0x5544; CGRAM[1] should be untouched (still 0).
  BusWrite(snes, sppu::regs::kCgAdd, 2, /*now=*/6);
  BusFollowResult low = BusRead(snes, sppu::regs::kRdCgram, /*now=*/7);
  BusFollowResult high = BusRead(snes, sppu::regs::kRdCgram, /*now=*/8);
  REQUIRE(low.data == 0x44);
  REQUIRE(high.data == 0x55);

  BusWrite(snes, sppu::regs::kCgAdd, 1, /*now=*/9);
  BusFollowResult orig_low = BusRead(snes, sppu::regs::kRdCgram, /*now=*/10);
  REQUIRE(orig_low.data == 0x00);
  (void)ppu;
}

TEST_CASE("VMDATA increments VMADD on the configured port only", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // VMAIN: step=1, no translation, increment on $2118 (low) write.
  BusWrite(snes, sppu::regs::kVmain, 0x00, /*now=*/0);
  BusWrite(snes, sppu::regs::kVmAddL, 0x00, /*now=*/1);
  BusWrite(snes, sppu::regs::kVmAddH, 0x00, /*now=*/2);

  // Write low byte → VMADD should advance to 1.
  BusWrite(snes, sppu::regs::kVmDataL, 0xAA, /*now=*/3);
  // Write high byte of the new address → should NOT advance (because the
  // configured increment port is the low one). The high-byte write lands at
  // the high half of word 1.
  BusWrite(snes, sppu::regs::kVmDataH, 0xBB, /*now=*/4);

  // Now flip VMAIN to increment on $2119.
  BusWrite(snes, sppu::regs::kVmain, 0x80, /*now=*/5);
  BusWrite(snes, sppu::regs::kVmDataL, 0xCC, /*now=*/6);  // low: no increment
  BusWrite(snes, sppu::regs::kVmDataH, 0xDD, /*now=*/7);  // high: increments

  // Drain and verify by reading via the prefetch mechanism. Reset VMADD to
  // verify the writes took effect at the right byte offsets.
  BusWrite(snes, sppu::regs::kVmAddL, 0x00, /*now=*/8);
  BusWrite(snes, sppu::regs::kVmAddH, 0x00, /*now=*/9);
  // After the $2117 write, the PPU prefetches word 0. Read it via RDVRAML/H.
  BusFollowResult word0_lo = BusRead(snes, sppu::regs::kRdVramL, /*now=*/10);
  BusFollowResult word0_hi = BusRead(snes, sppu::regs::kRdVramH, /*now=*/11);

  REQUIRE(word0_lo.data == 0xAA);
  REQUIRE(word0_hi.data == 0x00);  // high byte of word 0 never written
  (void)ppu;
}

TEST_CASE("RDVRAM honors the prefetch-buffer quirk", "[unit][ppu]") {
  // Real SNES quirk: the prefetch buffer refills from `vram[VMADDR]` BEFORE
  // the post-read increment. The returned byte always trails by one step.
  //
  //   After VMADDR write: prefetch = vram[VMADDR]          (pre-loaded)
  //   RDVRAM*  → return prefetch; if port matches inc bit:
  //              prefetch = vram[VMADDR]   (refill at current VMADDR)
  //              VMADDR += step            (then increment)
  //
  // The concrete observable symptom: with step=1 starting at VMADDR=0 and
  // increment-on-high, you need TWO RDVRAMH reads before the first RDVRAML
  // read returns word 1's low byte.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // Seed: word 0 = 0xCAFE, word 1 = 0xBABE. Use increment-on-high to write.
  BusWrite(snes, sppu::regs::kVmain, 0x80, /*now=*/0);
  BusWrite(snes, sppu::regs::kVmAddL, 0x00, /*now=*/1);
  BusWrite(snes, sppu::regs::kVmAddH, 0x00, /*now=*/2);
  BusWrite(snes, sppu::regs::kVmDataL, 0xFE, /*now=*/3);
  BusWrite(snes, sppu::regs::kVmDataH, 0xCA, /*now=*/4);  // commits word 0; vmadd→1
  BusWrite(snes, sppu::regs::kVmDataL, 0xBE, /*now=*/5);
  BusWrite(snes, sppu::regs::kVmDataH, 0xBA, /*now=*/6);  // commits word 1; vmadd→2

  // Reset VMADDR to 0 — the $2117 write triggers a prefetch of word 0.
  BusWrite(snes, sppu::regs::kVmAddL, 0x00, /*now=*/7);
  BusWrite(snes, sppu::regs::kVmAddH, 0x00, /*now=*/8);

  // Three back-to-back (RDVRAML, RDVRAMH) pairs — the quirk means the first
  // two pairs both return word 0; only the third pair sees word 1.
  BusFollowResult r1_lo = BusRead(snes, sppu::regs::kRdVramL, /*now=*/9);
  BusFollowResult r1_hi = BusRead(snes, sppu::regs::kRdVramH, /*now=*/10);
  BusFollowResult r2_lo = BusRead(snes, sppu::regs::kRdVramL, /*now=*/11);
  BusFollowResult r2_hi = BusRead(snes, sppu::regs::kRdVramH, /*now=*/12);
  BusFollowResult r3_lo = BusRead(snes, sppu::regs::kRdVramL, /*now=*/13);
  BusFollowResult r3_hi = BusRead(snes, sppu::regs::kRdVramH, /*now=*/14);

  REQUIRE(r1_lo.data == 0xFE);
  REQUIRE(r1_hi.data == 0xCA);
  // Still word 0 — prefetch refilled from vmadd=0 on the previous RDVRAMH,
  // before the increment stepped it to 1.
  REQUIRE(r2_lo.data == 0xFE);
  REQUIRE(r2_hi.data == 0xCA);
  // Now word 1 surfaces. The previous RDVRAMH refilled from vmadd=1 before
  // stepping to 2.
  REQUIRE(r3_lo.data == 0xBE);
  REQUIRE(r3_hi.data == 0xBA);
  (void)ppu;
}

TEST_CASE("OAM low-range write is write-twice, high-range is byte-wise", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // Point at OAM word 3 (byte address 6 in low OAM) and write two bytes.
  BusWrite(snes, sppu::regs::kOamAddL, 0x03, /*now=*/0);
  BusWrite(snes, sppu::regs::kOamAddH, 0x00, /*now=*/1);
  BusWrite(snes, sppu::regs::kOamData, 0x11, /*now=*/2);  // latches, addr 6 -> 7
  BusWrite(snes, sppu::regs::kOamData, 0x22, /*now=*/3);  // commits oam[6]=0x11, oam[7]=0x22

  // Point at OAM high-table word 0 (byte 0x200). Each OAMDATA write commits
  // a single byte immediately.
  BusWrite(snes, sppu::regs::kOamAddL, 0x00, /*now=*/4);
  BusWrite(snes, sppu::regs::kOamAddH, 0x01, /*now=*/5);  // bit 0 of H = word bit 8
  BusWrite(snes, sppu::regs::kOamData, 0xAA, /*now=*/6);  // commits oam[0x200]=0xAA directly

  // Drain + read back via RDOAM.
  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/7);

  BusWrite(snes, sppu::regs::kOamAddL, 0x03, /*now=*/8);
  BusWrite(snes, sppu::regs::kOamAddH, 0x00, /*now=*/9);
  BusFollowResult b6 = BusRead(snes, sppu::regs::kRdOam, /*now=*/10);
  BusFollowResult b7 = BusRead(snes, sppu::regs::kRdOam, /*now=*/11);
  REQUIRE(b6.data == 0x11);
  REQUIRE(b7.data == 0x22);

  BusWrite(snes, sppu::regs::kOamAddL, 0x00, /*now=*/12);
  BusWrite(snes, sppu::regs::kOamAddH, 0x01, /*now=*/13);
  BusFollowResult high0 = BusRead(snes, sppu::regs::kRdOam, /*now=*/14);
  REQUIRE(high0.data == 0xAA);
  (void)ppu;
}

TEST_CASE("OAM high-table even writes set the shared word buffer", "[unit][ppu][oam]") {
  // snes_oam_test/3-high tests #5, #8, and #10: a high-table even
  // write supplies the buffered low byte of a later low-table word write.
  for (uint8_t word_low : std::array<uint8_t, 3>{0x01, 0x1F, 0xFF}) {
    CAPTURE(word_low);
    SNES snes;
    snes.GetPpu().Reset();
    TimeMasterT now = 0;
    BusWrite(snes, sppu::regs::kOamAddL, word_low, now++);
    BusWrite(snes, sppu::regs::kOamAddH, 1, now++);
    BusWrite(snes, sppu::regs::kOamData, 0x12, now++);

    SECTION("First high-table write sets buffer") {}
    SECTION("Odd high-table write preserves buffer") { BusWrite(snes, sppu::regs::kOamData, 0x56, now++); }
    SECTION("OAM reads preserve buffer") {
      (void)BusRead(snes, sppu::regs::kRdOam, now++);
      (void)BusRead(snes, sppu::regs::kRdOam, now++);
    }

    // Address writes reset the byte phase without clearing the buffer.
    // Read the even byte so the next write commits the buffered word.
    BusWrite(snes, sppu::regs::kOamAddL, 0, now++);
    BusWrite(snes, sppu::regs::kOamAddH, 0, now++);
    (void)BusRead(snes, sppu::regs::kRdOam, now++);
    BusWrite(snes, sppu::regs::kOamData, 0x34, now++);
    BusWrite(snes, sppu::regs::kOamAddL, 0, now++);
    REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == 0x12);
    REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == 0x34);
  }
}

TEST_CASE("STAT77 bit 4 retains the last PPU1 read independently of CPU bus activity", "[unit][ppu]") {
  for (uint16_t source : std::array<uint16_t, 6>{sppu::regs::kMpyL, sppu::regs::kMpyM, sppu::regs::kMpyH,
                                                 sppu::regs::kRdOam, sppu::regs::kRdVramL, sppu::regs::kRdVramH}) {
    for (bool set : {false, true}) {
      CAPTURE(source, set);
      SNES snes;
      TimeMasterT now = 0;
      const uint8_t seed = set ? 0x10U : 0x00U;
      // $1234 * -2 = $FFDB98: bit 4 is set in all three product bytes.
      BusWrite(snes, sppu::regs::kM7A, 0x34, now++);
      BusWrite(snes, sppu::regs::kM7A, 0x12, now++);
      BusWrite(snes, sppu::regs::kM7B, set ? 0xFEU : 0x00U, now++);
      BusWrite(snes, sppu::regs::kOamData, seed, now++);
      BusWrite(snes, sppu::regs::kOamData, seed, now++);
      BusWrite(snes, sppu::regs::kOamAddL, 0, now++);
      BusWrite(snes, sppu::regs::kVmain, 0x80, now++);
      BusWrite(snes, sppu::regs::kVmDataL, seed, now++);
      BusWrite(snes, sppu::regs::kVmDataH, seed, now++);
      BusWrite(snes, sppu::regs::kVmAddL, 0, now++);
      BusWrite(snes, sppu::regs::kVmAddH, 0, now++);
      REQUIRE((BusRead(snes, source, now++).data & 0x10U) == seed);

      // PPU writes and PPU2 reads must not replace the PPU1 read latch.
      BusWrite(snes, sppu::regs::kInidisp, set ? 0x80U : 0x90U, now++);
      (void)BusRead(snes, sppu::regs::kStat78, now++);
      BusWrite(snes, 0x7E0000, set ? 0x00U : 0xFFU, now++);
      REQUIRE(BusRead(snes, sppu::regs::kStat77, now++).data == (set ? 0x11U : 0x01U));
      BusWrite(snes, 0x7E0000, set ? 0x00U : 0xFFU, now++);
      REQUIRE(BusRead(snes, sppu::regs::kStat77, now++).data == (set ? 0x11U : 0x01U));
    }
  }
}

TEST_CASE("STAT77 bit 4 is cleared by a subsequent read from a different PPU1 source", "[unit][ppu]") {
  SNES snes;
  TimeMasterT now = 0;
  BusWrite(snes, sppu::regs::kM7A, 0x10, now++);
  BusWrite(snes, sppu::regs::kM7A, 0x00, now++);
  BusWrite(snes, sppu::regs::kM7B, 0x01, now++);
  BusWrite(snes, sppu::regs::kOamData, 0x00, now++);
  BusWrite(snes, sppu::regs::kOamData, 0x00, now++);
  BusWrite(snes, sppu::regs::kOamAddL, 0, now++);

  REQUIRE(BusRead(snes, sppu::regs::kMpyL, now++).data == 0x10U);
  REQUIRE(BusRead(snes, sppu::regs::kStat77, now++).data == 0x11U);
  REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == 0x00U);
  // Keep CPU open-bus bit 4 high so only the replacement PPU1 latch can clear it.
  BusWrite(snes, 0x7E0000, 0x10, now++);
  REQUIRE(BusRead(snes, sppu::regs::kStat77, now++).data == 0x01U);
}

TEST_CASE("STAT77 reset does not inherit a previously seeded PPU1 latch", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  TimeMasterT now = 0;
  BusWrite(snes, sppu::regs::kM7A, 0x10, now++);
  BusWrite(snes, sppu::regs::kM7A, 0x00, now++);
  BusWrite(snes, sppu::regs::kM7B, 0x01, now++);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, now++).data == 0x10U);
  ppu.Reset();
  // Reset uses a deterministic zero latch; this is not a hardware power-on claim.
  BusWrite(snes, 0x7E0000, 0xF0, now++);
  REQUIRE(BusRead(snes, sppu::regs::kStat77, now++).data == 0x01U);
}

TEST_CASE("CGRAM, counters and STAT78 share PPU2 across blanking and unrelated bus accesses", "[unit][ppu]") {
  SNES snes;
  TimeMasterT now = 0;
  BusWrite(snes, sppu::regs::kCgAdd, 0, now++);
  BusWrite(snes, sppu::regs::kCgData, 0xA7, now++);
  BusWrite(snes, sppu::regs::kCgData, 0x15, now++);
  BusWrite(snes, sppu::regs::kCgAdd, 0, now++);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, now++).data == 0);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, now++).data == 0xA7);
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);
  now = 225U * sppu::regs::kNormalLineCycles;
  BusWrite(snes, sppu::regs::kInidisp, 0x80, now++);
  (void)BusRead(snes, sppu::regs::kStat77, now++);
  BusWrite(snes, 0x7E0000, 0x00, now++);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, now++).data == 0xA6);
  BusWrite(snes, 0x7E0000, 0x00, now++);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, now++).data == 0x95);
  BusWrite(snes, 0x7E0000, 0xFF, now++);
  REQUIRE(BusRead(snes, sppu::regs::kStat78, now++).data == 0x03);
}

TEST_CASE("STAT78 retains PPU2 bit 5 and replaces bit 7 for the next CGRAM high read", "[unit][ppu]") {
  SNES snes;
  TimeMasterT now = 0;
  BusWrite(snes, sppu::regs::kCgAdd, 0, now++);
  BusWrite(snes, sppu::regs::kCgData, 0xA0, now++);
  BusWrite(snes, sppu::regs::kCgData, 0x15, now++);
  BusWrite(snes, sppu::regs::kCgAdd, 0, now++);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, now++).data == 0xA0);
  BusWrite(snes, 0x7E0000, 0x00, now++);
  REQUIRE(BusRead(snes, sppu::regs::kStat78, now++).data == 0x23);
  BusWrite(snes, 0x7E0000, 0xFF, now++);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, now++).data == 0x15);
}

TEST_CASE("Counter low reads replace PPU2 across ports and reset clears the latch", "[unit][ppu]") {
  SNES snes;
  TimeMasterT now = 0xABU * sppu::regs::kNormalLineCycles + 0x26U * 4U;
  (void)BusRead(snes, sppu::regs::kSlhv, now++);
  REQUIRE(BusRead(snes, sppu::regs::kOphct, now++).data == 0x26);
  BusWrite(snes, 0x7E0000, 0, now++);
  REQUIRE(BusRead(snes, sppu::regs::kOphct, now++).data == 0x26);
  REQUIRE(BusRead(snes, sppu::regs::kOphct, now++).data == 0x26);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, now++).data == 0xAB);
  BusWrite(snes, 0x7E0000, 0, now++);
  REQUIRE(BusRead(snes, sppu::regs::kOphct, now++).data == 0xAA);
  snes.GetPpu().Reset();
  BusWrite(snes, 0x7E0000, 0xFF, now++);
  REQUIRE(BusRead(snes, sppu::regs::kStat78, now++).data == 0x03);
}

TEST_CASE("M7 multiplier exposes the signed 24-bit product through MPYL/M/H", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // M7A writes use the shared low-byte latch: low $34, then high $12.
  BusWrite(snes, sppu::regs::kM7A, 0x34, /*now=*/1);
  BusWrite(snes, sppu::regs::kM7A, 0x12, /*now=*/2);
  // Every M7B write supplies the signed 8-bit multiplier immediately.
  // $1234 * -2 = -$2468 = $FFDB98 in signed 24-bit form.
  BusWrite(snes, sppu::regs::kM7B, 0xFE, /*now=*/3);

  REQUIRE(BusRead(snes, sppu::regs::kMpyL, /*now=*/4).data == 0x98);
  REQUIRE(BusRead(snes, sppu::regs::kMpyM, /*now=*/5).data == 0xDB);
  REQUIRE(BusRead(snes, sppu::regs::kMpyH, /*now=*/6).data == 0xFF);
  REQUIRE(ppu.GetM7Product() == 0xFFDB98U);
}

TEST_CASE("M7 multiplier handles signed operand limits without host narrowing", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // -32768 * -128 = +4194304 = $400000.
  BusWrite(snes, sppu::regs::kM7A, 0x00, /*now=*/1);
  BusWrite(snes, sppu::regs::kM7A, 0x80, /*now=*/2);
  BusWrite(snes, sppu::regs::kM7B, 0x80, /*now=*/3);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, /*now=*/4).data == 0x00);
  REQUIRE(BusRead(snes, sppu::regs::kMpyM, /*now=*/5).data == 0x00);
  REQUIRE(BusRead(snes, sppu::regs::kMpyH, /*now=*/6).data == 0x40);

  // +32767 * +127 = 4161409 = $3F7F81.
  BusWrite(snes, sppu::regs::kM7A, 0xFF, /*now=*/7);
  BusWrite(snes, sppu::regs::kM7A, 0x7F, /*now=*/8);
  BusWrite(snes, sppu::regs::kM7B, 0x7F, /*now=*/9);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, /*now=*/10).data == 0x81);
  REQUIRE(BusRead(snes, sppu::regs::kMpyM, /*now=*/11).data == 0x7F);
  REQUIRE(BusRead(snes, sppu::regs::kMpyH, /*now=*/12).data == 0x3F);
}

TEST_CASE("M7A and M7B share M7_old and every operand write refreshes the product", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  BusWrite(snes, sppu::regs::kM7A, 0x34, /*now=*/1);
  BusWrite(snes, sppu::regs::kM7A, 0x12, /*now=*/2);
  BusWrite(snes, sppu::regs::kM7B, 0x02, /*now=*/3);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, /*now=*/4).data == 0x68);  // $1234 * 2
  REQUIRE(BusRead(snes, sppu::regs::kMpyM, /*now=*/5).data == 0x24);

  // M7B left $02 in M7_old. The first M7A write therefore forms $7802,
  // and multiplication updates before the second half of the write pair.
  BusWrite(snes, sppu::regs::kM7A, 0x78, /*now=*/6);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, /*now=*/7).data == 0x04);  // $7802 * 2 = $00F004
  REQUIRE(BusRead(snes, sppu::regs::kMpyM, /*now=*/8).data == 0xF0);

  // The second write consumes the prior $78 and completes M7A=$5678.
  BusWrite(snes, sppu::regs::kM7A, 0x56, /*now=*/9);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, /*now=*/10).data == 0xF0);  // $5678 * 2 = $00ACF0
  REQUIRE(BusRead(snes, sppu::regs::kMpyM, /*now=*/11).data == 0xAC);

  // A single M7B write changes the signed multiplier to -1 immediately.
  BusWrite(snes, sppu::regs::kM7B, 0xFF, /*now=*/12);
  REQUIRE(BusRead(snes, sppu::regs::kMpyL, /*now=*/13).data == 0x88);  // -$5678 = $FFA988
  REQUIRE(BusRead(snes, sppu::regs::kMpyM, /*now=*/14).data == 0xA9);
  REQUIRE(BusRead(snes, sppu::regs::kMpyH, /*now=*/15).data == 0xFF);
}

TEST_CASE("SLHV ($2137) read latches H/V into OPHCT/OPVCT and arms STAT78 flag", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // Before any latch trigger: STAT78.bit6 must be 0.
  BusWrite(snes, 0x7E0000, 0x00, /*now=*/0);
  BusFollowResult pre = BusRead(snes, sppu::regs::kStat78, /*now=*/1);
  REQUIRE((pre.data & sppu::regs::kStat78LatchFlagMask) == 0);

  // Advance the PPU to a known dot position. SLHV read at master_time=4 lets
  // the bus catch-up emit dot (0,0); the PPU then sits at h=1, v=0 (h points
  // at the next dot to emit, which is the live beam position).
  (void)BusRead(snes, sppu::regs::kSlhv, /*now=*/4);
  REQUIRE(ppu.GetOphct() == 1U);
  REQUIRE(ppu.GetOpvct() == 0U);
  REQUIRE(ppu.GetHvLatchFlag());

  // 1st OPHCT read returns bits 7:0 (=1), 2nd returns bit 8 (=0, only
  // bit 0 driven; bits 7:1 come from open-bus).
  BusWrite(snes, 0x7E0000, 0x00, /*now=*/5);
  BusFollowResult oph_lo = BusRead(snes, sppu::regs::kOphct, /*now=*/6);
  REQUIRE(oph_lo.data == 0x01);
  BusFollowResult oph_hi = BusRead(snes, sppu::regs::kOphct, /*now=*/7);
  REQUIRE(oph_hi.data == 0x00);

  // Same for OPVCT (low=0, high=0).
  BusFollowResult opv_lo = BusRead(snes, sppu::regs::kOpvct, /*now=*/8);
  REQUIRE(opv_lo.data == 0x00);
  BusFollowResult opv_hi = BusRead(snes, sppu::regs::kOpvct, /*now=*/9);
  REQUIRE(opv_hi.data == 0x00);
}

TEST_CASE("SLHV returns CPU open-bus while still strobing the H/V latch", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  BusWrite(snes, 0x7E0000U, 0xA5U, /*now=*/0);
  const BusFollowResult slhv = BusRead(snes, sppu::regs::kSlhv, /*now=*/4);

  REQUIRE(slhv.data == 0xA5U);
  REQUIRE(ppu.GetOphct() == 1U);
  REQUIRE(ppu.GetOpvct() == 0U);
  REQUIRE(ppu.GetHvLatchFlag());
}

TEST_CASE("Relatching H/V does not reset the OPHCT or OPVCT read flipflops", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  constexpr TimeMasterT kLine1H1 = sppu::regs::kNormalLineCycles + 4U;
  (void)BusRead(snes, sppu::regs::kSlhv, kLine1H1);  // latch H=1,V=1
  REQUIRE(BusRead(snes, sppu::regs::kOphct, kLine1H1 + 1U).data == 0x01U);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, kLine1H1 + 2U).data == 0x01U);

  // Both ports now expect their high bit. A fresh latch at H=2 must update
  // the captured counters without changing either port's read phase. H=2 and
  // V=1 have nonzero low bytes, so a mistaken phase reset would be observable.
  (void)BusRead(snes, sppu::regs::kSlhv, kLine1H1 + 4U);
  BusWrite(snes, 0x7E0000U, 0x00U, kLine1H1 + 5U);
  REQUIRE(BusRead(snes, sppu::regs::kOphct, kLine1H1 + 6U).data == 0x00U);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, kLine1H1 + 7U).data == 0x00U);
}

TEST_CASE("OPHCT latches H counter values above 0xFF and exposes bit 8 on 2nd read", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // Drive the PPU past H=255 inside a single scanline. Dots 0..255 all cost
  // 4 mcyc (H=323/327 are the only 6-cyc dots), so a SLHV read at
  // master_time = 256 * 4 = 1024 puts h_ at 256.
  (void)BusRead(snes, sppu::regs::kSlhv, /*now=*/1024);
  REQUIRE(ppu.GetOphct() == 256U);
  REQUIRE(ppu.GetOpvct() == 0U);

  // CPU traffic cannot replace the zero upper bits from the PPU2 low read.
  REQUIRE(BusRead(snes, sppu::regs::kOphct, /*now=*/1026).data == 0x00);
  BusWrite(snes, 0x7E0000, 0xFE, /*now=*/1027);
  REQUIRE(BusRead(snes, sppu::regs::kOphct, /*now=*/1028).data == 0x01);
}

TEST_CASE("OPVCT latches V counter values above 0xFF and exposes bit 8 on 2nd read", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // The first field has normal 1364-mcyc lines. Latch exactly at V=256,H=0.
  constexpr TimeMasterT kLine256Start = 256U * sppu::regs::kNormalLineCycles;
  (void)BusRead(snes, sppu::regs::kSlhv, kLine256Start);
  REQUIRE(ppu.GetOphct() == 0U);
  REQUIRE(ppu.GetOpvct() == 256U);

  REQUIRE(BusRead(snes, sppu::regs::kOpvct, kLine256Start + 1U).data == 0x00);
  BusWrite(snes, 0x7E0000, 0xFE, kLine256Start + 2U);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, kLine256Start + 3U).data == 0x01);
}

TEST_CASE("STAT78 resets both counter read phases while WRIO holds the latch flag high", "[unit][ppu][cpu_mmio]") {
  SNES snes;
  snes.SetConsoleModelPending(ConsoleModel::kEarlyThreeChip);
  snes.Reset();

  // Leave both ports expecting bit 8. The falling edge captures H=$21, V=$03
  // without restarting either port. Both high reads retain PPU2 bits 7:1.
  REQUIRE(BusRead(snes, sppu::regs::kOphct, 1).data == 0xFFU);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, 2).data == 0xFFU);
  TimeMasterT now = 3U * sppu::regs::kNormalLineCycles + 4U * 0x21U;
  BusWrite(snes, CpuMmio::kWrioOffset, 0x00U, now++);
  REQUIRE(BusRead(snes, sppu::regs::kOphct, now++).data == 0xFEU);
  REQUIRE(BusRead(snes, sppu::regs::kOpvct, now++).data == 0xFEU);

  // Each low-gate status read restarts both ports and retains H's bit 5,
  // even after a CPU write. This model reports PPU2 version 1.
  for (int pass = 0; pass < 2; ++pass) {
    REQUIRE(BusRead(snes, sppu::regs::kOpvct, now++).data == 0x03U);
    REQUIRE(BusRead(snes, sppu::regs::kOphct, now++).data == 0x21U);
    BusWrite(snes, 0x7E0000U, 0x00U, now++);
    REQUIRE(BusRead(snes, sppu::regs::kStat78, now++).data == 0x61U);
  }

  BusWrite(snes, CpuMmio::kWrioOffset, 0x80U, now++);
  REQUIRE(BusRead(snes, sppu::regs::kStat78, now++).data == 0x61U);
  REQUIRE(BusRead(snes, sppu::regs::kStat78, now++).data == 0x21U);
}

TEST_CASE("STAT78 read resets both OPHCT and OPVCT 1st/2nd flipflops and clears the latch flag", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // Latch H/V and consume the OPHCT low-byte (flipflop now at "high").
  (void)BusRead(snes, sppu::regs::kSlhv, /*now=*/4);
  REQUIRE(ppu.GetHvLatchFlag());
  BusFollowResult low_first = BusRead(snes, sppu::regs::kOphct, /*now=*/5);
  REQUIRE(low_first.data == 0x01);  // h=1 low byte

  // STAT78 read: latch-flag bit set in returned data, then both flipflops
  // and the live flag clear.
  BusWrite(snes, 0x7E0000, 0x00, /*now=*/6);
  BusFollowResult stat = BusRead(snes, sppu::regs::kStat78, /*now=*/7);
  REQUIRE((stat.data & sppu::regs::kStat78LatchFlagMask) != 0);
  REQUIRE(!ppu.GetHvLatchFlag());

  // Subsequent STAT78 read shows the flag cleared.
  BusFollowResult stat2 = BusRead(snes, sppu::regs::kStat78, /*now=*/8);
  REQUIRE((stat2.data & sppu::regs::kStat78LatchFlagMask) == 0);

  // OPHCT next read is the low byte again (flipflop was reset).
  BusFollowResult low_again = BusRead(snes, sppu::regs::kOphct, /*now=*/9);
  REQUIRE(low_again.data == 0x01);
}

TEST_CASE("OPHCT and OPVCT have independent 1st/2nd flipflops", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  (void)BusRead(snes, sppu::regs::kSlhv, /*now=*/4);
  REQUIRE(ppu.GetOphct() == 1U);
  REQUIRE(ppu.GetOpvct() == 0U);

  // Toggle OPHCT to "expect high next" without touching OPVCT.
  BusFollowResult oph_lo = BusRead(snes, sppu::regs::kOphct, /*now=*/5);
  REQUIRE(oph_lo.data == 0x01);

  // OPVCT still returns the low byte first (independent flipflop).
  BusWrite(snes, 0x7E0000, 0x00, /*now=*/6);
  BusFollowResult opv_lo = BusRead(snes, sppu::regs::kOpvct, /*now=*/7);
  REQUIRE(opv_lo.data == 0x00);  // v=0 low byte

  // OPHCT next read is the high byte (its flipflop advanced).
  BusFollowResult oph_hi = BusRead(snes, sppu::regs::kOphct, /*now=*/8);
  REQUIRE(oph_hi.data == 0x00);  // h>>8 = 0
}

TEST_CASE("DotCost: most dots are 4 mcyc; H=323 and H=327 cost 6 on normal lines", "[unit][ppu]") {
  // Fullsnes: normal scanline = 1364 mcyc. Every dot is 4 cycles except H=323
  // and H=327 which are 6. Short-line V=240 on the odd field collapses those
  // two back to 4-cycle dots (1360 mcyc total).
  REQUIRE(Ppu::DotCost(0, 0, false) == 4);
  REQUIRE(Ppu::DotCost(322, 0, false) == 4);
  REQUIRE(Ppu::DotCost(323, 0, false) == 6);
  REQUIRE(Ppu::DotCost(324, 0, false) == 4);
  REQUIRE(Ppu::DotCost(327, 0, false) == 6);
  REQUIRE(Ppu::DotCost(328, 0, false) == 4);
  REQUIRE(Ppu::DotCost(340, 0, false) == 4);

  REQUIRE(Ppu::DotCost(323, 240, true) == 4);
  REQUIRE(Ppu::DotCost(327, 240, true) == 4);
  REQUIRE(Ppu::DotCost(323, 240, false) == 6);
  REQUIRE(Ppu::DotCost(323, 100, true) == 6);

  REQUIRE(Ppu::LineCycles(0, false) == 1364);
  REQUIRE(Ppu::LineCycles(240, false) == 1364);
  REQUIRE(Ppu::LineCycles(240, true) == 1360);
  REQUIRE(Ppu::LineCycles(261, true) == 1364);
}

TEST_CASE("BrightnessScale: fullsnes formula (channel * (b+1)) >> 4", "[unit][ppu]") {
  // Exhaust the fast path's full uint16_t input domain, including bit 15.
  for (uint32_t color = 0; color <= 0xFFFFU; ++color) {
    REQUIRE(Ppu::BrightnessScale(static_cast<uint16_t>(color), 15U) == (color & 0x7FFFU));
  }
  // Brightness 15 passes through unchanged (factor = 16, shift 4 = identity).
  REQUIRE(Ppu::BrightnessScale(0x7FFF, 15) == 0x7FFF);
  REQUIRE(Ppu::BrightnessScale(0x001F, 15) == 0x001F);  // pure red full
  REQUIRE(Ppu::BrightnessScale(0x03E0, 15) == 0x03E0);  // pure green full
  REQUIRE(Ppu::BrightnessScale(0x7C00, 15) == 0x7C00);  // pure blue full

  // Brightness 0 collapses every channel to channel/16, rounded down.
  REQUIRE(Ppu::BrightnessScale(0x001F, 0) == 0x0001);
  REQUIRE(Ppu::BrightnessScale(0x0010, 0) == 0x0001);
  REQUIRE(Ppu::BrightnessScale(0x000F, 0) == 0x0000);

  // Half-brightness (7): factor = 8, shift = 4 → channel/2 truncated.
  REQUIRE(Ppu::BrightnessScale(0x001F, 7) == 0x000F);
  REQUIRE(Ppu::BrightnessScale(0x0014, 7) == 0x000A);
}

namespace {

// Count frame-ready callbacks and capture the most recent view so tests can
// inspect the landed frame.
struct FrameReadyProbe {
  int count = 0;
  FrameBufferView last_view{};
};

void WireFrameProbe(SNES& snes, FrameReadyProbe& probe) {
  snes.SetFrameReadyCallback([&](const FrameBufferView& view) {
    ++probe.count;
    probe.last_view = view;
  });
}

}  // namespace

TEST_CASE("PPU runs a full NTSC frame, fires onFrameReady, emits backdrop pixels", "[unit][ppu][integration]") {
  SNES snes;
  FrameReadyProbe probe;
  WireFrameProbe(snes, probe);
  snes.Reset();

  Ppu& ppu = snes.GetPpu();

  // Seed CGRAM[0] with pure red (BGR555: R=31, G=0, B=0) and disable forced
  // blank with full brightness. Writes arrive before any dot emits.
  BusWrite(snes, sppu::regs::kCgAdd, 0, /*now=*/0);
  BusWrite(snes, sppu::regs::kCgData, 0x1F, /*now=*/1);   // low byte: R=0x1F
  BusWrite(snes, sppu::regs::kCgData, 0x00, /*now=*/2);   // high byte: G=B=0
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, /*now=*/3);  // brightness=15, forced_blank=0

  // One full NTSC non-interlace frame = 262 * 1364 = 357368 cycles.
  constexpr TimeMasterT kFrameEnd = 262U * 1364U;
  ppu.CatchUpTo(kFrameEnd);

  REQUIRE(probe.count == 1);
  REQUIRE(probe.last_view.width == 256);
  REQUIRE(probe.last_view.height == 224);
  REQUIRE(probe.last_view.stride == sppu::regs::kFrameBufferWidth);

  // Visible (V=100, H=100) after brightness pass-through = raw cgram[0].
  const uint16_t pixel = ppu.GetFrontBuffer()[100U * sppu::regs::kFrameBufferWidth + 100U];
  REQUIRE(pixel == 0x001F);

  // Out-of-visible pixels stay black: H=5 is left of the visible window.
  const uint16_t blanked = ppu.GetFrontBuffer()[100U * sppu::regs::kFrameBufferWidth + 5U];
  REQUIRE(blanked == 0x0000);
}

TEST_CASE("Frame cadence: normal frames = 357368 mcyc, short-line frames = 357364", "[unit][ppu][integration]") {
  SNES snes;
  FrameReadyProbe probe;
  WireFrameProbe(snes, probe);
  snes.Reset();

  Ppu& ppu = snes.GetPpu();

  // Frame 1 starts with field=false → V=240 is normal (1364). Total 357368.
  constexpr TimeMasterT kFrame1End = 262U * 1364U;
  ppu.CatchUpTo(kFrame1End);
  REQUIRE(probe.count == 1);
  REQUIRE(ppu.GetField() == true);  // toggled at end-of-frame

  // Frame 2 has field=true → V=240 is the short 1360-cycle line. Total = 357364.
  constexpr TimeMasterT kFrame2End = kFrame1End + 261U * 1364U + 1360U;
  ppu.CatchUpTo(kFrame2End);
  REQUIRE(probe.count == 2);
  REQUIRE(ppu.GetField() == false);  // toggled back
  REQUIRE(ppu.GetDotH() == 0);
  REQUIRE(ppu.GetDotV() == 0);
}

TEST_CASE("PPU frame output is deterministic across runs", "[unit][ppu][integration]") {
  auto run_one_frame = [](uint16_t* dest) {
    SNES snes;
    snes.Reset();
    Ppu& ppu = snes.GetPpu();
    // A small CGRAM palette + brightness ramp keeps the determinism check
    // non-trivial without needing any CPU execution.
    BusWrite(snes, sppu::regs::kCgAdd, 0, /*now=*/0);
    BusWrite(snes, sppu::regs::kCgData, 0xAA, /*now=*/1);
    BusWrite(snes, sppu::regs::kCgData, 0x55, /*now=*/2);
    BusWrite(snes, sppu::regs::kInidisp, 0x07, /*now=*/3);

    constexpr TimeMasterT kFrameEnd = 262U * 1364U;
    ppu.CatchUpTo(kFrameEnd);

    std::memcpy(dest, ppu.GetFrontBuffer(), sppu::regs::kFrameBufferPixels * sizeof(uint16_t));
  };

  std::array<uint16_t, sppu::regs::kFrameBufferPixels> a{};
  std::array<uint16_t, sppu::regs::kFrameBufferPixels> b{};
  run_one_frame(a.data());
  run_one_frame(b.data());
  REQUIRE(std::memcmp(a.data(), b.data(), a.size() * sizeof(uint16_t)) == 0);
}

TEST_CASE("Forced blank keeps the backbuffer black inside the visible window", "[unit][ppu][integration]") {
  SNES snes;
  FrameReadyProbe probe;
  WireFrameProbe(snes, probe);
  snes.Reset();
  Ppu& ppu = snes.GetPpu();

  // Configure a red backdrop but leave forced blank set (reset default).
  BusWrite(snes, sppu::regs::kCgAdd, 0, /*now=*/0);
  BusWrite(snes, sppu::regs::kCgData, 0x1F, /*now=*/1);
  BusWrite(snes, sppu::regs::kCgData, 0x00, /*now=*/2);

  constexpr TimeMasterT kFrameEnd = 262U * 1364U;
  ppu.CatchUpTo(kFrameEnd);

  REQUIRE(probe.count == 1);
  REQUIRE(ppu.IsForcedBlank());
  // Even the visible center is 0 under forced blank.
  const uint16_t center = ppu.GetFrontBuffer()[100U * sppu::regs::kFrameBufferWidth + 100U];
  REQUIRE(center == 0x0000);
}

TEST_CASE("PPU drawn mask tracks pixels emitted since last frame start", "[unit][ppu]") {
  // After Reset, drawn_mask is all-zero. Each call to CatchUpTo advances the
  // dot loop and sets a bit per emitted pixel. Bits are stored LSB-first
  // within each byte: pixel index N → byte N/8, bit N%8.
  SNES snes;
  snes.Reset();
  Ppu& ppu = snes.GetPpu();
  const uint8_t* mask = ppu.GetDrawnMask();

  // Mask starts zero — no pixels have been emitted yet.
  REQUIRE(mask[0] == 0);

  // Each dot costs 4 mcyc (DotCost(0,0,false)==4). Advancing by 12 mcyc
  // completes exactly 3 dots at positions idx 0, 1, 2 → bits 0, 1, 2.
  ppu.CatchUpTo(ppu.GetTime() + 12);
  REQUIRE((mask[0] & 0b0000'0111) == 0b0000'0111);
}

TEST_CASE("PPU reschedules kFrameEnd after every frame boundary", "[unit][ppu]") {
  // Reset schedules the first kFrameEnd signal. FireEventsThrough must
  // trigger OnFrameEndSignal, which chains the next event. The second event's
  // master_time must be strictly greater than the first.
  SNES snes;
  snes.Reset();

  const TimeMasterT first = snes.GetScheduler().NextEventMasterTime();
  REQUIRE(first > 0);
  // One NTSC frame is at most 262 * 1364 = 357368 mcyc.
  REQUIRE(first <= 262U * 1364U);

  // Drive the PPU up to the frame boundary so OnFrameEndSignal sees a
  // consistent state, then fire the event.
  snes.GetPpu().CatchUpTo(first);
  snes.GetScheduler().FireEventsThrough(first);

  const TimeMasterT second = snes.GetScheduler().NextEventMasterTime();
  REQUIRE(second > first);
}

TEST_CASE("Shadow captures every write in $2100-$213F for debugger round-trip", "[unit][ppu]") {
  // Phase F coverage: the debugger panel reads Ppu::GetShadow to show the
  // last-written value for any PPU register, independent of whether the
  // register has a real decoded representation. Every $2100-$213F write
  // must land in the shadow byte at `reg - 0x2100`.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  for (uint16_t reg = sppu::regs::kBase; reg < sppu::regs::kEnd; ++reg) {
    const uint8_t marker = static_cast<uint8_t>(0x40U + (reg - sppu::regs::kBase));
    BusWrite(snes, reg, marker, /*now=*/static_cast<TimeMasterT>(reg - sppu::regs::kBase));
  }

  // A read drains the log. Shadows are updated at enqueue time already, so
  // this mostly checks that replay doesn't stomp them.
  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/0x1000);

  for (uint16_t reg = sppu::regs::kBase; reg < sppu::regs::kEnd; ++reg) {
    const uint8_t expected = static_cast<uint8_t>(0x40U + (reg - sppu::regs::kBase));
    INFO("reg=$" << std::hex << reg);
    REQUIRE(ppu.GetShadow(reg) == expected);
  }
}

TEST_CASE("VMAIN step size selects +1, +32, +128 VMADD advance", "[unit][ppu]") {
  // Exercise every step encoding (0b00=+1, 0b01=+32, 0b10=+128, 0b11=+128).
  // After two VMDATAL writes, VMADD has advanced by 2 × step. Seeding vram
  // at the advance target and reading back through mode 0 verifies the
  // second write landed at the expected byte address.
  auto verify_step = [](uint8_t vmain_low_bits, uint16_t expected_step) {
    SNES snes;
    Ppu& ppu = snes.GetPpu();
    ppu.Reset();

    // Step bits in [1:0], mode 0 in [3:2], inc on VMDATAL write (bit 7 clear).
    const uint8_t vmain = vmain_low_bits;
    BusWrite(snes, sppu::regs::kVmain, vmain, /*now=*/0);
    BusWrite(snes, sppu::regs::kVmAddL, 0x00, /*now=*/1);
    BusWrite(snes, sppu::regs::kVmAddH, 0x00, /*now=*/2);

    BusWrite(snes, sppu::regs::kVmDataL, 0xAA, /*now=*/3);
    BusWrite(snes, sppu::regs::kVmDataL, 0xBB, /*now=*/4);

    // Re-seed VMADD to `expected_step` (where the second write should have
    // landed). Prefetch fires on $2117, RDVRAML returns the low byte.
    BusWrite(snes, sppu::regs::kVmAddL, static_cast<uint8_t>(expected_step & 0xFFU), /*now=*/5);
    BusWrite(snes, sppu::regs::kVmAddH, static_cast<uint8_t>((expected_step >> 8U) & 0xFFU), /*now=*/6);
    const BusFollowResult second = BusRead(snes, sppu::regs::kRdVramL, /*now=*/7);
    REQUIRE(second.data == 0xBB);
    (void)ppu;
  };

  SECTION("step +1") { verify_step(0x00, 1); }
  SECTION("step +32") { verify_step(0x01, 32); }
  SECTION("step +128 (bits 10)") { verify_step(0x02, 128); }
  SECTION("step +128 (bits 11)") { verify_step(0x03, 128); }
}

TEST_CASE("VMAIN address translation modes rotate the low address bits", "[unit][ppu]") {
  // Fullsnes: modes 01/10/11 rotate the low 8/9/10 bits of the VRAM word
  // address. Writing at raw VMADD X with translation mode M lands at
  // translated(M, X). We verify by writing through a translated path and
  // re-reading via mode 0 at the expected translated address.
  auto verify_translate = [](uint8_t mode_bits, uint16_t raw_word_addr, uint16_t expected_translated_word_addr) {
    SNES snes;
    Ppu& ppu = snes.GetPpu();
    ppu.Reset();

    const uint8_t vmain =
        static_cast<uint8_t>(sppu::regs::kVmainIncrementOnHighMask | (mode_bits << sppu::regs::kVmainTranslateShift));
    BusWrite(snes, sppu::regs::kVmain, vmain, /*now=*/0);
    BusWrite(snes, sppu::regs::kVmAddL, static_cast<uint8_t>(raw_word_addr & 0xFFU), /*now=*/1);
    BusWrite(snes, sppu::regs::kVmAddH, static_cast<uint8_t>((raw_word_addr >> 8U) & 0xFFU), /*now=*/2);
    BusWrite(snes, sppu::regs::kVmDataL, 0xAA, /*now=*/3);
    BusWrite(snes, sppu::regs::kVmDataH, 0xBB, /*now=*/4);

    // Read back through mode 0 (no translation).
    BusWrite(snes, sppu::regs::kVmain, sppu::regs::kVmainIncrementOnHighMask, /*now=*/5);
    BusWrite(snes, sppu::regs::kVmAddL, static_cast<uint8_t>(expected_translated_word_addr & 0xFFU), /*now=*/6);
    BusWrite(snes, sppu::regs::kVmAddH, static_cast<uint8_t>((expected_translated_word_addr >> 8U) & 0xFFU),
             /*now=*/7);
    const BusFollowResult lo = BusRead(snes, sppu::regs::kRdVramL, /*now=*/8);
    const BusFollowResult hi = BusRead(snes, sppu::regs::kRdVramH, /*now=*/9);
    REQUIRE(lo.data == 0xAA);
    REQUIRE(hi.data == 0xBB);
    (void)ppu;
  };

  // Mode 01: aaaaaaaa YYYxxxxx → aaaaaaaa xxxxxYYY
  // raw 0x001F (YYY=000, xxxxx=11111) → 0x00F8 (11111 000)
  SECTION("mode 01 (8x32)") { verify_translate(1, 0x001F, 0x00F8); }

  // Mode 10: aaaaaaa YYYxxxxxx → aaaaaaa xxxxxxYYY
  // raw 0x003F (YYY=000, xxxxxx=111111) → 0x01F8 (111111 000)
  SECTION("mode 10 (8x64)") { verify_translate(2, 0x003F, 0x01F8); }

  // Mode 11: aaaaaa YYYxxxxxxx → aaaaaa xxxxxxxYYY
  // raw 0x007F (YYY=000, xxxxxxx=1111111) → 0x03F8 (1111111 000)
  SECTION("mode 11 (8x128)") { verify_translate(3, 0x007F, 0x03F8); }
}

TEST_CASE("DMA-style burst: hundreds of writes never tick the PPU", "[unit][ppu][integration]") {
  // Plan F3: a burst of writes to $2122 (or any PPU reg) must not trigger a
  // per-write catch-up. The PPU's local_time stays at 0 throughout; the log
  // grows monotonically; a single subsequent read drains everything.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  constexpr uint32_t kBurst = 500;
  for (uint32_t i = 0; i < kBurst; ++i) {
    BusWrite(snes, sppu::regs::kCgData, static_cast<uint8_t>(i & 0xFFU), static_cast<TimeMasterT>(i));
    REQUIRE(ppu.GetTime() == 0);
    REQUIRE(ppu.GetPendingWriteCount() == i + 1U);
  }

  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/kBurst + 100);
  REQUIRE(ppu.GetPendingWriteCount() == 0);
}

TEST_CASE("Pending-write log overflow flushes synchronously without losing writes", "[unit][ppu][integration]") {
  // Plan B4: the 16384-entry log is a soft limit; overflow forces an
  // internal flush rather than dropping writes. We prove that the final
  // write (the 16385th) is still observable after draining.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  constexpr uint32_t kLogSize = 16384;
  for (uint32_t i = 0; i < kLogSize; ++i) {
    BusWrite(snes, 0x2105U, static_cast<uint8_t>(i & 0xFFU), static_cast<TimeMasterT>(i));
  }
  REQUIRE(ppu.GetPendingWriteCount() == kLogSize);

  // The next enqueue must trigger the internal flush. Use a real register
  // (INIDISP) with a recognisable marker so we can verify it survived.
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, /*now=*/kLogSize);
  // After the flush, the queue holds only the most recent entry.
  REQUIRE(ppu.GetPendingWriteCount() == 1);

  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/kLogSize + 1);
  REQUIRE(ppu.IsForcedBlank() == false);
  REQUIRE(ppu.GetBrightness() == 0x0F);
}

TEST_CASE("Read drains writes queued after the PPU last ticked", "[unit][ppu][integration]") {
  // Plan F3 / lazy-replay contract: any write with cycle <= bus_read_time
  // must be visible to the read, even if the dot loop's per-dot drain
  // stopped short of that cycle. ReadRegister calls DrainPendingWritesUpTo
  // to guarantee this.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  // First catch-up leaves the PPU at T=500, mid-scanline. The dot loop
  // drains writes up to each dot's start time.
  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/500);
  const TimeMasterT ppu_time = ppu.GetTime();
  REQUIRE(ppu_time >= 500);

  // Queue a write at cycle = ppu_time + 1 — a cycle the next Tick would
  // drain naturally, but we read at exactly that cycle and expect the
  // read's drain to surface the write.
  const TimeMasterT write_cycle = ppu_time + 1;
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, write_cycle);

  const TimeMasterT read_cycle = write_cycle;
  (void)BusRead(snes, sppu::regs::kStat77, read_cycle);
  REQUIRE(ppu.IsForcedBlank() == false);
  REQUIRE(ppu.GetBrightness() == 0x0F);
}

TEST_CASE("Lazy replay — many writes incur a single catch-up", "[unit][ppu]") {
  // Regression: DMA-style bursts should not force one PPU Tick per write.
  // The pending-write log accumulates, and a single read drains all of them.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();

  for (uint8_t i = 0; i < 64; ++i) {
    BusWrite(snes, sppu::regs::kInidisp, i, /*now=*/static_cast<TimeMasterT>(i));
  }
  REQUIRE(ppu.GetPendingWriteCount() == 64);
  REQUIRE(ppu.GetTime() == 0);  // No catch-up ticked the PPU yet.

  (void)BusRead(snes, sppu::regs::kStat77, /*now=*/200);

  REQUIRE(ppu.GetPendingWriteCount() == 0);
  REQUIRE(ppu.GetTime() == 200);
  // Last INIDISP write was 63 (0x3F) — forced_blank clear, brightness 0xF.
  REQUIRE(ppu.IsForcedBlank() == false);
  REQUIRE(ppu.GetBrightness() == 0x0F);
}

TEST_CASE("PPU QueryHvbStatus tracks VBlank and HBlank transitions", "[unit][ppu]") {
  SNES snes;
  snes.Reset();
  Ppu& ppu = snes.GetPpu();

  // At power-on both flags are clear: v=0, h=0.
  auto status = ppu.QueryHvbStatus(0);
  REQUIRE_FALSE(status.vblank);
  REQUIRE_FALSE(status.hblank);

  // Dot cost = 4 mcyc for H in [0, 322]. Catching up 274 dots puts h_ at 274
  // with v_ still 0 — HBlank set, VBlank clear.
  status = ppu.QueryHvbStatus(274U * 4U);
  REQUIRE_FALSE(status.vblank);
  REQUIRE(status.hblank);

  // Advance to the start of scanline 225 (first VBlank line, no overscan).
  // Every line up to V=239 is 1364 mcyc (no short-line work at field=false).
  constexpr TimeMasterT kStartOfV225 = 225U * 1364U;
  status = ppu.QueryHvbStatus(kStartOfV225);
  REQUIRE(status.vblank);
  REQUIRE_FALSE(status.hblank);  // h_ back to 0 at line start
}

TEST_CASE("PPU VBlank NMI latch arms at V=225, clears on read", "[unit][ppu]") {
  SNES snes;
  snes.Reset();
  Ppu& ppu = snes.GetPpu();

  // Before VBlank the latch is clear.
  REQUIRE_FALSE(ppu.QueryAndClearVblankNmiFlag(224U * 1364U));

  // First read after V=225 sees the latch high.
  constexpr TimeMasterT kStartOfV225 = 225U * 1364U;
  REQUIRE(ppu.QueryAndClearVblankNmiFlag(kStartOfV225));

  // Subsequent read inside the same VBlank returns clear — the prior read
  // consumed the latch and nothing has re-armed it.
  REQUIRE_FALSE(ppu.QueryAndClearVblankNmiFlag(kStartOfV225 + 1000));

  // After a full frame wraps (V=0 again), re-entering VBlank rearms.
  constexpr TimeMasterT kNextVblank = 262U * 1364U + 225U * 1364U;
  REQUIRE(ppu.QueryAndClearVblankNmiFlag(kNextVblank));
}

TEST_CASE("PPU VBlank NMI latch honors overscan start line", "[unit][ppu]") {
  SNES snes;
  snes.Reset();
  Ppu& ppu = snes.GetPpu();

  BusWrite(snes, sppu::regs::kSetini, sppu::regs::kSetiniOverscanMask,
           /*now=*/0);

  // Under overscan, V=225 no longer triggers NMI; V=240 does.
  REQUIRE_FALSE(ppu.QueryAndClearVblankNmiFlag(225U * 1364U));
  REQUIRE(ppu.QueryAndClearVblankNmiFlag(240U * 1364U));
}

TEST_CASE("PPU QueryHvbStatus honors SETINI overscan for VBlank start line", "[unit][ppu]") {
  SNES snes;
  snes.Reset();
  Ppu& ppu = snes.GetPpu();

  // Enable overscan before any dot emits so V=225..239 is still active.
  BusWrite(snes, sppu::regs::kSetini, sppu::regs::kSetiniOverscanMask,
           /*now=*/0);

  // At V=225 H=0 with overscan, VBlank should still be clear.
  constexpr TimeMasterT kStartOfV225 = 225U * 1364U;
  auto status = ppu.QueryHvbStatus(kStartOfV225);
  REQUIRE_FALSE(status.vblank);

  // At V=240 H=0 with overscan, VBlank becomes active.
  constexpr TimeMasterT kStartOfV240 = 240U * 1364U;
  status = ppu.QueryHvbStatus(kStartOfV240);
  REQUIRE(status.vblank);
}

// ---------------------------------------------------------------------------
// Mode 1 BG rendering tests.
// ---------------------------------------------------------------------------
// All Mode 1 tests share a small set of helpers that drive VRAM/CGRAM via the
// real ports (through SystemBus, so the lazy-replay log is exercised end-to-
// end). Each test sets up state at low cycle counts (well before the first
// visible dot at master cycle 1452 = V=1 H=22) and then calls CatchUpTo past
// the end of the NTSC frame to render and swap buffers. After swap, the
// rendered frame is in the front buffer; BuildFrontView() points at the
// visible (256x224) sub-region.

namespace {

constexpr TimeMasterT kFrameEndNtsc = 262U * 1364U + 100U;

void SetVramAddress(SNES& snes, uint16_t word_addr, TimeMasterT& now) {
  BusWrite(snes, sppu::regs::kVmAddL, static_cast<uint8_t>(word_addr & 0xFFU), now++);
  BusWrite(snes, sppu::regs::kVmAddH, static_cast<uint8_t>((word_addr >> 8) & 0xFFU), now++);
}

void WriteVramWord(SNES& snes, uint16_t word_addr, uint16_t value, TimeMasterT& now) {
  SetVramAddress(snes, word_addr, now);
  BusWrite(snes, sppu::regs::kVmDataL, static_cast<uint8_t>(value & 0xFFU), now++);
  BusWrite(snes, sppu::regs::kVmDataH, static_cast<uint8_t>((value >> 8) & 0xFFU), now++);
}

void WriteCgramWord(SNES& snes, uint8_t cgadd, uint16_t color, TimeMasterT& now) {
  BusWrite(snes, sppu::regs::kCgAdd, cgadd, now++);
  BusWrite(snes, sppu::regs::kCgData, static_cast<uint8_t>(color & 0xFFU), now++);
  BusWrite(snes, sppu::regs::kCgData, static_cast<uint8_t>((color >> 8) & 0x7FU), now++);
}

// Write a 4bpp 8x8 tile pattern to VRAM at `char_word_base + char_index*16`
// (in words, since each 4bpp 8x8 tile is 16 words = 32 bytes). `pixels` is
// row-major, 8 bytes per row, each byte a 4-bit palette index in the LOW
// nibble (high nibble ignored). `pixels[r*8+c]` becomes column c of row r.
void WriteTile4bpp(SNES& snes, uint16_t char_word_base, uint16_t char_index, const uint8_t (&pixels)[64],
                   TimeMasterT& now) {
  const uint16_t base = static_cast<uint16_t>(char_word_base + char_index * 16U);
  // Planes 0/1 in words [0..7], planes 2/3 in words [8..15]. Bit 7 of each
  // plane byte is the leftmost pixel.
  for (uint16_t row = 0; row < 8; ++row) {
    uint8_t p0 = 0, p1 = 0, p2 = 0, p3 = 0;
    for (uint16_t col = 0; col < 8; ++col) {
      const uint8_t v = pixels[row * 8 + col] & 0x0FU;
      const uint8_t shift = static_cast<uint8_t>(7U - col);
      p0 |= static_cast<uint8_t>((v & 1U) << shift);
      p1 |= static_cast<uint8_t>(((v >> 1) & 1U) << shift);
      p2 |= static_cast<uint8_t>(((v >> 2) & 1U) << shift);
      p3 |= static_cast<uint8_t>(((v >> 3) & 1U) << shift);
    }
    WriteVramWord(snes, static_cast<uint16_t>(base + row), static_cast<uint16_t>(p0 | (p1 << 8U)), now);
    WriteVramWord(snes, static_cast<uint16_t>(base + 8U + row), static_cast<uint16_t>(p2 | (p3 << 8U)), now);
  }
}
// Write an 8bpp 8x8 tile pattern to VRAM at `char_word_base + char_index*32`
// (64 bytes = 32 words). The eight bitplanes are stored as four interleaved
// plane pairs, matching the SNES character layout.
void WriteTile8bpp(SNES& snes, uint16_t char_word_base, uint16_t char_index, const uint8_t (&pixels)[64],
                   TimeMasterT& now) {
  const uint16_t base = static_cast<uint16_t>(char_word_base + char_index * 32U);
  for (uint16_t row = 0; row < 8; ++row) {
    std::array<uint32_t, 8> planes{};
    for (uint16_t col = 0; col < 8; ++col) {
      const uint32_t value = pixels[row * 8 + col];
      const uint8_t shift = static_cast<uint8_t>(7U - col);
      for (uint8_t plane = 0; plane < 8U; ++plane) {
        planes[plane] |= ((value >> plane) & 1U) << shift;
      }
    }
    WriteVramWord(snes, static_cast<uint16_t>(base + row), static_cast<uint16_t>(planes[0] | (planes[1] << 8U)), now);
    WriteVramWord(snes, static_cast<uint16_t>(base + 8U + row), static_cast<uint16_t>(planes[2] | (planes[3] << 8U)),
                  now);
    WriteVramWord(snes, static_cast<uint16_t>(base + 16U + row), static_cast<uint16_t>(planes[4] | (planes[5] << 8U)),
                  now);
    WriteVramWord(snes, static_cast<uint16_t>(base + 24U + row), static_cast<uint16_t>(planes[6] | (planes[7] << 8U)),
                  now);
  }
}

// Set the OAM byte address. byte_addr must be even (the OAMADDL latch only
// captures bits 1..8 of byte_addr; bit 0 is implicitly 0). For odd-byte access
// in the high table, set the next-lower even byte and let port-side
// auto-increment carry you across.
void SetOamByteAddress(SNES& snes, uint16_t byte_addr, TimeMasterT& now) {
  BusWrite(snes, sppu::regs::kOamAddH, static_cast<uint8_t>((byte_addr >> 9U) & 0x01U), now++);
  BusWrite(snes, sppu::regs::kOamAddL, static_cast<uint8_t>((byte_addr >> 1U) & 0xFFU), now++);
}

// Configure OBJ N's 4-byte low-table entry (X low, Y, tile low, attributes).
// Other OBJs' bytes are not touched.
void WriteOamLowEntry(SNES& snes, uint8_t obj_index, uint8_t x_lo, uint8_t y, uint8_t tile_lo, uint8_t attr,
                      TimeMasterT& now) {
  SetOamByteAddress(snes, static_cast<uint16_t>(obj_index * 4U), now);
  BusWrite(snes, sppu::regs::kOamData, x_lo, now++);
  BusWrite(snes, sppu::regs::kOamData, y, now++);
  BusWrite(snes, sppu::regs::kOamData, tile_lo, now++);
  BusWrite(snes, sppu::regs::kOamData, attr, now++);
}

// Replace the entire byte at OAM high-table offset $200 + N (where N=0..31).
// Bit (obj%4)*2 holds X-high, bit (obj%4)*2 + 1 holds size (0=small, 1=large)
// for OBJs (group*4)..(group*4 + 3) where group = N. Use this when you need
// to set bits for a single OBJ's group; other OBJs in the same group get
// reset to 0/0 unless you set those bits explicitly.
void WriteOamHighGroupByte(SNES& snes, uint8_t group_index, uint8_t value, TimeMasterT& now) {
  SetOamByteAddress(snes, static_cast<uint16_t>(0x200U + group_index), now);
  BusWrite(snes, sppu::regs::kOamData, value, now++);
}

// Same shape, 2bpp variant — 8 words per tile.
void WriteTile2bpp(SNES& snes, uint16_t char_word_base, uint16_t char_index, const uint8_t (&pixels)[64],
                   TimeMasterT& now) {
  const uint16_t base = static_cast<uint16_t>(char_word_base + char_index * 8U);
  for (uint16_t row = 0; row < 8; ++row) {
    uint8_t p0 = 0, p1 = 0;
    for (uint16_t col = 0; col < 8; ++col) {
      const uint8_t v = pixels[row * 8 + col] & 0x03U;
      const uint8_t shift = static_cast<uint8_t>(7U - col);
      p0 |= static_cast<uint8_t>((v & 1U) << shift);
      p1 |= static_cast<uint8_t>(((v >> 1) & 1U) << shift);
    }
    WriteVramWord(snes, static_cast<uint16_t>(base + row), static_cast<uint16_t>(p0 | (p1 << 8U)), now);
  }
}

TimeMasterT ConfigureIndexedMosaicBg1(SNES& snes, uint8_t mosaic) {
  TimeMasterT now = 1;
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  for (uint8_t color = 0; color < 16U; ++color) {
    WriteCgramWord(snes, color, color, now);
  }

  uint8_t tile[64] = {};
  for (uint16_t pixel = 0; pixel < 64U; ++pixel) {
    tile[pixel] = static_cast<uint8_t>((pixel % 15U) + 1U);
  }
  WriteTile4bpp(snes, 0x1000U, 0U, tile, now);
  WriteVramWord(snes, 0x0000U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  BusWrite(snes, sppu::regs::kMosaic, mosaic, now++);
  return now;
}

struct OffsetFixture {
  SNES snes;
  TimeMasterT now = 1;
  uint8_t mode;

  explicit OffsetFixture(uint8_t bgmode) : mode(bgmode & 7U) {
    snes.GetPpu().Reset();
    Write(sppu::regs::kVmain, 0x80U);
    Write(sppu::regs::kBgmode, bgmode);
    Write(sppu::regs::kBg1Sc, 0x40U);
    Write(sppu::regs::kBg2Sc, 0x44U);
    Write(sppu::regs::kBg3Sc, 0x50U);
    Write(sppu::regs::kBg12Nba, 0x21U);
    Write(sppu::regs::kTm, 1U);
    for (uint8_t color = 0; color < 16U; ++color) WriteCgramWord(snes, color, color, now);
  }

  void Write(uint16_t reg, uint8_t value) { BusWrite(snes, reg, value, now++); }
  void Scroll(uint16_t reg, uint16_t value) {
    Write(reg, static_cast<uint8_t>(value));
    Write(reg, static_cast<uint8_t>(value >> 8U));
  }
  void Tile(uint8_t bg, uint16_t character, const uint8_t (&pixels)[64]) {
    if (mode == 4U && bg == 0U) {
      WriteTile8bpp(snes, 0x1000U, character, pixels, now);
    } else if (mode == 4U) {
      WriteTile2bpp(snes, 0x2000U, character, pixels, now);
    } else {
      WriteTile4bpp(snes, bg == 0U ? 0x1000U : 0x2000U, character, pixels, now);
    }
  }
  void Solid(uint8_t bg, uint16_t character, uint8_t color) {
    uint8_t pixels[64];
    for (uint8_t& pixel : pixels) pixel = color;
    Tile(bg, character, pixels);
  }
  void Render() {
    Write(sppu::regs::kInidisp, 0x0FU);
    snes.GetPpu().CatchUpTo(kFrameEndNtsc);
  }
  uint16_t Pixel(uint32_t x, uint32_t y = 0) {
    const FrameBufferView view = snes.GetPpu().BuildFrontView();
    return view.pixels[y * view.stride + x];
  }
};

}  // namespace

TEST_CASE("VRAM ports advance raw VMADD while rendering blocks memory and refills", "[unit][ppu][vram]") {
  for (bool high : {false, true}) {
    CAPTURE(high);
    SNES snes;
    Ppu& ppu = snes.GetPpu();
    ppu.Reset();
    TimeMasterT now = 0;
    BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
    WriteVramWord(snes, 0x011DU, 0xBBAAU, now);
    // Rotate the low byte of $81A3 to $1D. Bit 15 aliases in VRAM only.
    BusWrite(snes, sppu::regs::kVmain, high ? 0x85U : 0x05U, now++);
    SetVramAddress(snes, 0x81A3U, now);
    BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
    now = 1600U;
    const auto first = high ? sppu::regs::kRdVramL : sppu::regs::kRdVramH;
    const auto second = high ? sppu::regs::kRdVramH : sppu::regs::kRdVramL;
    REQUIRE(BusRead(snes, first, now++).data == (high ? 0xAAU : 0xBBU));
    REQUIRE(ppu.GetVmadd() == 0x81A3U);
    REQUIRE(BusRead(snes, second, now++).data == (high ? 0xBBU : 0xAAU));
    REQUIRE(ppu.GetVmadd() == 0x81C3U);
    REQUIRE(ppu.GetVramPrefetch() == 0U);  // Deterministic invalid refill.

    for (TimeMasterT t : {1700U, 2564U}) {  // Active display, then HBlank.
      now = t;
      SetVramAddress(snes, 0x81A3U, now);
      BusWrite(snes, high ? sppu::regs::kVmDataL : sppu::regs::kVmDataH, 0x11U, now++);
      BusWrite(snes, high ? sppu::regs::kVmDataH : sppu::regs::kVmDataL, 0x22U, now++);
      REQUIRE(BusRead(snes, first, now++).data == 0U);
      REQUIRE(ppu.GetVmadd() == 0x81C3U);
    }
    BusWrite(snes, sppu::regs::kInidisp, 0x8FU, now++);
    SetVramAddress(snes, 0x81A3U, now);
    REQUIRE(BusRead(snes, first, now++).data == (high ? 0xAAU : 0xBBU));
    REQUIRE(ppu.GetVramPrefetch() == 0xBBAAU);
    BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
    BusWrite(snes, sppu::regs::kVmAddL, 0xA3U, now++);
    REQUIRE(BusRead(snes, first, now++).data == 0U);
  }
}

TEST_CASE("A full replay log preserves VBlank writes and prefetch across frame wrap", "[unit][ppu][vram]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  constexpr TimeMasterT start = 225U * 1364U;
  constexpr TimeMasterT end = 262U * 1364U;
  BusWrite(snes, sppu::regs::kInidisp, 15U, 0U);
  // Default increment is on low, so all high writes address word zero.
  for (uint32_t i = 1; i < 16383U; ++i) BusWrite(snes, sppu::regs::kVmDataH, 0x11U, i);
  SECTION("completed VBlank write") {
    BusWrite(snes, sppu::regs::kVmDataH, 0xAAU, start + 100U);
    REQUIRE(ppu.GetPendingWriteCount() == 16384U);
    BusWrite(snes, sppu::regs::kVmAddH, 0U, end - 1U);
  }
  SECTION("overflow retains the final partial dot in write and prefetch order") {
    // Synthetic sub-dot ordering. Both entries must still use VBlank when
    // replayed on the first dot of the next frame.
    BusWrite(snes, sppu::regs::kVmDataH, 0xAAU, end - 2U);
    BusWrite(snes, sppu::regs::kVmAddH, 0U, end - 1U);
    REQUIRE(ppu.GetPendingWriteCount() == 2U);
  }
  REQUIRE(BusRead(snes, sppu::regs::kRdVramH, end + 8U).data == 0xAAU);
  BusWrite(snes, sppu::regs::kVmAddH, 0U, end + 16U);
  REQUIRE(BusRead(snes, sppu::regs::kRdVramH, end + 24U).data == 0U);
}

TEST_CASE("VRAM access follows bus time across VBlank and frame wrap", "[unit][ppu][vram]") {
  for (bool overscan : {false, true}) {
    for (bool split : {false, true}) {
      CAPTURE(overscan, split);
      SNES snes;
      Ppu& ppu = snes.GetPpu();
      ppu.Reset();
      const TimeMasterT start = (overscan ? 240U : 225U) * 1364U;
      constexpr TimeMasterT end = 262U * 1364U;
      BusWrite(snes, sppu::regs::kSetini, overscan ? 4U : 0U, 0U);
      BusWrite(snes, sppu::regs::kInidisp, 15U, 1U);
      BusWrite(snes, sppu::regs::kVmDataL, 0x11U, start - 1U);
      if (split) ppu.CatchUpTo(start - 1U);
      BusWrite(snes, sppu::regs::kVmDataL, 0x22U, start);
      if (split) ppu.CatchUpTo(start + 2U);
      BusWrite(snes, sppu::regs::kVmDataL, 0x33U, end - 1U);
      if (split) ppu.CatchUpTo(end);
      BusWrite(snes, sppu::regs::kVmDataL, 0x44U, end);
      BusWrite(snes, sppu::regs::kInidisp, 0x8FU, end + 1U);
      (void)BusRead(snes, sppu::regs::kStat77, end + 2U);
      REQUIRE(ppu.GetVmadd() == 4U);
      BusWrite(snes, sppu::regs::kVmAddL, 0U, end + 3U);
      TimeMasterT now = end + 4U;
      for (uint8_t expected : std::array<uint8_t, 5>{0, 0, 0x22, 0x33, 0}) {
        REQUIRE(BusRead(snes, sppu::regs::kRdVramL, now++).data == expected);
      }
    }
  }
}

TEST_CASE("Mode 1 BG1 4bpp tile renders to the framebuffer with palette colors", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  // VMAIN: word increment (+1), no translation, increment after VMDATAH.
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);

  // Palette: backdrop=black, color1=red, color2=green, color5=white.
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);  // BGR555 red
  WriteCgramWord(snes, 2U, 0x03E0U, now);  // green
  WriteCgramWord(snes, 5U, 0x7FFFU, now);  // white

  // Tile 0: row 0 alternates between color 1 and color 2; rest is color 5.
  uint8_t tile0[64] = {};
  for (uint16_t c = 0; c < 8; ++c) tile0[c] = (c & 1U) ? 2U : 1U;
  for (uint16_t i = 8; i < 64; ++i) tile0[i] = 5U;
  // Char base 0x1000 words = 0x2000 bytes (BG1 nibble = 1).
  WriteTile4bpp(snes, /*char_word_base=*/0x1000U, /*char_index=*/0, tile0, now);

  // Tilemap entry (0,0): char 0, palette 0, no flip, no priority.
  WriteVramWord(snes, /*word_addr=*/0x0000U, /*value=*/0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  // BGMODE=1, BG1 8x8. BG1SC: tilemap base 0x0000, layout 32x32.
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  // BG12NBA: BG1 char base nibble = 1 → 0x1000 words.
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  // Scroll = 0 on both axes (write twice for the latch).
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  // TM: enable BG1 only.
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // Row 0 columns 0..7 alternate red / green per tile0 pattern.
  REQUIRE(view.pixels[0] == 0x001FU);
  REQUIRE(view.pixels[1] == 0x03E0U);
  REQUIRE(view.pixels[2] == 0x001FU);
  REQUIRE(view.pixels[3] == 0x03E0U);
  REQUIRE(view.pixels[6] == 0x001FU);
  REQUIRE(view.pixels[7] == 0x03E0U);
  // Row 1+ should be white (color 5).
  REQUIRE(view.pixels[1U * view.stride + 0U] == 0x7FFFU);
  REQUIRE(view.pixels[7U * view.stride + 7U] == 0x7FFFU);
}

TEST_CASE("Mode 3 BG1 decodes all eight planes with 64-byte strides and ignores indexed palette bits",
          "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  for (uint16_t color = 1; color <= 0x80U; color <<= 1U) {
    WriteCgramWord(snes, static_cast<uint8_t>(color), static_cast<uint16_t>(color), now);
  }
  constexpr uint8_t kAdjacentIndices[] = {0x81U, 0x42U, 0x24U, 0x18U, 0xAAU, 0x55U, 0xFEU, 0xFFU};
  for (uint8_t color : kAdjacentIndices) WriteCgramWord(snes, color, color, now);

  uint8_t tile[64] = {};
  tile[0] = 0x01U;
  tile[1] = 0x02U;
  tile[2] = 0x04U;
  tile[3] = 0x08U;
  tile[4] = 0x10U;
  tile[5] = 0x20U;
  tile[6] = 0x40U;
  tile[7] = 0x80U;
  tile[8] = 0x00U;
  WriteTile8bpp(snes, 0x1000U, 0U, tile, now);
  WriteVramWord(snes, 0x0000U, 0x0000U, now);
  uint8_t adjacent[64] = {};
  for (uint8_t x = 0; x < 8U; ++x) adjacent[x] = kAdjacentIndices[x];
  WriteTile8bpp(snes, 0x1000U, 1U, adjacent, now);
  WriteVramWord(snes, 0x0001U, 0x1C01U, now);  // Adjacent character, palette 7.
  WriteVramWord(snes, 0x0002U, 0x1400U, now);  // Same first character, palette 5.
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x03U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  for (uint8_t x = 0; x < 8U; ++x) {
    REQUIRE(view.pixels[x] == static_cast<uint16_t>(1U << x));
    REQUIRE(view.pixels[8U + x] == kAdjacentIndices[x]);
    REQUIRE(view.pixels[16U + x] == static_cast<uint16_t>(1U << x));
  }
  REQUIRE(view.pixels[1U * view.stride] == 0U);
}

TEST_CASE("Mode 3 BG1 direct color combines pixel and tile palette bits without CGRAM", "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 0xE3U, 0x1234U, now);
  WriteCgramWord(snes, 1U, 0x7FFFU, now);

  uint8_t tile[64] = {};
  tile[0] = 0xE3U;
  tile[2] = 0x01U;
  WriteTile8bpp(snes, 0x1000U, 0U, tile, now);
  // Palette group 5 supplies bgr = 101 in direct-color mode.
  WriteVramWord(snes, 0x0000U, static_cast<uint16_t>(5U << 10U), now);
  constexpr uint8_t kPalettes[] = {0U, 1U, 2U, 4U, 7U};
  for (uint16_t entry = 0; entry < 5U; ++entry) {
    WriteVramWord(snes, static_cast<uint16_t>(entry + 1U), static_cast<uint16_t>(kPalettes[entry] << 10U), now);
  }
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x03U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselDirectColorMask, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // fullsnes: RRRr0, GGGg0, BBb00. Palette blue is BGR555 bit 12,
  // not bit 11; isolate each palette channel rather than copying a converter.
  REQUIRE(view.pixels[0] == 0x720EU);  // E3, palette 5: R=14, G=16, B=28.
  REQUIRE(view.pixels[1] == 0U);
  REQUIRE(view.pixels[2] == 0x1006U);  // 01, palette 5: R=6, G=0, B=4.
  constexpr uint16_t kExpected[] = {0x620CU, 0x620EU, 0x624CU, 0x720CU, 0x724EU};
  for (uint32_t entry = 0; entry < 5U; ++entry) {
    CAPTURE(entry);
    REQUIRE(view.pixels[(entry + 1U) * 8U] == kExpected[entry]);
    REQUIRE(view.pixels[(entry + 1U) * 8U + 1U] == 0U);
  }
}

TEST_CASE("Mode 3 follows every adjacent BG and OBJ priority boundary on both screens", "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0xE3U, 4U, now);       // BG1: red 4.
  WriteCgramWord(snes, 0x32U, 0x1000U, now);  // BG2 palette 3: blue 4.
  WriteCgramWord(snes, 0xC1U, 0x0080U, now);  // OBJ palette 4: green 4, math eligible.
  uint8_t bg1[64], bg2[64], obj[64];
  for (uint8_t& pixel : bg1) pixel = 0xE3U;
  for (uint8_t& pixel : bg2) pixel = 2U;
  for (uint8_t& pixel : obj) pixel = 1U;
  WriteTile8bpp(snes, 0x1000U, 0U, bg1, now);
  WriteTile4bpp(snes, 0x3000U, 0U, bg2, now);
  WriteTile4bpp(snes, 0x0000U, 1U, obj, now);

  // Highest first: OBJ3, BG1H, OBJ2, BG2H, OBJ1, BG1L, OBJ0, BG2L.
  // Seven overlaps straddle the seven adjacent boundaries. The remaining
  // columns check BG2 against backdrop and the three BG/BG comparisons.
  // Character 1 on either BG is transparent; OBJ uses its own character base.
  constexpr uint16_t kBg1Entries[] = {0x2000U, 0x2000U, 1U, 1U, 0U, 0U, 1U, 1U, 0x2000U, 0U, 0U};
  constexpr uint16_t kBg2Entries[] = {1U, 1U, 0x2C00U, 0x2C00U, 1U, 1U, 0x0C00U, 0x0C00U, 0x2C00U, 0x0C00U, 0x2C00U};
  constexpr uint8_t kObjPriorities[] = {3U, 2U, 2U, 1U, 1U, 0U, 0U};
  for (uint16_t column = 0; column < 11U; ++column) {
    WriteVramWord(snes, static_cast<uint16_t>(0x0808U + column), kBg1Entries[column], now);
    WriteVramWord(snes, static_cast<uint16_t>(0x0C08U + column), kBg2Entries[column], now);
    if (column < 7U) {
      WriteOamLowEntry(snes, static_cast<uint8_t>(column), static_cast<uint8_t>(64U + column * 8U), 0U, 1U,
                       static_cast<uint8_t>((static_cast<uint32_t>(kObjPriorities[column]) << 4U) | 0x08U), now);
    }
  }
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x03U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x08U, now++);
  BusWrite(snes, sppu::regs::kBg2Sc, 0x0CU, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x31U, now++);
  BusWrite(snes, sppu::regs::kTm, 0x13U, now++);
  BusWrite(snes, sppu::regs::kTs, 0x13U, now++);
  BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselSubScreenEnableMask, now++);
  BusWrite(snes, sppu::regs::kCgadsub, 0x3FU, now++);
  REQUIRE(now < 1452U);

  // Inspect the settled frame after line-zero setup.
  ppu.CatchUpTo(2U * kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // Identical main/sub winners add to twice the selected channel.
  constexpr uint16_t kExpected[] = {0x0100U, 8U, 0x0100U, 0x2000U, 0x0100U, 8U, 0x0100U, 0x2000U, 8U, 8U, 0x2000U};
  for (uint32_t column = 0; column < 11U; ++column) {
    CAPTURE(column);
    REQUIRE(view.pixels[64U + column * 8U] == kExpected[column]);
  }
}

TEST_CASE("Mode 3 zero BG1 pixels expose BG2 OBJ and backdrop despite palette bits", "[unit][ppu][mode3]") {
  for (bool direct : {false, true}) {
    CAPTURE(direct);
    SNES snes;
    Ppu& ppu = snes.GetPpu();
    ppu.Reset();
    TimeMasterT now = 1;
    BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
    WriteCgramWord(snes, 0U, 0x001FU, now);
    WriteCgramWord(snes, 0x32U, 0x03E0U, now);
    WriteCgramWord(snes, 0x81U, 0x7C00U, now);
    WriteCgramWord(snes, 0xE3U, 0x4210U, now);
    uint8_t bg1[64] = {}, bg2[64] = {}, obj[64] = {};
    bg1[3] = 0xE3U;
    bg2[0] = bg2[3] = 2U;
    obj[1] = obj[3] = 1U;
    WriteTile8bpp(snes, 0x1000U, 0U, bg1, now);
    WriteTile4bpp(snes, 0x3000U, 0U, bg2, now);
    WriteTile4bpp(snes, 0x0000U, 1U, obj, now);
    WriteVramWord(snes, 0x0800U, 0x3C00U, now);  // BG1 high, palette 7, zero at x=0..2.
    WriteVramWord(snes, 0x0C00U, 0x0C00U, now);  // BG2 low, palette 3.
    WriteOamLowEntry(snes, 0U, 0U, 0U, 1U, 0U, now);
    BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
    BusWrite(snes, sppu::regs::kBgmode, 0x03U, now++);
    BusWrite(snes, sppu::regs::kBg1Sc, 0x08U, now++);
    BusWrite(snes, sppu::regs::kBg2Sc, 0x0CU, now++);
    BusWrite(snes, sppu::regs::kBg12Nba, 0x31U, now++);
    BusWrite(snes, sppu::regs::kCgwsel, direct ? sppu::regs::kCgwselDirectColorMask : 0U, now++);
    BusWrite(snes, sppu::regs::kTm, 0x13U, now++);
    REQUIRE(now < 1452U);

    // Inspect the settled frame after line-zero setup.
    ppu.CatchUpTo(2U * kFrameEndNtsc);
    const FrameBufferView view = ppu.BuildFrontView();
    REQUIRE(view.pixels[0] == 0x03E0U);  // BG2 remains indexed even with direct color enabled.
    REQUIRE(view.pixels[1] == 0x7C00U);  // OBJ remains indexed.
    REQUIRE(view.pixels[2] == 0x001FU);  // Zero does not become palette-derived direct black.
    REQUIRE(view.pixels[3] == (direct ? 0x724EU : 0x4210U));
  }
}

TEST_CASE("Mode 3 has no BG3 or BG4 on either screen", "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 1U, now);
  for (uint8_t index : {uint8_t{1}, uint8_t{2}, uint8_t{0x41}, uint8_t{0x62}}) {
    WriteCgramWord(snes, index, 0x7C00U, now);
  }
  uint8_t bg3[64], bg4[64];
  for (uint8_t& pixel : bg3) pixel = 1U;
  for (uint8_t& pixel : bg4) pixel = 2U;
  WriteTile2bpp(snes, 0x3000U, 0U, bg3, now);
  WriteTile2bpp(snes, 0x4000U, 0U, bg4, now);
  WriteVramWord(snes, 0x0800U, 0x2000U, now);
  WriteVramWord(snes, 0x0C00U, 0x2000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBg3Sc, 0x08U, now++);
  BusWrite(snes, sppu::regs::kBg4Sc, 0x0CU, now++);
  BusWrite(snes, sppu::regs::kBg34Nba, 0x43U, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x0BU, now++);  // Mode 1's BG3-high bit must not revive BG3.
  BusWrite(snes, sppu::regs::kTm, 0x0CU, now++);
  BusWrite(snes, sppu::regs::kTs, 0x0CU, now++);
  BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselSubScreenEnableMask, now++);
  BusWrite(snes, sppu::regs::kCgadsub, 0x3FU, now++);
  BusWrite(snes, sppu::regs::kColdata, 0x42U, now++);  // Sub backdrop: green 2.
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0] == 0x0041U);  // Main backdrop red 1 + fixed sub green 2.
}

TEST_CASE("Mode 3 16x16 flips and fine scroll preserve subtiles across character address wrap", "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  for (uint16_t color = 0x80U; color < 0xC0U; ++color) {
    WriteCgramWord(snes, static_cast<uint8_t>(color), color, now);
  }
  // fullsnes BG carry rule: 3FF,400 / 40F,410. With a $1000-word
  // character base these land at $0FE0,$1000,$11E0,$1200 after VRAM wrap.
  constexpr uint16_t kCharacters[] = {0x3FFU, 0x400U, 0x40FU, 0x410U};
  for (uint16_t quadrant = 0; quadrant < 4U; ++quadrant) {
    uint8_t tile[64];
    for (uint16_t y = 0; y < 8U; ++y) {
      for (uint16_t x = 0; x < 8U; ++x) {
        tile[y * 8U + x] = static_cast<uint8_t>(0x80U + quadrant * 16U + (y % 4U) * 4U + x % 4U);
      }
    }
    WriteTile8bpp(snes, 0x1000U, kCharacters[quadrant], tile, now);
  }
  WriteVramWord(snes, 0x3000U, 0x03FFU, now);
  WriteVramWord(snes, 0x3001U, 0x43FFU, now);  // H flip.
  WriteVramWord(snes, 0x3002U, 0x83FFU, now);  // V flip.
  WriteVramWord(snes, 0x3003U, 0xC3FFU, now);  // Both flips.
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x13U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x30U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 5U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 3U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // Explicit (screen x,y,color) probes cover sub-tile crossings, reversal
  // within each 8-pixel row, and reversal of the 16x16 quadrant order.
  constexpr uint16_t kProbes[][3] = {
      {0U, 0U, 0x8DU},   {2U, 0U, 0x8FU},  {3U, 0U, 0x9CU},  {10U, 4U, 0x9FU}, {0U, 5U, 0xA1U},  {3U, 5U, 0xB0U},
      {10U, 12U, 0xBFU}, {11U, 0U, 0x9FU}, {18U, 0U, 0x9CU}, {19U, 0U, 0x8FU}, {26U, 0U, 0x8CU}, {27U, 1U, 0xACU},
      {34U, 5U, 0x8FU},  {43U, 0U, 0xB3U}, {50U, 0U, 0xB0U}, {51U, 0U, 0xA3U}, {58U, 0U, 0xA0U}, {43U, 12U, 0x93U},
  };
  for (const auto& probe : kProbes) {
    CAPTURE(probe[0], probe[1]);
    REQUIRE(view.pixels[probe[1] * view.stride + probe[0]] == probe[2]);
  }
}

TEST_CASE("Mode 3 scroll crosses both 64x64 map seams with tilemap VRAM wrap", "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  constexpr uint8_t kIndices[] = {0x11U, 0x22U, 0x44U, 0x88U};
  constexpr uint16_t kColors[] = {0x001FU, 0x03E0U, 0x7C00U, 0x7FFFU};
  for (uint16_t character = 0; character < 4U; ++character) {
    WriteCgramWord(snes, kIndices[character], kColors[character], now);
    uint8_t tile[64];
    for (uint8_t& pixel : tile) pixel = kIndices[character];
    WriteTile8bpp(snes, 0x2000U, character, tile, now);
  }
  // Four cells around map coordinate (256,256). The second, third and
  // fourth 32x32 screens wrap past the end of the 32K-word VRAM.
  WriteVramWord(snes, 0x7FFFU, 0U, now);
  WriteVramWord(snes, 0x83E0U, 1U, now);
  WriteVramWord(snes, 0x841FU, 2U, now);
  WriteVramWord(snes, 0x8800U, 3U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x03U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x7FU, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x02U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0xFFU, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0xFFU, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0] == 0x001FU);
  REQUIRE(view.pixels[1] == 0x03E0U);
  REQUIRE(view.pixels[view.stride] == 0x7C00U);
  REQUIRE(view.pixels[view.stride + 1U] == 0x7FFFU);
}

TEST_CASE("Mode 3 direct color on either screen composes with layer and color windows", "[unit][ppu][mode3]") {
  for (bool direct_main : {true, false}) {
    CAPTURE(direct_main);
    SNES snes;
    Ppu& ppu = snes.GetPpu();
    ppu.Reset();
    TimeMasterT now = 1;
    BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
    WriteCgramWord(snes, 0U, 1U, now);
    WriteCgramWord(snes, 0x49U, 0x7FFFU, now);  // Must not supply the BG1 color.
    WriteCgramWord(snes, 0x32U, 0x1882U, now);  // BG2: R=2, G=4, B=6.
    uint8_t bg1[64], bg2[64];
    for (uint8_t& pixel : bg1) pixel = 0x49U;
    for (uint8_t& pixel : bg2) pixel = 2U;
    WriteTile8bpp(snes, 0x1000U, 0U, bg1, now);
    WriteTile4bpp(snes, 0x3000U, 0U, bg2, now);
    WriteVramWord(snes, 0x0000U, 0x1C00U, now);  // Direct BG1: R=6, G=6, B=12.
    WriteVramWord(snes, 0x0400U, 0x0C00U, now);
    BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
    BusWrite(snes, sppu::regs::kBgmode, 0x03U, now++);
    BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
    BusWrite(snes, sppu::regs::kBg2Sc, 0x04U, now++);
    BusWrite(snes, sppu::regs::kBg12Nba, 0x31U, now++);
    BusWrite(snes, sppu::regs::kTm, direct_main ? 1U : 2U, now++);
    BusWrite(snes, sppu::regs::kTs, direct_main ? 2U : 1U, now++);
    BusWrite(snes, sppu::regs::kWh0, 2U, now++);
    BusWrite(snes, sppu::regs::kWh1, 5U, now++);
    BusWrite(snes, sppu::regs::kW12Sel, 0x02U, now++);  // Mask BG1 in window 1.
    BusWrite(snes, direct_main ? sppu::regs::kTmw : sppu::regs::kTsw, 1U, now++);
    BusWrite(snes, sppu::regs::kWh2, 4U, now++);
    BusWrite(snes, sppu::regs::kWh3, 7U, now++);
    BusWrite(snes, sppu::regs::kWObjSel, 0x80U, now++);  // Color window uses window 2.
    BusWrite(snes, sppu::regs::kCgwsel, 0x13U, now++);   // Direct, real sub, math inside color window.
    BusWrite(snes, sppu::regs::kCgadsub, 0x23U, now++);  // BG1, BG2, backdrop.
    BusWrite(snes, sppu::regs::kColdata, 0x23U, now++);  // Windowed sub falls back to red 3.
    REQUIRE(now < 1452U);

    ppu.CatchUpTo(kFrameEndNtsc);
    const FrameBufferView view = ppu.BuildFrontView();
    REQUIRE(view.pixels[0] == (direct_main ? 0x30C6U : 0x1882U));  // Math disabled outside color window.
    REQUIRE(view.pixels[2] == (direct_main ? 1U : 0x1882U));       // BG1 masked, still no math.
    REQUIRE(view.pixels[4] == (direct_main ? 0x1883U : 0x1885U));  // Main backdrop or sub fixed fallback.
    REQUIRE(view.pixels[6] == 0x4948U);                            // R=8, G=10, B=18 on either assignment.
  }
}

TEST_CASE("Mode 3 mosaic repeats eight-bit source pixels without leaking adjacent palette attributes",
          "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  uint8_t tile[64];
  for (uint8_t& pixel : tile) pixel = 0xFFU;
  tile[0] = 0x81U;
  tile[4] = 0x22U;
  tile[32] = 0xC3U;
  tile[36] = 0x54U;
  WriteTile8bpp(snes, 0x1000U, 0U, tile, now);
  WriteVramWord(snes, 0x0000U, 0x0C00U, now);  // Palette 3.
  WriteVramWord(snes, 0x0001U, 0x1000U, now);  // Same character, palette 4.
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x03U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselDirectColorMask, now++);
  BusWrite(snes, sppu::regs::kMosaic, 0x31U, now++);  // 4x4, BG1 only.
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0] == 0x4046U);
  REQUIRE(view.pixels[3U * view.stride + 3U] == 0x4046U);
  REQUIRE(view.pixels[4] == 0x024AU);
  REQUIRE(view.pixels[3U * view.stride + 7U] == 0x024AU);
  REQUIRE(view.pixels[4U * view.stride] == 0x604EU);
  REQUIRE(view.pixels[7U * view.stride + 3U] == 0x604EU);
  REQUIRE(view.pixels[4U * view.stride + 4U] == 0x2152U);
  REQUIRE(view.pixels[7U * view.stride + 7U] == 0x2152U);
  REQUIRE(view.pixels[8] == 0x5004U);
  REQUIRE(view.pixels[3U * view.stride + 11U] == 0x5004U);
}

TEST_CASE("Mode 3 replays BGMODE and CGWSEL changes within a cached tile row", "[unit][ppu][mode3]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;
  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0x5DU, 0x001FU, now);  // Mode 1 palette 5, index 13.
  WriteCgramWord(snes, 0xE3U, 0x03E0U, now);  // Mode 3 indexed.
  uint8_t four_bit[64], eight_bit[64];
  for (uint8_t& pixel : four_bit) pixel = 13U;
  for (uint8_t& pixel : eight_bit) pixel = 0xE3U;
  // Character 1 has different byte addresses at the two depths, not just
  // different masks on the same source row.
  WriteTile4bpp(snes, 0x1000U, 1U, four_bit, now);
  WriteTile8bpp(snes, 0x1000U, 1U, eight_bit, now);
  WriteVramWord(snes, 0x0000U, 0x1401U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  REQUIRE(now < 1452U);

  // Visible x=0 begins at 1452; all transitions remain within one 8-pixel
  // fetch key. Earlier dots must keep their original depth/color selection.
  BusWrite(snes, sppu::regs::kBgmode, 0x03U, 1452U + 2U * 4U);
  BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselDirectColorMask, 1452U + 4U * 4U);
  BusWrite(snes, sppu::regs::kCgwsel, 0U, 1452U + 6U * 4U);
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, 1452U + 7U * 4U);
  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  constexpr uint16_t kExpected[] = {0x001FU, 0x001FU, 0x03E0U, 0x03E0U, 0x720EU, 0x720EU, 0x03E0U, 0x001FU};
  for (uint32_t x = 0; x < 8U; ++x) {
    CAPTURE(x);
    REQUIRE(view.pixels[x] == kExpected[x]);
  }
}

TEST_CASE("Offset modes retain their indexed depths and Mode 4 BG1 direct color without valid offsets",
          "[unit][ppu][opt]") {
  for (uint8_t mode : {uint8_t{2U}, uint8_t{4U}}) {
    for (bool direct : {false, true}) {
      CAPTURE(mode, direct);
      OffsetFixture f(mode);
      WriteCgramWord(f.snes, mode == 2U ? 0x5DU : 0xE3U, 0x001FU, f.now);
      WriteCgramWord(f.snes, mode == 2U ? 0x32U : 0x0EU, 0x03E0U, f.now);
      uint8_t bg1[64] = {}, bg2[64] = {};
      bg1[0] = bg1[3] = mode == 2U ? 13U : 0xE3U;
      bg2[0] = bg2[1] = bg2[3] = 2U;
      f.Tile(0U, 1U, bg1);
      f.Tile(1U, 1U, bg2);
      for (uint16_t column : {uint16_t{0U}, uint16_t{1U}}) {
        WriteVramWord(f.snes, static_cast<uint16_t>(0x4000U + column), 0x3401U, f.now);
        WriteVramWord(f.snes, static_cast<uint16_t>(0x4400U + column), 0x0C01U, f.now);
      }
      WriteVramWord(f.snes, 0x5000U, 0x8018U, f.now);  // Selector alone is not a validity bit.
      WriteVramWord(f.snes, 0x5020U, 0x0010U, f.now);
      f.Write(sppu::regs::kCgwsel, direct ? 1U : 0U);
      f.Write(sppu::regs::kTm, 3U);
      REQUIRE(f.now < 1452U);
      f.Render();
      const uint16_t bg1_color = mode == 4U && direct ? 0x720EU : 0x001FU;
      REQUIRE(f.Pixel(0U) == bg1_color);
      REQUIRE(f.Pixel(1U) == 0x03E0U);  // BG2 stays indexed, including palette stride.
      REQUIRE(f.Pixel(2U) == 0U);       // Zero remains transparent even in direct color.
      REQUIRE(f.Pixel(8U) == bg1_color);
      REQUIRE(f.Pixel(9U) == 0x03E0U);
    }
  }
}

TEST_CASE("Offset modes never display BG3 or BG4 on either screen", "[unit][ppu][opt]") {
  for (uint8_t mode : {uint8_t{2U}, uint8_t{4U}}) {
    CAPTURE(mode);
    OffsetFixture f(mode);
    WriteCgramWord(f.snes, 0U, 1U, f.now);
    WriteCgramWord(f.snes, 1U, 0x7C00U, f.now);
    uint8_t pixels[64];
    for (uint8_t& pixel : pixels) pixel = 1U;
    WriteTile2bpp(f.snes, 0x3000U, 0U, pixels, f.now);
    WriteVramWord(f.snes, 0x5000U, 0x2000U, f.now);
    WriteVramWord(f.snes, 0x5400U, 0x2000U, f.now);
    f.Write(sppu::regs::kBg34Nba, 0x33U);
    f.Write(sppu::regs::kBg4Sc, 0x54U);
    f.Write(sppu::regs::kBgmode, static_cast<uint8_t>(mode | 8U));
    f.Write(sppu::regs::kTm, 0x0CU);
    f.Write(sppu::regs::kTs, 0x0CU);
    f.Write(sppu::regs::kCgwsel, 2U);
    f.Write(sppu::regs::kCgadsub, 0x3FU);
    f.Write(sppu::regs::kColdata, 0x42U);
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(0U) == 0x0041U);  // Main backdrop red 1 plus fixed sub green 2.
  }
}

TEST_CASE("Mode 2 independently enables horizontal and vertical offsets for each background", "[unit][ppu][opt]") {
  for (uint8_t bg : {uint8_t{0U}, uint8_t{1U}}) {
    CAPTURE(bg);
    OffsetFixture f(2U);
    const uint16_t map = bg == 0U ? 0x4000U : 0x4400U;
    const uint16_t valid = bg == 0U ? 0x2000U : 0x4000U;
    const uint16_t other = bg == 0U ? 0x4000U : 0x2000U;
    f.Write(sppu::regs::kTm, static_cast<uint8_t>(1U << bg));
    f.Scroll(bg == 0U ? sppu::regs::kBg1Hofs : sppu::regs::kBg2Hofs, 16U);
    f.Scroll(bg == 0U ? sppu::regs::kBg1Vofs : sppu::regs::kBg2Vofs, 24U);
    for (uint8_t color = 1U; color <= 4U; ++color) f.Solid(bg, color, color);
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 98U), 1U, f.now);   // Ordinary (16,24).
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 105U), 2U, f.now);  // H only: (72,24).
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 36U), 3U, f.now);   // V only: (32,8).
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 43U), 4U, f.now);   // H and V: (88,8).
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 102U), 1U, f.now);  // Neither: (48,24).
    for (uint16_t column = 0; column < 4U; ++column) {
      const uint16_t hvalid = column == 0U || column == 2U ? valid : other;
      const uint16_t vvalid = column == 1U || column == 2U ? valid : other;
      WriteVramWord(f.snes, static_cast<uint16_t>(0x5000U + column), static_cast<uint16_t>(hvalid | 64U), f.now);
      WriteVramWord(f.snes, static_cast<uint16_t>(0x5020U + column), static_cast<uint16_t>(vvalid | 8U), f.now);
    }
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(0U) == 1U);
    REQUIRE(f.Pixel(8U) == 2U);
    REQUIRE(f.Pixel(16U) == 3U);
    REQUIRE(f.Pixel(24U) == 4U);
    REQUIRE(f.Pixel(32U) == 1U);
  }
}

TEST_CASE("Mode 4 selects one offset axis and requires the selected background validity bit", "[unit][ppu][opt]") {
  for (uint8_t bg : {uint8_t{0U}, uint8_t{1U}}) {
    CAPTURE(bg);
    OffsetFixture f(4U);
    const uint16_t map = bg == 0U ? 0x4000U : 0x4400U;
    const uint16_t valid = bg == 0U ? 0x2000U : 0x4000U;
    const uint16_t other = bg == 0U ? 0x4000U : 0x2000U;
    f.Write(sppu::regs::kTm, static_cast<uint8_t>(1U << bg));
    f.Scroll(bg == 0U ? sppu::regs::kBg1Hofs : sppu::regs::kBg2Hofs, 16U);
    f.Scroll(bg == 0U ? sppu::regs::kBg1Vofs : sppu::regs::kBg2Vofs, 16U);
    for (uint8_t color = 1U; color <= 3U; ++color) f.Solid(bg, color, color);
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 66U), 1U, f.now);
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 73U), 2U, f.now);
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 36U), 3U, f.now);
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 69U), 1U, f.now);
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 70U), 1U, f.now);
    WriteVramWord(f.snes, 0x5000U, static_cast<uint16_t>(valid | 64U), f.now);
    WriteVramWord(f.snes, 0x5001U, static_cast<uint16_t>(valid | 0x8008U), f.now);
    WriteVramWord(f.snes, 0x5002U, static_cast<uint16_t>(other | 0x8040U), f.now);
    WriteVramWord(f.snes, 0x5003U, 0x8040U, f.now);
    WriteVramWord(f.snes, 0x5020U, static_cast<uint16_t>(valid | 0x8008U), f.now);  // Must not supply a second axis.
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(0U) == 1U);
    REQUIRE(f.Pixel(8U) == 2U);   // H replaces 16 with 64, V stays 16.
    REQUIRE(f.Pixel(16U) == 3U);  // V replaces 16 with 8, H stays 16.
    REQUIRE(f.Pixel(24U) == 1U);
    REQUIRE(f.Pixel(32U) == 1U);
  }
}

TEST_CASE("Offset modes exempt the first partial tile and preserve only destination fine horizontal scroll",
          "[unit][ppu][opt]") {
  for (uint8_t mode : {uint8_t{2U}, uint8_t{4U}}) {
    CAPTURE(mode);
    OffsetFixture f(mode);
    uint8_t first[64], offset[64];
    for (uint16_t pixel = 0; pixel < 64U; ++pixel) {
      first[pixel] = static_cast<uint8_t>(1U + pixel % 8U);
      offset[pixel] = static_cast<uint8_t>(8U + pixel % 8U);
    }
    f.Tile(0U, 1U, first);
    f.Tile(0U, 2U, offset);
    f.Solid(0U, 3U, 2U);
    WriteVramWord(f.snes, 0x4001U, 1U, f.now);
    WriteVramWord(f.snes, 0x4009U, 2U, f.now);
    WriteVramWord(f.snes, 0x4012U, 3U, f.now);
    WriteVramWord(f.snes, 0x5000U, 0x2047U, f.now);
    WriteVramWord(f.snes, 0x5001U, 0x2087U, f.now);
    f.Scroll(sppu::regs::kBg1Hofs, 13U);
    f.Scroll(sppu::regs::kBg3Hofs, 7U);  // BG3 fine scroll and offset-entry fine bits are ignored.
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(0U) == 6U);
    REQUIRE(f.Pixel(2U) == 8U);
    REQUIRE(f.Pixel(3U) == 8U);  // First offset begins after just three visible pixels.
    REQUIRE(f.Pixel(7U) == 12U);
    REQUIRE(f.Pixel(10U) == 15U);
    REQUIRE(f.Pixel(11U) == 2U);  // Next BG3 column, not screen-aligned x=16.
  }
}

TEST_CASE("Mode 2 fixes the BG3 lookup row while distinct vertical offsets can share a cached source X",
          "[unit][ppu][opt]") {
  OffsetFixture f(2U);
  uint8_t first[64], second[64];
  for (uint16_t pixel = 0; pixel < 64U; ++pixel) {
    first[pixel] = pixel < 8U ? 1U : 4U;
    second[pixel] = pixel < 8U ? 2U : 5U;
  }
  f.Tile(0U, 1U, first);
  f.Tile(0U, 2U, second);
  f.Solid(0U, 3U, 3U);
  WriteVramWord(f.snes, 0x4009U, 1U, f.now);
  WriteVramWord(f.snes, 0x4029U, 2U, f.now);
  WriteVramWord(f.snes, 0x43E9U, 3U, f.now);
  f.Scroll(sppu::regs::kBg3Vofs, 24U);
  WriteVramWord(f.snes, 0x5060U, 0x2040U, f.now);
  WriteVramWord(f.snes, 0x5061U, 0x2038U, f.now);
  WriteVramWord(f.snes, 0x5062U, 0x2030U, f.now);
  WriteVramWord(f.snes, 0x5080U, 0x2000U, f.now);
  WriteVramWord(f.snes, 0x5081U, 0x2008U, f.now);
  WriteVramWord(f.snes, 0x5082U, 0x23FFU, f.now);
  REQUIRE(f.now < 1452U);
  f.Render();
  REQUIRE(f.Pixel(8U) == 1U);   // All three columns address source X=72.
  REQUIRE(f.Pixel(16U) == 2U);  // But source Y is 0, 8, and 1023.
  REQUIRE(f.Pixel(24U) == 3U);
  REQUIRE(f.Pixel(8U, 1U) == 4U);  // Screen Y is added to the replacement offset.
  REQUIRE(f.Pixel(16U, 1U) == 5U);
  REQUIRE(f.Pixel(24U, 1U) == 1U);  // 1023 + 1 wraps.
  REQUIRE(f.Pixel(8U, 8U) == 2U);   // BG3 lookup still uses rows 3/4, not rows 4/5.
}

TEST_CASE("Mode 2 BG3 lookup crosses each map layout seam and wraps its VRAM address", "[unit][ppu][opt]") {
  // H at (248,255)/(256,255), V at (248,263)/(256,263).
  // These are literal SNES word addresses for 64x32, 32x64, and 64x64 maps.
  constexpr uint16_t kAddresses[][4] = {
      {0x7FFFU, 0x83E0U, 0x7C1FU, 0x8000U},
      {0x7FFFU, 0x7FE0U, 0x801FU, 0x8000U},
      {0x7FFFU, 0x83E0U, 0x841FU, 0x8800U},
  };
  for (uint8_t layout = 1U; layout <= 3U; ++layout) {
    CAPTURE(layout);
    OffsetFixture f(2U);
    f.Solid(0U, 1U, 1U);
    f.Solid(0U, 2U, 2U);
    f.Write(sppu::regs::kBg3Sc, static_cast<uint8_t>(0x7CU | layout));
    f.Scroll(sppu::regs::kBg3Hofs, 255U);
    f.Scroll(sppu::regs::kBg3Vofs, 255U);
    WriteVramWord(f.snes, kAddresses[layout - 1U][0], 0x2040U, f.now);
    WriteVramWord(f.snes, kAddresses[layout - 1U][1], 0x2080U, f.now);
    WriteVramWord(f.snes, kAddresses[layout - 1U][2], 0x2008U, f.now);
    WriteVramWord(f.snes, kAddresses[layout - 1U][3], 0x2010U, f.now);
    WriteVramWord(f.snes, 0x4029U, 1U, f.now);
    WriteVramWord(f.snes, 0x4052U, 2U, f.now);
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(8U) == 1U);
    REQUIRE(f.Pixel(15U) == 1U);
    REQUIRE(f.Pixel(16U) == 2U);
  }
}

TEST_CASE("Mode 2 BG3 16x16 cells repeat offsets and can share horizontal and vertical lookup words",
          "[unit][ppu][opt]") {
  OffsetFixture f(0x42U);
  for (uint8_t color = 1U; color <= 6U; ++color) f.Solid(0U, color, color);
  WriteVramWord(f.snes, 0x5000U, 0x2008U, f.now);
  WriteVramWord(f.snes, 0x5001U, 0x2020U, f.now);
  WriteVramWord(f.snes, 0x5020U, 0x2010U, f.now);
  WriteVramWord(f.snes, 0x5021U, 0x2018U, f.now);
  WriteVramWord(f.snes, 0x4022U, 1U, f.now);
  WriteVramWord(f.snes, 0x4023U, 2U, f.now);
  WriteVramWord(f.snes, 0x4087U, 3U, f.now);
  WriteVramWord(f.snes, 0x4042U, 4U, f.now);
  WriteVramWord(f.snes, 0x4043U, 5U, f.now);
  WriteVramWord(f.snes, 0x4067U, 6U, f.now);
  SECTION("Both axes read the same 16-pixel row") {
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(8U) == 1U);
    REQUIRE(f.Pixel(16U) == 2U);
    REQUIRE(f.Pixel(24U) == 3U);
  }
  SECTION("BG3 fine vertical scroll separates the two lookup rows") {
    f.Scroll(sppu::regs::kBg3Vofs, 8U);
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(8U) == 4U);
    REQUIRE(f.Pixel(16U) == 5U);
    REQUIRE(f.Pixel(24U) == 6U);
  }
}

TEST_CASE("Mode 2 offsets each 8x8 half of a flipped 16x16 destination tile independently", "[unit][ppu][opt]") {
  for (uint8_t bg : {uint8_t{0U}, uint8_t{1U}}) {
    CAPTURE(bg);
    OffsetFixture f(0x32U);
    const uint16_t map = bg == 0U ? 0x4000U : 0x4400U;
    const uint16_t valid = bg == 0U ? 0x2000U : 0x4000U;
    f.Write(sppu::regs::kTm, static_cast<uint8_t>(1U << bg));
    f.Solid(bg, 1U, 1U);
    f.Solid(bg, 2U, 2U);
    f.Solid(bg, 17U, 3U);
    f.Solid(bg, 18U, 4U);
    WriteVramWord(f.snes, map, 1U, f.now);
    WriteVramWord(f.snes, static_cast<uint16_t>(map + 1U), 0xC001U, f.now);
    WriteVramWord(f.snes, 0x5000U, static_cast<uint16_t>(valid | 8U), f.now);
    WriteVramWord(f.snes, 0x5001U, valid, f.now);
    WriteVramWord(f.snes, 0x5002U, valid, f.now);
    WriteVramWord(f.snes, 0x5021U, static_cast<uint16_t>(valid | 8U), f.now);
    WriteVramWord(f.snes, 0x5022U, static_cast<uint16_t>(valid | 8U), f.now);
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(0U) == 1U);
    REQUIRE(f.Pixel(7U) == 1U);
    REQUIRE(f.Pixel(8U) == 4U);
    REQUIRE(f.Pixel(15U) == 4U);
    REQUIRE(f.Pixel(16U) == 2U);
    REQUIRE(f.Pixel(23U) == 2U);
    REQUIRE(f.Pixel(24U) == 1U);
  }
}

TEST_CASE("Queued BG3 writes update both offset backgrounds inside the current source tile", "[unit][ppu][opt]") {
  OffsetFixture f(2U);
  WriteCgramWord(f.snes, 1U, 1U, f.now);
  WriteCgramWord(f.snes, 2U, 0x0020U, f.now);
  WriteCgramWord(f.snes, 3U, 4U, f.now);
  WriteCgramWord(f.snes, 4U, 0x0080U, f.now);
  f.Solid(0U, 1U, 1U);
  f.Solid(0U, 2U, 3U);
  f.Solid(1U, 1U, 2U);
  f.Solid(1U, 2U, 4U);
  WriteVramWord(f.snes, 0x4001U, 1U, f.now);
  WriteVramWord(f.snes, 0x4021U, 2U, f.now);
  WriteVramWord(f.snes, 0x4401U, 1U, f.now);
  WriteVramWord(f.snes, 0x4421U, 2U, f.now);
  WriteVramWord(f.snes, 0x5000U, 0x6000U, f.now);
  WriteVramWord(f.snes, 0x5020U, 0x6000U, f.now);
  WriteVramWord(f.snes, 0x5001U, 0x6000U, f.now);
  WriteVramWord(f.snes, 0x5021U, 0x6008U, f.now);
  WriteVramWord(f.snes, 0x5040U, 0x6000U, f.now);
  WriteVramWord(f.snes, 0x5060U, 0x6008U, f.now);
  WriteVramWord(f.snes, 0x5400U, 0x6000U, f.now);
  WriteVramWord(f.snes, 0x5420U, 0x6008U, f.now);
  f.Write(sppu::regs::kTs, 2U);
  f.Write(sppu::regs::kCgwsel, 2U);
  f.Write(sppu::regs::kCgadsub, 1U);
  REQUIRE(f.now < 1452U);
  f.Write(sppu::regs::kInidisp, 0x0FU);
  f.now = 1452U + 12U * 4U;
  SECTION("BG3SC changes the offset table") { f.Write(sppu::regs::kBg3Sc, 0x54U); }
  SECTION("BG3HOFS changes the offset column") { f.Scroll(sppu::regs::kBg3Hofs, 8U); }
  SECTION("BG3VOFS changes the offset rows") { f.Scroll(sppu::regs::kBg3Vofs, 16U); }
  uint16_t expected = 0x0084U;
  SECTION("active VRAM writes leave the offset word intact") {
    WriteVramWord(f.snes, 0x5020U, 0x6008U, f.now);
    expected = 0x0021U;
  }
  f.snes.GetPpu().CatchUpTo(kFrameEndNtsc);
  REQUIRE(f.Pixel(8U) == 0x0021U);
  REQUIRE(f.Pixel(11U) == 0x0021U);  // Already-emitted main and sub pixels survive.
  REQUIRE(f.Pixel(13U) == expected);
  REQUIRE(f.Pixel(15U) == expected);
}

TEST_CASE("Offset modes apply mosaic source coordinates before choosing the BG3 offset column", "[unit][ppu][opt]") {
  for (uint8_t mode : {uint8_t{2U}, uint8_t{4U}}) {
    CAPTURE(mode);
    OffsetFixture f(mode);
    for (uint8_t character = 1U; character <= 3U; ++character) {
      uint8_t pixels[64];
      for (uint16_t pixel = 0; pixel < 64U; ++pixel) {
        pixels[pixel] = static_cast<uint8_t>(character + (pixel / 8U == 6U ? 3U : 0U));
      }
      f.Tile(0U, character, pixels);
    }
    WriteVramWord(f.snes, 0x4000U, 1U, f.now);
    if (mode == 2U) {
      WriteVramWord(f.snes, 0x5000U, 0x2040U, f.now);
      WriteVramWord(f.snes, 0x5001U, 0x2080U, f.now);
      WriteVramWord(f.snes, 0x5020U, 0x2008U, f.now);
      WriteVramWord(f.snes, 0x5021U, 0x2010U, f.now);
      WriteVramWord(f.snes, 0x4029U, 2U, f.now);
      WriteVramWord(f.snes, 0x4052U, 3U, f.now);
    } else {
      WriteVramWord(f.snes, 0x5000U, 0xA008U, f.now);
      WriteVramWord(f.snes, 0x5001U, 0xA010U, f.now);
      WriteVramWord(f.snes, 0x4021U, 2U, f.now);
      WriteVramWord(f.snes, 0x4042U, 3U, f.now);
    }
    f.Scroll(sppu::regs::kBg1Hofs, 5U);
    f.Write(sppu::regs::kMosaic, 0x51U);  // 6x6 blocks cross both offset boundaries (x=3 and x=11).
    REQUIRE(f.now < 1452U);
    f.Render();
    for (uint32_t y = 0; y < 12U; ++y) {
      for (uint32_t x = 0; x < 18U; ++x) {
        CAPTURE(x, y);
        REQUIRE(f.Pixel(x, y) == 1U + x / 6U + (y >= 6U ? 3U : 0U));
      }
    }
  }
}

TEST_CASE("Mode 4 offset direct color on either screen composes with layer and color windows", "[unit][ppu][opt]") {
  for (bool direct_main : {true, false}) {
    CAPTURE(direct_main);
    OffsetFixture f(4U);
    WriteCgramWord(f.snes, 0U, 1U, f.now);
    WriteCgramWord(f.snes, 0x49U, 0x7FFFU, f.now);
    WriteCgramWord(f.snes, 0x0EU, 0x1882U, f.now);
    f.Solid(0U, 1U, 0x49U);
    f.Solid(1U, 1U, 2U);
    WriteVramWord(f.snes, 0x4009U, 0x1C01U, f.now);  // BG1 R=6, G=6, B=12.
    WriteVramWord(f.snes, 0x4409U, 0x0C01U, f.now);  // BG2 R=2, G=4, B=6.
    WriteVramWord(f.snes, 0x5000U, 0x6040U, f.now);
    f.Write(sppu::regs::kTm, direct_main ? 1U : 2U);
    f.Write(sppu::regs::kTs, direct_main ? 2U : 1U);
    f.Write(sppu::regs::kWh0, 10U);
    f.Write(sppu::regs::kWh1, 13U);
    f.Write(sppu::regs::kW12Sel, 2U);
    f.Write(direct_main ? sppu::regs::kTmw : sppu::regs::kTsw, 1U);
    f.Write(sppu::regs::kWh2, 12U);
    f.Write(sppu::regs::kWh3, 15U);
    f.Write(sppu::regs::kWObjSel, 0x80U);
    f.Write(sppu::regs::kCgwsel, 0x13U);
    f.Write(sppu::regs::kCgadsub, 0x23U);
    f.Write(sppu::regs::kColdata, 0x23U);
    REQUIRE(f.now < 1452U);
    f.Render();
    REQUIRE(f.Pixel(0U) == 1U);
    REQUIRE(f.Pixel(8U) == (direct_main ? 0x30C6U : 0x1882U));
    REQUIRE(f.Pixel(10U) == (direct_main ? 1U : 0x1882U));
    REQUIRE(f.Pixel(12U) == (direct_main ? 0x1883U : 0x1885U));
    REQUIRE(f.Pixel(14U) == 0x4948U);
  }
}

TEST_CASE("Offset modes preserve every adjacent BG and OBJ priority boundary on both screens", "[unit][ppu][opt]") {
  for (uint8_t mode : {uint8_t{2U}, uint8_t{4U}}) {
    CAPTURE(mode);
    OffsetFixture f(mode);
    f.Write(sppu::regs::kInidisp, 0x8F);
    WriteCgramWord(f.snes, mode == 2U ? 13U : 0xE3U, 4U, f.now);
    WriteCgramWord(f.snes, mode == 2U ? 0x32U : 0x0EU, 0x1000U, f.now);
    WriteCgramWord(f.snes, 0xC1U, 0x0080U, f.now);
    f.Solid(0U, 0U, mode == 2U ? 13U : 0xE3U);
    f.Solid(1U, 0U, 2U);
    uint8_t obj[64];
    for (uint8_t& pixel : obj) pixel = 1U;
    WriteTile4bpp(f.snes, 0x0000U, 1U, obj, f.now);
    // OBJ3 > BG1H > OBJ2 > BG2H > OBJ1 > BG1L > OBJ0 > BG2L.
    constexpr uint16_t kBg1[] = {0x2000U, 0x2000U, 1U, 1U, 0U, 0U, 1U, 1U, 0x2000U, 0U, 0U};
    constexpr uint16_t kBg2[] = {1U, 1U, 0x2C00U, 0x2C00U, 1U, 1U, 0x0C00U, 0x0C00U, 0x2C00U, 0x0C00U, 0x2C00U};
    constexpr uint8_t kObjPriorities[] = {3U, 2U, 2U, 1U, 1U, 0U, 0U};
    for (uint16_t column = 0; column < 11U; ++column) {
      WriteVramWord(f.snes, static_cast<uint16_t>(0x4010U + column), kBg1[column], f.now);
      WriteVramWord(f.snes, static_cast<uint16_t>(0x4410U + column), kBg2[column], f.now);
      WriteVramWord(f.snes, static_cast<uint16_t>(0x5007U + column), 0x6040U, f.now);
      if (column < 7U) {
        WriteOamLowEntry(f.snes, static_cast<uint8_t>(column), static_cast<uint8_t>(64U + column * 8U), 0U, 1U,
                         static_cast<uint8_t>((static_cast<uint32_t>(kObjPriorities[column]) << 4U) | 0x08U), f.now);
      }
    }
    f.Write(sppu::regs::kInidisp, 0x0F);
    f.Write(sppu::regs::kTm, 0x13U);
    f.Write(sppu::regs::kTs, 0x13U);
    f.Write(sppu::regs::kCgwsel, 2U);
    f.Write(sppu::regs::kCgadsub, 0x3FU);
    REQUIRE(f.now < 1452U);
    // Allow the line-ahead OBJ pipeline to see the complete fixture.
    f.snes.GetPpu().CatchUpTo(2U * kFrameEndNtsc);
    constexpr uint16_t kExpected[] = {0x0100U, 8U, 0x0100U, 0x2000U, 0x0100U, 8U, 0x0100U, 0x2000U, 8U, 8U, 0x2000U};
    for (uint32_t column = 0; column < 11U; ++column) {
      CAPTURE(column);
      REQUIRE(f.Pixel(64U + column * 8U) == kExpected[column]);
    }
  }
}

TEST_CASE("MOSAIC repeats the enabled BG's upper-left source pixel", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  const TimeMasterT now = ConfigureIndexedMosaicBg1(snes, 0x31U);  // 4×4 blocks, BG1 enabled.
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // The indexed tile's first row is 1,2,3,...; the 4×4 blocks therefore
  // sample colors 1 and 5 at x=0 and x=4. The second block-row samples row 4.
  REQUIRE(view.pixels[0U * view.stride + 0U] == 1U);
  REQUIRE(view.pixels[3U * view.stride + 3U] == 1U);
  REQUIRE(view.pixels[0U * view.stride + 4U] == 5U);
  REQUIRE(view.pixels[3U * view.stride + 7U] == 5U);
  REQUIRE(view.pixels[4U * view.stride + 0U] == 3U);
  REQUIRE(view.pixels[7U * view.stride + 3U] == 3U);
}

TEST_CASE("MOSAIC does not affect a background whose enable bit is clear", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  const TimeMasterT now = ConfigureIndexedMosaicBg1(snes, 0x32U);  // 4×4 blocks, BG2 only.
  REQUIRE(now < 1452U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  REQUIRE(view.pixels[0U * view.stride + 3U] == 4U);
  REQUIRE(view.pixels[3U * view.stride + 0U] == 10U);
}

TEST_CASE("MOSAIC defers a mid-frame vertical size change until the current block ends", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  const TimeMasterT now = ConfigureIndexedMosaicBg1(snes, 0x31U);  // Start with 4×4 BG1 mosaic.
  REQUIRE(now < 1452U);

  // V=1 starts at cycle 1364 and its visible region at 1452. This write lands
  // during that first visible line: horizontal blocks become 2 pixels wide
  // immediately, but the first vertical block must remain four lines tall.
  BusWrite(snes, sppu::regs::kMosaic, 0x11U, /*now=*/1600U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  REQUIRE(view.pixels[0U * view.stride + 0U] == 1U);
  REQUIRE(view.pixels[1U * view.stride + 0U] == 1U);
  REQUIRE(view.pixels[3U * view.stride + 0U] == 1U);
  REQUIRE(view.pixels[4U * view.stride + 0U] == 3U);
  REQUIRE(view.pixels[5U * view.stride + 0U] == 3U);
  REQUIRE(view.pixels[6U * view.stride + 0U] == 4U);
  REQUIRE(view.pixels[0U * view.stride + 38U] == 7U);
}

TEST_CASE("Mode 1 BG1 hflip + vflip mirror the 8x8 tile pattern", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);  // red
  WriteCgramWord(snes, 2U, 0x03E0U, now);  // green
  WriteCgramWord(snes, 3U, 0x7C00U, now);  // blue

  // Tile pattern marks (col=0,row=0)=red, (col=7,row=0)=green, (col=0,row=7)=blue.
  uint8_t tile[64] = {};
  tile[0 * 8 + 0] = 1;
  tile[0 * 8 + 7] = 2;
  tile[7 * 8 + 0] = 3;
  WriteTile4bpp(snes, 0x1000U, 0, tile, now);

  // Tilemap (0,0) = char 0, hflip + vflip set (bits 14, 15).
  WriteVramWord(snes, 0x0000U, 0xC000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg2Sc, 0x00U, now++);  // disable BG2 (default tile 0 → backdrop via TM)
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // After hflip+vflip, (col=0,row=0) source maps to rendered (col=7,row=7).
  REQUIRE(view.pixels[7U * view.stride + 7U] == 0x001FU);  // red, was source (0,0)
  REQUIRE(view.pixels[7U * view.stride + 0U] == 0x03E0U);  // green, was source (7,0)
  REQUIRE(view.pixels[0U * view.stride + 7U] == 0x7C00U);  // blue, was source (0,7)
}

TEST_CASE("Mode 1 BG1 16x16 tile picks the right 8x8 sub-tile", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);  // red    (TL filler)
  WriteCgramWord(snes, 2U, 0x03E0U, now);  // green  (TR filler)
  WriteCgramWord(snes, 3U, 0x7C00U, now);  // blue   (BL filler)
  WriteCgramWord(snes, 4U, 0x7FFFU, now);  // white  (BR filler)

  // Sub-tile char indices: TL=0, TR=1, BL=0x10, BR=0x11.
  auto write_solid = [&](uint16_t char_idx, uint8_t color) {
    uint8_t buf[64];
    for (uint16_t i = 0; i < 64; ++i) buf[i] = color;
    WriteTile4bpp(snes, 0x1000U, char_idx, buf, now);
  };
  write_solid(0x0000U, 1U);  // TL = red
  write_solid(0x0001U, 2U);  // TR = green
  write_solid(0x0010U, 3U);  // BL = blue
  write_solid(0x0011U, 4U);  // BR = white

  // Tilemap (0,0) = char 0, no flip.
  WriteVramWord(snes, 0x0000U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  // BGMODE=1, BG1 16x16 tile size (bit 4 set).
  BusWrite(snes, sppu::regs::kBgmode, static_cast<uint8_t>(0x01U | sppu::regs::kBgmodeBg1TileSizeMask), now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // TL quadrant (cols 0..7, rows 0..7) = red.
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x001FU);
  REQUIRE(view.pixels[7U * view.stride + 7U] == 0x001FU);
  // TR (cols 8..15, rows 0..7) = green.
  REQUIRE(view.pixels[0U * view.stride + 8U] == 0x03E0U);
  REQUIRE(view.pixels[7U * view.stride + 15U] == 0x03E0U);
  // BL (cols 0..7, rows 8..15) = blue.
  REQUIRE(view.pixels[8U * view.stride + 0U] == 0x7C00U);
  REQUIRE(view.pixels[15U * view.stride + 7U] == 0x7C00U);
  // BR (cols 8..15, rows 8..15) = white.
  REQUIRE(view.pixels[8U * view.stride + 8U] == 0x7FFFU);
  REQUIRE(view.pixels[15U * view.stride + 15U] == 0x7FFFU);
}

TEST_CASE("Mode 1 64x32 layout fetches second tilemap screen past the seam", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);  // red    (tile 0)
  WriteCgramWord(snes, 2U, 0x03E0U, now);  // green  (tile 1)

  // Tile 0 = solid red, Tile 1 = solid green.
  uint8_t solid_red[64];
  for (uint16_t i = 0; i < 64; ++i) solid_red[i] = 1U;
  uint8_t solid_green[64];
  for (uint16_t i = 0; i < 64; ++i) solid_green[i] = 2U;
  WriteTile4bpp(snes, 0x1000U, 0, solid_red, now);
  WriteTile4bpp(snes, 0x1000U, 1, solid_green, now);

  // Left screen at word 0x0000 — fill row 0 entries with char 0 (red).
  // Right screen at word 0x0400 — fill row 0 entries with char 1 (green).
  // Only need entry 0 of each, but write a couple to be sure.
  for (uint16_t c = 0; c < 4; ++c) {
    WriteVramWord(snes, static_cast<uint16_t>(0x0000U + c), 0x0000U, now);  // char 0
    WriteVramWord(snes, static_cast<uint16_t>(0x0400U + c), 0x0001U, now);  // char 1
  }
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  // BGMODE=1, BG1 8x8.
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  // BG1SC: tilemap base 0, layout = 64x32 (bits 1:0 = 1).
  BusWrite(snes, sppu::regs::kBg1Sc, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);

  // Set BG1 H scroll = 32*8 = 256 so the visible window starts in the right
  // (second) screen. Scroll value 256 = 0x100; write low=0x00, high=0x01.
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // With H scroll = 256, screen column 0 maps to tile column 32 (in the
  // second 32-wide screen, char 1 = green).
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x03E0U);
}

TEST_CASE("BG scroll write-twice latch matches the fullsnes BG_old formula", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  // BG1HOFS first write 0x80 (Curr=0x80, Prev_old=0, Reg_old=0):
  //   BG1HOFS = (0x80<<8) | (0&~7) | ((0>>8)&7) = 0x8000 → masked to 10 bits = 0x000.
  //   Prev = 0x80.
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x80U, now++);

  // BG1HOFS second write 0x05 (Curr=0x05, Prev_old=0x80, Reg_old=0x000):
  //   BG1HOFS = (0x05<<8) | (0x80 & ~7) | ((0x000>>8)&7)
  //           = 0x0500 | 0x80 | 0 = 0x0580 → masked = 0x180.
  //   Prev = 0x05.
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x05U, now++);

  // BG1VOFS first write 0x12 (Curr=0x12, Prev_old=0x05):
  //   BG1VOFS = (0x12<<8) | 0x05 = 0x1205 → masked = 0x005.
  //   Prev = 0x12.
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x12U, now++);

  // BG1VOFS second write 0x07 (Curr=0x07, Prev_old=0x12):
  //   BG1VOFS = (0x07<<8) | 0x12 = 0x0712 → masked = 0x312.
  //   Prev = 0x07.
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x07U, now++);

  // Force a catch-up so the log replays.
  (void)BusRead(snes, sppu::regs::kStat77, now++);

  REQUIRE(ppu.GetBgHofs(0) == 0x180U);
  REQUIRE(ppu.GetBgVofs(0) == 0x312U);
}

TEST_CASE("BG1HOFS smooth-scroll preserves bit 2 of the low byte", "[unit][ppu]") {
  // Regression: SMW writes BG1HOFS as low-then-high every frame. When the
  // game increments scroll by one pixel per frame, the low byte sweeps
  // 0..255. Earlier code stored bg_hofs_ pre-masked to 10 bits, which
  // discarded bit 10 of the raw shift-in — that bit is exactly bit 2 of
  // the previously written "Curr". On the very next write, the fullsnes
  // "((BGnHOFS_old>>8) & 7)" feedback term then yielded only 2 bits of
  // the previous Curr, clearing bit 2 of the final effective offset.
  //
  // Observable symptom in SMW: BG visibly scrolled backwards 4 pixels
  // when H_low crossed bit 2, then snapped forward 8 when bit 3 caught
  // up. This test pins down the per-pixel offset for low bytes 0..15
  // (always with high byte = 0).
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  for (uint8_t lo = 0; lo < 16U; ++lo) {
    BusWrite(snes, sppu::regs::kBg1Hofs, lo, now++);
    BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
    (void)BusRead(snes, sppu::regs::kStat77, now++);
    INFO("low byte = " << static_cast<int>(lo));
    REQUIRE(ppu.GetBgHofs(0) == static_cast<uint16_t>(lo));
  }
}

TEST_CASE("Mode 1 BG3 priority bit sends BG3 prio-1 above BG1 prio-1", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);   // red    (BG1)
  WriteCgramWord(snes, 16U, 0x03E0U, now);  // BG3 palette group 0, color... actually
  // For BG3 (2bpp), palette group N color C → CGRAM index (N << 2) | C.
  // We want palette group 4 (so index = 4*4 = 16) color 1 → green at CGRAM[17].
  WriteCgramWord(snes, 17U, 0x03E0U, now);  // green (BG3 palette 4 color 1)

  // BG1 char base 0x1000 words; BG3 char base 0x2000 words.
  // BG1 tile 0 = solid color 1 (red).
  uint8_t solid_red[64];
  for (uint16_t i = 0; i < 64; ++i) solid_red[i] = 1U;
  WriteTile4bpp(snes, 0x1000U, 0, solid_red, now);
  // BG3 tile 0 = solid 2bpp color 1.
  uint8_t solid_2bpp_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_2bpp_1[i] = 1U;
  WriteTile2bpp(snes, 0x2000U, 0, solid_2bpp_1, now);

  // BG1 tilemap at word 0x3000 — char 0, palette 0, priority=1.
  WriteVramWord(snes, 0x3000U, 0x2000U, now);  // bit 13 = priority
  // BG3 tilemap at word 0x3400 — char 0, palette 4, priority=1.
  // palette_group field = bits 10..12 = 4 → 4 << 10 = 0x1000.
  WriteVramWord(snes, 0x3400U, static_cast<uint16_t>(0x2000U | 0x1000U), now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  // BGMODE=1, BG3 priority bit set.
  BusWrite(snes, sppu::regs::kBgmode, static_cast<uint8_t>(0x01U | sppu::regs::kBgmodeBg3PriorityMask), now++);
  // BG1SC tilemap base = 0x3000 → (data & 0xFC) << 8 = 0x3000 → data = 0x30.
  BusWrite(snes, sppu::regs::kBg1Sc, 0x30U, now++);
  // BG3SC tilemap base = 0x3400 → data = 0x34.
  BusWrite(snes, sppu::regs::kBg3Sc, 0x34U, now++);
  // BG12NBA: BG1 char base nibble = 1.
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  // BG34NBA: BG3 char base nibble = 2.
  BusWrite(snes, sppu::regs::kBg34Nba, 0x02U, now++);
  // No scroll.
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Vofs, 0x00U, now++);
  // TM: enable BG1 + BG3.
  BusWrite(snes, sppu::regs::kTm, static_cast<uint8_t>(sppu::regs::kTmBg1Mask | sppu::regs::kTmBg3Mask), now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // With BG3 priority bit set, BG3 prio-1 wins over BG1 prio-1 → green.
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x03E0U);
}

TEST_CASE("Mode 1 TM mask disables BG1, exposes BG2 contribution", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);  // red   (BG1)
  WriteCgramWord(snes, 2U, 0x03E0U, now);  // green (BG2)

  // BG1 char base 0x1000 (nibble 1), BG2 char base 0x2000 (nibble 2). Both 4bpp.
  uint8_t bg1_red[64];
  for (uint16_t i = 0; i < 64; ++i) bg1_red[i] = 1U;
  uint8_t bg2_green[64];
  for (uint16_t i = 0; i < 64; ++i) bg2_green[i] = 2U;
  WriteTile4bpp(snes, 0x1000U, 0, bg1_red, now);
  WriteTile4bpp(snes, 0x2000U, 0, bg2_green, now);

  // BG1 tilemap at word 0x3000, char 0 priority 0.
  WriteVramWord(snes, 0x3000U, 0x0000U, now);
  // BG2 tilemap at word 0x3400, char 0 priority 0.
  WriteVramWord(snes, 0x3400U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x30U, now++);  // 0x3000 word base
  BusWrite(snes, sppu::regs::kBg2Sc, 0x34U, now++);  // 0x3400 word base
  // BG12NBA: BG1 nibble=1 → 0x1000, BG2 nibble=2 → 0x2000.
  BusWrite(snes, sppu::regs::kBg12Nba, static_cast<uint8_t>(0x01U | (0x02U << 4U)), now++);
  // No scroll for either BG.
  for (uint16_t reg : {sppu::regs::kBg1Hofs, sppu::regs::kBg1Hofs, sppu::regs::kBg1Vofs, sppu::regs::kBg1Vofs,
                       sppu::regs::kBg2Hofs, sppu::regs::kBg2Hofs, sppu::regs::kBg2Vofs, sppu::regs::kBg2Vofs}) {
    BusWrite(snes, reg, 0x00U, now++);
  }
  // TM: disable BG1, enable BG2.
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg2Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // BG1 disabled in TM → BG2's green wins.
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x03E0U);
}

TEST_CASE("Mode 1 transparent BG pixels fall through to backdrop", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x7C1FU, now);  // backdrop = magenta
  WriteCgramWord(snes, 1U, 0x001FU, now);  // (unused) red

  // BG1 tile 0 = all transparent (color index 0 everywhere).
  uint8_t empty[64] = {};
  WriteTile4bpp(snes, 0x1000U, 0, empty, now);
  WriteVramWord(snes, 0x0000U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // BG1 transparent everywhere → backdrop magenta.
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x7C1FU);
  REQUIRE(view.pixels[10U * view.stride + 200U] == 0x7C1FU);
}

TEST_CASE("Redirected CGRAM reads share PPU2 with model-specific status across mixed accesses",
          "[unit][ppu][cgram][model]") {
  for (const auto model : {ConsoleModel::kThreeChip, ConsoleModel::kEarlyThreeChip, ConsoleModel::kOneChip}) {
    SNES snes;
    snes.SetConsoleModelPending(model);
    snes.Reset();
    TimeMasterT now = 0;
    WriteCgramWord(snes, 0, 0x3584, now);
    WriteCgramWord(snes, 255, 0x1234, now);
    BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);
    BusWrite(snes, sppu::regs::kCgAdd, 255, now++);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 1600).data == 0x84);
    // Restart the shared phase without replacing PPU2, then buffer a low write.
    BusWrite(snes, sppu::regs::kCgAdd, 255, 1610);
    BusWrite(snes, sppu::regs::kCgData, 0x56, 1620);
    REQUIRE((BusRead(snes, sppu::regs::kStat77, 1630).data & 0x0F) == 1);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 1640).data == 0xB5);
    REQUIRE(snes.GetPpu().GetCgadd() == 0);
    REQUIRE(snes.GetPpu().GetCgram()[255] == 0x1234);
    const uint8_t version = model == ConsoleModel::kEarlyThreeChip ? 1 : 3;
    BusWrite(snes, CpuMmio::kWrioOffset, 0, 1645);
    REQUIRE(BusRead(snes, sppu::regs::kStat78, 1650).data == (0x60 | version));
    BusWrite(snes, CpuMmio::kWrioOffset, 0x80, 1655);
    REQUIRE(BusRead(snes, sppu::regs::kStat78, 1656).data == (0x60 | version));
    BusWrite(snes, sppu::regs::kCgData, 0xFF, 1660);
    REQUIRE(BusRead(snes, sppu::regs::kStat78, 1665).data == (0x20 | version));
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 1670).data == 0x35);
  }
}

TEST_CASE("Pending log overflow preserves the beam at a redirected CGRAM commit", "[unit][ppu][cgram]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  TimeMasterT now = 0;
  WriteCgramWord(snes, 0, 0x1234, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);
  BusWrite(snes, sppu::regs::kCgAdd, 7, now++);
  BusWrite(snes, sppu::regs::kCgData, 0xAA, now++);
  constexpr unsigned kLogSize = 16384;
  SECTION("commit in the completed part of the log") {
    BusWrite(snes, sppu::regs::kCgData, 0x55, 1652);  // Line 1, x=50.
    for (unsigned i = 7; i <= kLogSize; ++i) {
      BusWrite(snes, sppu::regs::kCgAdd, 7, 1656 + (i - 7) * 8);
    }
    ppu.CatchUpTo(kFrameEndNtsc);
    CHECK(ppu.BuildFrontView().pixels[49] == 0x1234);
    CHECK(ppu.BuildFrontView().pixels[50] == 0x55AA);
  }
  SECTION("commit in the unfinished dot stays queued") {
    for (unsigned i = 6; i < kLogSize - 1; ++i) {
      BusWrite(snes, sppu::regs::kTm, 0, i * 8);
    }
    constexpr TimeMasterT dot = 100 * sppu::regs::kNormalLineCycles + (22 + 50) * 4;
    BusWrite(snes, sppu::regs::kCgData, 0x55, dot + 1);
    BusWrite(snes, sppu::regs::kCgAdd, 7, dot + 2);
    ppu.CatchUpTo(kFrameEndNtsc);
    const auto view = ppu.BuildFrontView();
    CHECK(view.pixels[99 * view.stride + 50] == 0x1234);
    CHECK(view.pixels[99 * view.stride + 51] == 0x55AA);
  }
  CHECK(ppu.GetCgram()[0] == 0x55AA);
  CHECK(ppu.GetCgram()[7] == 0);
}

TEST_CASE("Partial-dot drains expose CGRAM to the CPU without recoloring the unfinished BG pixel",
          "[unit][ppu][cgram][replay]") {
  enum class Drain : uint8_t { kNone, kRead, kFullLog };
  for (const auto drain : {Drain::kNone, Drain::kRead, Drain::kFullLog}) {
    for (bool split : {false, true}) {
      CAPTURE(static_cast<int>(drain), split);
      SNES snes;
      Ppu& ppu = snes.GetPpu();
      TimeMasterT now = 0;
      BusWrite(snes, sppu::regs::kVmain, 0x80, now++);
      uint8_t pixels[64];
      std::fill_n(pixels, 64, 1);
      WriteTile2bpp(snes, 0x1000, 0, pixels, now);
      WriteCgramWord(snes, 1, 0x1234, now);
      BusWrite(snes, sppu::regs::kBg12Nba, 1, now++);
      BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
      BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);
      BusWrite(snes, sppu::regs::kCgAdd, 7, now++);
      BusWrite(snes, sppu::regs::kCgData, 0xAA, 1640);
      constexpr TimeMasterT kDot = 1652;  // Line 1, x=50.
      if (split) ppu.CatchUpTo(kDot + 1);
      if (drain == Drain::kFullLog) {
        // Empty the setup log, then force the no-compaction fallback.
        (void)BusRead(snes, sppu::regs::kStat77, kDot + 1);
        for (unsigned i = 1; i < 16384; ++i) BusWrite(snes, sppu::regs::kTs, 0, kDot + 1);
      }
      BusWrite(snes, sppu::regs::kCgData, 0x55, kDot + 1);
      if (drain == Drain::kFullLog) {
        BusWrite(snes, sppu::regs::kVmDataH, 0x77, kDot + 2);
        REQUIRE(ppu.GetPendingWriteCount() == 1);
        REQUIRE(ppu.GetCgram()[1] == 0x55AA);
      } else if (drain == Drain::kRead) {
        (void)BusRead(snes, sppu::regs::kStat77, kDot + 2);
        BusWrite(snes, sppu::regs::kTs, 0, kDot + 3);  // Force a second drain.
        REQUIRE(BusRead(snes, sppu::regs::kRdCgram, kDot + 3).data == 0xAA);
      }
      if (split) {
        ppu.CatchUpTo(kDot + 3);
        constexpr uint32_t kIndex = sppu::regs::kFrameBufferWidth + sppu::regs::kVisibleHStart + 50;
        constexpr uint32_t kBit = 1U << (kIndex % 8U);
        CHECK((ppu.GetDrawnMask()[kIndex / 8U] & kBit) == 0);
        ppu.CatchUpTo(kDot + 4);
        CHECK((ppu.GetDrawnMask()[kIndex / 8U] & kBit) != 0);
        CHECK(ppu.GetBackBuffer()[kIndex] == 0x1234);
      }
      ppu.CatchUpTo(kFrameEndNtsc);
      const auto view = ppu.BuildFrontView();
      CHECK(view.pixels[49] == 0x1234);
      CHECK(view.pixels[50] == 0x1234);
      CHECK(view.pixels[51] == 0x55AA);
      CHECK(ppu.GetVmadd() == (drain == Drain::kFullLog ? 0x1009 : 0x1008));
      BusWrite(snes, sppu::regs::kInidisp, 0x8F, kFrameEndNtsc);
      now = kFrameEndNtsc + 8;
      SetVramAddress(snes, 0x1008, now);
      CHECK(BusRead(snes, sppu::regs::kRdVramH, now).data == 0);
      CHECK(ppu.GetPendingWriteCount() == 0);
    }
  }
}

TEST_CASE("CGRAM reads and writes share byte phase and retain the write buffer", "[unit][ppu][cgram]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 0;
  WriteCgramWord(snes, 255, 0x1234, now);
  BusWrite(snes, sppu::regs::kCgAdd, 255, now++);
  BusWrite(snes, sppu::regs::kCgData, 0x56, now++);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, now++).data == 0x12);
  REQUIRE(ppu.GetCgadd() == 0);
  REQUIRE(ppu.GetCgram()[255] == 0x1234);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, now++).data == 0);
  BusWrite(snes, sppu::regs::kCgData, 0xFF, now++);
  (void)BusRead(snes, sppu::regs::kStat77, now++);
  REQUIRE(ppu.GetCgram()[0] == 0x7F56);
  REQUIRE(ppu.GetCgadd() == 1);
}

TEST_CASE("CGRAM selects the port address at each read and at high-byte commit", "[unit][ppu][cgram]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 0;
  WriteCgramWord(snes, 0, 0x1234, now);
  WriteCgramWord(snes, 7, 0x4567, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);
  BusWrite(snes, sppu::regs::kCgAdd, 7, now++);
  constexpr TimeMasterT line = 1364;
  SECTION("read crosses both ends of the access window") {
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, line + 87).data == 0x67);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, line + 88).data == 0x12);
    BusWrite(snes, sppu::regs::kCgAdd, 7, line + 100);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, line + 1095).data == 0x34);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, line + 1096).data == 0x45);
    REQUIRE(ppu.GetCgadd() == 8);
  }
  SECTION("queued write just before the trailing edge") {
    BusWrite(snes, sppu::regs::kCgData, 0xAA, line + 80);
    BusWrite(snes, sppu::regs::kCgData, 0x55, line + 1095);
    ppu.CatchUpTo(line * 2);
    REQUIRE(ppu.GetCgram()[0] == 0x55AA);
    REQUIRE(ppu.GetCgram()[7] == 0x4567);
    REQUIRE(ppu.GetCgadd() == 8);
  }
  SECTION("forced blank releases the address between bytes") {
    BusWrite(snes, sppu::regs::kCgData, 0xAA, line + 200);
    BusWrite(snes, sppu::regs::kInidisp, 0x80, line + 220);
    BusWrite(snes, sppu::regs::kCgData, 0x55, line + 240);
    ppu.CatchUpTo(line * 2);
    REQUIRE(ppu.GetCgram()[7] == 0x55AA);
    REQUIRE(ppu.GetCgram()[0] == 0x1234);
  }
  SECTION("pre-render and VBlank use CGADD") {
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 400).data == 0x67);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 225 * line + 400).data == 0x45);
  }
  SECTION("overscan extends contention through line 239") {
    BusWrite(snes, sppu::regs::kSetini, sppu::regs::kSetiniOverscanMask, now++);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 239 * line + 400).data == 0x34);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 240 * line + 400).data == 0x45);
  }
}

TEST_CASE("Direct-color BG1 leaves the sub-screen palette address on CGRAM", "[unit][ppu][cgram]") {
  SNES snes;
  snes.GetPpu().Reset();
  TimeMasterT now = 0;
  BusWrite(snes, sppu::regs::kVmain, 0x80, now++);
  uint8_t pixels[64];
  std::fill_n(pixels, 64, 0xE3);
  WriteTile8bpp(snes, 0x1000, 0, pixels, now);
  std::fill_n(pixels, 64, 2);
  WriteTile4bpp(snes, 0x2000, 0, pixels, now);
  WriteCgramWord(snes, 2, 0x1234, now);
  BusWrite(snes, sppu::regs::kBgmode, 3, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x21, now++);
  BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselDirectColorMask, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  BusWrite(snes, sppu::regs::kTs, sppu::regs::kTmBg2Mask, now++);
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 1600).data == 0x34);
}

TEST_CASE("CGRAM replay redirects to the indexed main layer before color math", "[unit][ppu][cgram]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 0;
  BusWrite(snes, sppu::regs::kVmain, 0x80, now++);
  uint8_t pixels[64];
  std::fill_n(pixels, 64, 1);
  pixels[2] = 2;  // x=50 switches to index 2, x=49 uses index 1.
  WriteTile2bpp(snes, 0x1000, 0, pixels, now);
  WriteCgramWord(snes, 1, 0x1234, now);
  BusWrite(snes, sppu::regs::kBg12Nba, 1, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);
  BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);
  BusWrite(snes, sppu::regs::kCgAdd, 7, now++);
  REQUIRE(BusRead(snes, sppu::regs::kRdCgram, 1600).data == 0x34);
  BusWrite(snes, sppu::regs::kCgAdd, 7, 1620);
  BusWrite(snes, sppu::regs::kCgData, 0xAA, 1640);
  SECTION("dot-start commit affects the next matching pixel") {
    BusWrite(snes, sppu::regs::kCgData, 0x55, 1652);  // x=50
    ppu.CatchUpTo(kFrameEndNtsc);
    REQUIRE(ppu.BuildFrontView().pixels[49] == 0x1234);
    REQUIRE(ppu.BuildFrontView().pixels[50] == 0);
    REQUIRE(ppu.BuildFrontView().pixels[51] == 0x55AA);
  }
  SECTION("mid-dot commit drained after x=50 retains the address from x=49") {
    BusWrite(snes, sppu::regs::kCgData, 0x55, 1653);
    ppu.CatchUpTo(1700);
  }
  SECTION("an intervening read drains the same mid-dot commit") {
    BusWrite(snes, sppu::regs::kCgData, 0x55, 1653);
    (void)BusRead(snes, sppu::regs::kStat77, 1654);
  }
  REQUIRE(ppu.GetCgram()[1] == 0x55AA);
  REQUIRE(ppu.GetCgram()[2] == 0);
  REQUIRE(ppu.GetCgram()[7] == 0);
}

TEST_CASE("Mode 0 BG1 2bpp tile uses CGRAM region 0", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);  // backdrop
  WriteCgramWord(snes, 1U, 0x001FU, now);  // BG1 color 1 = red

  // BG1 char base 0x1000 words. Solid 2bpp color 1 tile.
  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile2bpp(snes, 0x1000U, 0, solid_1, now);
  WriteVramWord(snes, 0x0000U, 0x0000U, now);  // tilemap (0,0)=char 0
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x001FU);
}

TEST_CASE("Mode 0 BG2 reads palette from CGRAM region +32", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  // BG2 base = 32. Color 1 in palette group 0 lives at CGRAM[33].
  WriteCgramWord(snes, 33U, 0x03E0U, now);  // green

  // BG2 char base 0x2000 words.
  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile2bpp(snes, 0x2000U, 0, solid_1, now);
  // BG2 tilemap at word 0x0400.
  WriteVramWord(snes, 0x0400U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg2Sc, 0x04U, now++);                            // tilemap base 0x0400
  BusWrite(snes, sppu::regs::kBg12Nba, static_cast<uint8_t>(2U << 4), now++);  // BG2 nibble = 2
  BusWrite(snes, sppu::regs::kBg2Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg2Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg2Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg2Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg2Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x03E0U);
}

TEST_CASE("Mode 0 BG3 reads palette from CGRAM region +64", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 65U, 0x7C00U, now);  // BG3 color 1 = blue at CGRAM[64+1]

  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile2bpp(snes, 0x3000U, 0, solid_1, now);
  WriteVramWord(snes, 0x0800U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Sc, 0x08U, now++);                       // tilemap base 0x0800
  BusWrite(snes, sppu::regs::kBg34Nba, static_cast<uint8_t>(3U), now++);  // BG3 nibble = 3
  BusWrite(snes, sppu::regs::kBg3Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg3Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg3Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x7C00U);
}

TEST_CASE("Mode 0 BG4 reads palette from CGRAM region +96", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 97U, 0x7FFFU, now);  // BG4 color 1 = white at CGRAM[96+1]

  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile2bpp(snes, 0x4000U, 0, solid_1, now);
  WriteVramWord(snes, 0x0C00U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg4Sc, 0x0CU, now++);                            // tilemap base 0x0C00
  BusWrite(snes, sppu::regs::kBg34Nba, static_cast<uint8_t>(4U << 4), now++);  // BG4 nibble = 4
  BusWrite(snes, sppu::regs::kBg4Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg4Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg4Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg4Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg4Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x7FFFU);
}

TEST_CASE("Mode 0 priority: BG2 prio-1 wins over BG1 prio-0", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);   // BG1 color 1 = red
  WriteCgramWord(snes, 33U, 0x03E0U, now);  // BG2 color 1 = green (CGRAM[33] = +32 + 1)

  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile2bpp(snes, 0x1000U, 0, solid_1, now);  // BG1 tile
  WriteTile2bpp(snes, 0x2000U, 0, solid_1, now);  // BG2 tile

  // BG1 tilemap at 0x0000, char 0, priority 0.
  WriteVramWord(snes, 0x0000U, 0x0000U, now);
  // BG2 tilemap at 0x0400, char 0, priority 1.
  WriteVramWord(snes, 0x0400U, 0x2000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg2Sc, 0x04U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, static_cast<uint8_t>(0x01U | (0x02U << 4)), now++);
  for (uint16_t reg : {sppu::regs::kBg1Hofs, sppu::regs::kBg1Hofs, sppu::regs::kBg1Vofs, sppu::regs::kBg1Vofs,
                       sppu::regs::kBg2Hofs, sppu::regs::kBg2Hofs, sppu::regs::kBg2Vofs, sppu::regs::kBg2Vofs}) {
    BusWrite(snes, reg, 0x00U, now++);
  }
  BusWrite(snes, sppu::regs::kTm, static_cast<uint8_t>(sppu::regs::kTmBg1Mask | sppu::regs::kTmBg2Mask), now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // BG2 prio-1 sits above BG1 prio-0 in Mode 0's eight-slot order → green.
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x03E0U);
}

TEST_CASE("Mode 0 priority: BG1 prio-0 wins over BG2 prio-0", "[unit][ppu]") {
  // Within the same priority class, BG1 sits above BG2 (slot order:
  // BG1.h, BG2.h, BG3.h, BG4.h, BG1.l, BG2.l, BG3.l, BG4.l).
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);   // BG1 red
  WriteCgramWord(snes, 33U, 0x03E0U, now);  // BG2 green

  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile2bpp(snes, 0x1000U, 0, solid_1, now);
  WriteTile2bpp(snes, 0x2000U, 0, solid_1, now);
  WriteVramWord(snes, 0x0000U, 0x0000U, now);  // BG1 prio 0
  WriteVramWord(snes, 0x0400U, 0x0000U, now);  // BG2 prio 0
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg2Sc, 0x04U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, static_cast<uint8_t>(0x01U | (0x02U << 4)), now++);
  for (uint16_t reg : {sppu::regs::kBg1Hofs, sppu::regs::kBg1Hofs, sppu::regs::kBg1Vofs, sppu::regs::kBg1Vofs,
                       sppu::regs::kBg2Hofs, sppu::regs::kBg2Hofs, sppu::regs::kBg2Vofs, sppu::regs::kBg2Vofs}) {
    BusWrite(snes, reg, 0x00U, now++);
  }
  BusWrite(snes, sppu::regs::kTm, static_cast<uint8_t>(sppu::regs::kTmBg1Mask | sppu::regs::kTmBg2Mask), now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x001FU);  // BG1 red wins
}

TEST_CASE("Hires CGRAM replay retains the main sample of the completed dot", "[unit][ppu][hires][cgram]") {
  for (uint8_t mode : {uint8_t{5}, uint8_t{6}}) {
    CAPTURE(mode);
    SNES snes;
    TimeMasterT now = 1;
    BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
    uint8_t pixels[64];
    for (unsigned i = 0; i < 64; ++i) pixels[i] = (i & 1U) ? 2U : 1U;
    WriteTile4bpp(snes, 0x1000U, 0, pixels, now);
    WriteCgramWord(snes, 1, 0x1234, now);
    WriteCgramWord(snes, 2, 0x3584, now);
    BusWrite(snes, sppu::regs::kBgmode, mode, now++);
    BusWrite(snes, sppu::regs::kBg12Nba, 1, now++);
    BusWrite(snes, sppu::regs::kTm, 1, now++);
    BusWrite(snes, sppu::regs::kTs, 1, now++);
    BusWrite(snes, sppu::regs::kCgAdd, 7, now++);
    BusWrite(snes, sppu::regs::kInidisp, 0x0F, now++);

    // After one visible dot, TS used index 1 and TM used index 2.
    constexpr TimeMasterT after_dot = sppu::regs::kNormalLineCycles + 4U * (sppu::regs::kVisibleHStart + 1U);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, after_dot).data == 0x84);
    REQUIRE(BusRead(snes, sppu::regs::kRdCgram, after_dot + 1).data == 0xB5);
    REQUIRE(snes.GetPpu().GetCgadd() == 8);
    // A forced drain during the second dot must preserve both samples.
    BusWrite(snes, sppu::regs::kTs, 0, after_dot + 2);
    BusWrite(snes, sppu::regs::kTm, 0, after_dot + 2);
    (void)BusRead(snes, sppu::regs::kStat77, after_dot + 3);
    snes.GetPpu().CatchUpTo(kFrameEndNtsc);
    const auto view = snes.GetPpu().BuildFrontView();
    REQUIRE(view.pixels[0] == 0x1234);
    REQUIRE(view.pixels[1] == 0x3584);
    REQUIRE(view.pixels[2] == 0x1234);
    REQUIRE(view.pixels[3] == 0x3584);
    REQUIRE(view.pixels[4] == 0);
    REQUIRE(view.pixels[5] == 0);
  }
}

TEST_CASE("Mode 5 with only TM enabled alternates backdrop and BG1", "[unit][ppu][hires]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x03E0U, now);  // backdrop = green
  WriteCgramWord(snes, 1U, 0x001FU, now);  // (would-be BG color)

  uint8_t solid_red[64];
  for (uint16_t i = 0; i < 64; ++i) solid_red[i] = 1U;
  WriteTile4bpp(snes, 0x1000U, 0, solid_red, now);
  WriteVramWord(snes, 0x0000U, 0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  // BGMODE = 5, 16x8 tiles.
  BusWrite(snes, sppu::regs::kBgmode, 0x05U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  REQUIRE(view.width == 512U);
  REQUIRE(view.pixels[0] == 0x03E0U);
  REQUIRE(view.pixels[1] == 0x001FU);
  REQUIRE(view.pixels[2] == 0x03E0U);
  REQUIRE(view.pixels[7] == 0x001FU);
  REQUIRE(view.pixels[9] == 0x03E0U);
}

// ---------------------------------------------------------------------------
// OBJ (sprite) tests.
// ---------------------------------------------------------------------------
// All OBJ tests follow the same shape: enable Mode 1 with no BGs (so OBJ
// rendering is the only contribution above backdrop), set up OBSEL, write
// sprite tile graphics into VRAM, populate OAM, enable OBJ in TM, and assert
// pixels in the framebuffer match expected sprite output.
//
// v1 walks every OAM entry per pixel; the 32-OBJ / 34-tile per-line cap is
// deferred. Tests can rely on default-zero OBJs being effectively transparent
// when their tile index is set to a tile whose VRAM data is zero.

TEST_CASE("OBJ basic 8x8 sprite renders at sprite position", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);     // backdrop = black
  WriteCgramWord(snes, 0x81U, 0x001FU, now);  // OBJ palette 0 color 1 = red

  // OBJ tile graphics at region 0 (OBSEL name base = 0). Use tile index 1 so
  // OBJs 1..127 (defaulting to tile 0 with zero VRAM) stay transparent.
  uint8_t solid_red[64];
  for (uint16_t i = 0; i < 64; ++i) solid_red[i] = 1U;
  WriteTile4bpp(snes, 0x0000U, 1U, solid_red, now);

  // OBSEL: size pair 0 (small=8x8, large=16x16), name base 0, no gap.
  BusWrite(snes, sppu::regs::kObsel, 0x00U, now++);
  // OBJ 0: x=10, y=20, tile=1, attr palette=0, no flip, priority=0.
  WriteOamLowEntry(snes, 0U, 10U, 20U, 1U, 0x00U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmObjMask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // Sprite covers screen rows 20..27, cols 10..17.
  REQUIRE(view.pixels[20U * view.stride + 10U] == 0x001FU);
  REQUIRE(view.pixels[27U * view.stride + 17U] == 0x001FU);
  // Just outside the sprite → backdrop.
  REQUIRE(view.pixels[19U * view.stride + 10U] == 0x0000U);
  REQUIRE(view.pixels[20U * view.stride + 9U] == 0x0000U);
  REQUIRE(view.pixels[28U * view.stride + 10U] == 0x0000U);
  REQUIRE(view.pixels[20U * view.stride + 18U] == 0x0000U);
}

TEST_CASE("OBJ hflip + vflip mirror the 8x8 sprite", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 0x81U, 0x001FU, now);  // red
  WriteCgramWord(snes, 0x82U, 0x03E0U, now);  // green
  WriteCgramWord(snes, 0x83U, 0x7C00U, now);  // blue

  // Sprite tile 1: top-left=red(1), top-right=green(2), bottom-left=blue(3).
  uint8_t tile[64] = {};
  tile[0 * 8 + 0] = 1;
  tile[0 * 8 + 7] = 2;
  tile[7 * 8 + 0] = 3;
  WriteTile4bpp(snes, 0x0000U, 1U, tile, now);

  BusWrite(snes, sppu::regs::kObsel, 0x00U, now++);
  // attr bit 6 = X-flip, bit 7 = Y-flip → 0xC0.
  WriteOamLowEntry(snes, 0U, 30U, 40U, 1U, 0xC0U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmObjMask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // After hflip+vflip, source (0,0) maps to rendered (7,7) within the sprite.
  REQUIRE(view.pixels[(40U + 7U) * view.stride + (30U + 7U)] == 0x001FU);  // red
  REQUIRE(view.pixels[(40U + 7U) * view.stride + (30U + 0U)] == 0x03E0U);  // green
  REQUIRE(view.pixels[(40U + 0U) * view.stride + (30U + 7U)] == 0x7C00U);  // blue
}

TEST_CASE("OBJ 16x16 large sprite picks the right 8x8 sub-tile", "[unit][ppu]") {
  // Size pair 0: small=8x8, large=16x16. Set OBJ 0 large=1.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 0x81U, 0x001FU, now);  // TL = red
  WriteCgramWord(snes, 0x82U, 0x03E0U, now);  // TR = green
  WriteCgramWord(snes, 0x83U, 0x7C00U, now);  // BL = blue
  WriteCgramWord(snes, 0x84U, 0x7FFFU, now);  // BR = white

  // Sub-tile char indices for OBJ tile N=2: TL=2, TR=3, BL=2+0x10=0x12, BR=0x13.
  // (OBJ tile arithmetic carries within row low nibble only; with tile 2
  // there's plenty of room before any wrap.)
  auto fill_solid = [&](uint16_t char_idx, uint8_t color) {
    uint8_t buf[64];
    for (uint16_t i = 0; i < 64; ++i) buf[i] = color;
    WriteTile4bpp(snes, 0x0000U, char_idx, buf, now);
  };
  fill_solid(0x02U, 1U);  // TL = red
  fill_solid(0x03U, 2U);  // TR = green
  fill_solid(0x12U, 3U);  // BL = blue
  fill_solid(0x13U, 4U);  // BR = white

  BusWrite(snes, sppu::regs::kObsel, 0x00U, now++);
  WriteOamLowEntry(snes, 0U, 50U, 60U, 0x02U, 0x00U, now);
  // Set OBJ 0 large bit (size = 1 in high table).
  WriteOamHighGroupByte(snes, 0U, 0x02U, now);  // bit 1 = OBJ 0 size
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmObjMask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // Expect a 16x16 sprite at (50, 60). Quadrants:
  REQUIRE(view.pixels[60U * view.stride + 50U] == 0x001FU);                  // TL red
  REQUIRE(view.pixels[60U * view.stride + 58U] == 0x03E0U);                  // TR green
  REQUIRE(view.pixels[68U * view.stride + 50U] == 0x7C00U);                  // BL blue
  REQUIRE(view.pixels[68U * view.stride + 58U] == 0x7FFFU);                  // BR white
  REQUIRE(view.pixels[(60U + 15U) * view.stride + (50U + 15U)] == 0x7FFFU);  // bottom-right corner
}

TEST_CASE("OBJ priority 3 renders above BG1 priority-1 tile in Mode 1", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);     // BG1 color 1 = red
  WriteCgramWord(snes, 0x81U, 0x03E0U, now);  // OBJ palette 0 color 1 = green

  uint8_t solid_red[64];
  for (uint16_t i = 0; i < 64; ++i) solid_red[i] = 1U;
  uint8_t solid_green[64];
  for (uint16_t i = 0; i < 64; ++i) solid_green[i] = 1U;
  WriteTile4bpp(snes, 0x1000U, 0U, solid_red, now);    // BG1 char 0 = red
  WriteTile4bpp(snes, 0x4000U, 1U, solid_green, now);  // OBJ tile 1 = green (will use OBJ palette)

  // BG1 tilemap (0,0): char 0, palette 0, priority=1 (bit 13).
  WriteVramWord(snes, 0x0000U, 0x2000U, now);

  // OBSEL: name base 4 → OBJ region 0 starts at word 4*0x2000 = 0x8000... wait,
  // (OBSEL & 7) << 13 with OBSEL=4 → 4<<13 = 0x8000, masked to 15 bits = 0.
  // Try OBSEL=2: 2<<13 = 0x4000. ✓
  BusWrite(snes, sppu::regs::kObsel, 0x02U, now++);
  // OBJ 0: x=20, y=30, tile=1, attr priority=3 (bits 5:4 = 0b11), palette 0.
  WriteOamLowEntry(snes, 0U, 20U, 30U, 1U, 0x30U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, static_cast<uint8_t>(sppu::regs::kTmBg1Mask | sppu::regs::kTmObjMask), now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // At (20, 30): both BG1.h (red) and OBJ.3 (green) cover this pixel.
  // Mode 1 priority order starts with OBJ.3 → green wins.
  REQUIRE(view.pixels[30U * view.stride + 20U] == 0x03E0U);
  // Outside sprite, BG1 is everywhere → red.
  REQUIRE(view.pixels[100U * view.stride + 100U] == 0x001FU);
}

TEST_CASE("OBJ priority 0 renders below BG1 priority-1 tile in Mode 1", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, 0x001FU, now);     // BG1 red
  WriteCgramWord(snes, 0x81U, 0x03E0U, now);  // OBJ green

  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile4bpp(snes, 0x1000U, 0U, solid_1, now);
  WriteTile4bpp(snes, 0x4000U, 1U, solid_1, now);

  // BG1 tilemap (0,0): char 0, priority 1.
  WriteVramWord(snes, 0x0000U, 0x2000U, now);

  BusWrite(snes, sppu::regs::kObsel, 0x02U, now++);
  // OBJ 0: priority 0 (attr bits 5:4 = 0).
  WriteOamLowEntry(snes, 0U, 20U, 30U, 1U, 0x00U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Hofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBg1Vofs, 0x00U, now++);
  BusWrite(snes, sppu::regs::kTm, static_cast<uint8_t>(sppu::regs::kTmBg1Mask | sppu::regs::kTmObjMask), now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // BG1 prio-1 sits above OBJ.0 → red wins where they overlap.
  REQUIRE(view.pixels[30U * view.stride + 20U] == 0x001FU);
}

TEST_CASE("OBJ overlap: lowest OAM index wins among covering sprites", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 0x81U, 0x001FU, now);  // OBJ 0 → red
  WriteCgramWord(snes, 0x91U, 0x03E0U, now);  // OBJ 1 → green (palette group 1, color 1 → 0x80 + 16 + 1 = 0x91)

  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile4bpp(snes, 0x0000U, 1U, solid_1, now);

  BusWrite(snes, sppu::regs::kObsel, 0x00U, now++);
  // OBJ 0 (lower index, should win): position (40,40), palette 0.
  WriteOamLowEntry(snes, 0U, 40U, 40U, 1U, 0x00U, now);
  // OBJ 1 (higher index, same position): palette 1 (attr bits 3:1 = 0b001 → 0x02).
  WriteOamLowEntry(snes, 1U, 40U, 40U, 1U, 0x02U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmObjMask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // OBJ 0 (red) wins by virtue of lower OAM index.
  REQUIRE(view.pixels[40U * view.stride + 40U] == 0x001FU);
}

TEST_CASE("OBJ TM bit 4 disables sprites globally", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x7FFFU, now);     // backdrop = white
  WriteCgramWord(snes, 0x81U, 0x001FU, now);  // would-be OBJ red

  uint8_t solid_1[64];
  for (uint16_t i = 0; i < 64; ++i) solid_1[i] = 1U;
  WriteTile4bpp(snes, 0x0000U, 1U, solid_1, now);

  BusWrite(snes, sppu::regs::kObsel, 0x00U, now++);
  WriteOamLowEntry(snes, 0U, 60U, 60U, 1U, 0x00U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  // TM = 0 → no main-screen layers, including OBJ.
  BusWrite(snes, sppu::regs::kTm, 0x00U, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // Sprite suppressed → backdrop everywhere.
  REQUIRE(view.pixels[60U * view.stride + 60U] == 0x7FFFU);
}

TEST_CASE("OBJ color index 0 is transparent and falls through to backdrop", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x7C1FU, now);     // backdrop magenta
  WriteCgramWord(snes, 0x81U, 0x001FU, now);  // OBJ color 1 (unused)

  // OBJ tile 1 entirely color 0 (transparent for sprites too).
  uint8_t empty[64] = {};
  WriteTile4bpp(snes, 0x0000U, 1U, empty, now);

  BusWrite(snes, sppu::regs::kObsel, 0x00U, now++);
  WriteOamLowEntry(snes, 0U, 70U, 70U, 1U, 0x00U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmObjMask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[70U * view.stride + 70U] == 0x7C1FU);
}

// ---------------------------------------------------------------------------
// Color-math tests.
// ---------------------------------------------------------------------------
// Anchor: SMW title screen produces a black sky without color math because the
// PPU never adds the COLDATA fixed colour to the backdrop. These tests cover
// each leg of the math path (register decoding, layer participation gating,
// add/subtract/halve, saturation, sub-screen fallback to COLDATA).

TEST_CASE("COLDATA writes accumulate R/G/B latches independently", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  // Each write specifies which channel(s) to update via bits 5/6/7. Channels
  // not selected by a write keep their prior value, so three single-channel
  // writes assemble a 15-bit BGR triple.
  BusWrite(snes, sppu::regs::kColdata, 0x25U, now++);  // R = 5
  BusWrite(snes, sppu::regs::kColdata, 0x4AU, now++);  // G = 10
  BusWrite(snes, sppu::regs::kColdata, 0x8FU, now++);  // B = 15
  // Drain the lazy-replay log via a read.
  (void)BusRead(snes, sppu::regs::kStat77, now++);

  REQUIRE(ppu.GetColdataR() == 5);
  REQUIRE(ppu.GetColdataG() == 10);
  REQUIRE(ppu.GetColdataB() == 15);

  // A multi-channel write overwrites all selected channels with the same
  // intensity; unselected channels persist.
  BusWrite(snes, sppu::regs::kColdata, 0xE0U | 7U, now++);  // R+G+B = 7
  (void)BusRead(snes, sppu::regs::kStat77, now++);
  REQUIRE(ppu.GetColdataR() == 7);
  REQUIRE(ppu.GetColdataG() == 7);
  REQUIRE(ppu.GetColdataB() == 7);
}

TEST_CASE("Backdrop + fixed COLDATA: math adds COLDATA to backdrop", "[unit][ppu]") {
  // Mode 1, all BG layers disabled and OBJ disabled, so every visible pixel
  // resolves to the backdrop (CGRAM[0]). With CGADSUB.5 set and CGWSEL.1
  // clear, the sub-screen source is fixed COLDATA — final = CGRAM[0] +
  // COLDATA per channel.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);  // brightness=15
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);   // Mode 1
  // CGRAM[0] = dark blue R=2 G=2 B=5.
  WriteCgramWord(snes, 0U, static_cast<uint16_t>(2U | (2U << 5U) | (5U << 10U)), now);
  // COLDATA fixed = R=10 G=10 B=10.
  BusWrite(snes, sppu::regs::kColdata, 0x20U | 10U, now++);
  BusWrite(snes, sppu::regs::kColdata, 0x40U | 10U, now++);
  BusWrite(snes, sppu::regs::kColdata, 0x80U | 10U, now++);
  // Enable color math for backdrop, source = fixed (CGWSEL.1 clear), add.
  BusWrite(snes, sppu::regs::kCgwsel, 0x00U, now++);
  BusWrite(snes, sppu::regs::kCgadsub, sppu::regs::kCgadsubBackdropMask, now++);
  // TM = 0 (nothing renders) — entire visible area resolves to backdrop.
  BusWrite(snes, sppu::regs::kTm, 0x00U, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // Expected: R = 2+10 = 12, G = 2+10 = 12, B = 5+10 = 15.
  const uint16_t expected = static_cast<uint16_t>(12U | (12U << 5U) | (15U << 10U));
  REQUIRE(view.pixels[100U * view.stride + 100U] == expected);
}

TEST_CASE("Color math add saturates per channel at 31", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  // Backdrop = R=25 G=0 B=0; COLDATA = R=10 G=0 B=0 → 25+10 should clip to 31.
  WriteCgramWord(snes, 0U, static_cast<uint16_t>(25U), now);
  BusWrite(snes, sppu::regs::kColdata, 0x20U | 10U, now++);
  BusWrite(snes, sppu::regs::kCgwsel, 0x00U, now++);
  BusWrite(snes, sppu::regs::kCgadsub, sppu::regs::kCgadsubBackdropMask, now++);
  BusWrite(snes, sppu::regs::kTm, 0x00U, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE((view.pixels[100U * view.stride + 100U] & 0x1FU) == 31U);
}

TEST_CASE("Color math subtract saturates per channel at 0", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  WriteCgramWord(snes, 0U, static_cast<uint16_t>(5U | (5U << 5U) | (5U << 10U)), now);
  // COLDATA = R=10 G=10 B=10. Subtract → all channels clip to 0.
  BusWrite(snes, sppu::regs::kColdata, 0x20U | 10U, now++);
  BusWrite(snes, sppu::regs::kColdata, 0x40U | 10U, now++);
  BusWrite(snes, sppu::regs::kColdata, 0x80U | 10U, now++);
  BusWrite(snes, sppu::regs::kCgwsel, 0x00U, now++);
  BusWrite(snes, sppu::regs::kCgadsub,
           static_cast<uint8_t>(sppu::regs::kCgadsubBackdropMask | sppu::regs::kCgadsubSubtractMask), now++);
  BusWrite(snes, sppu::regs::kTm, 0x00U, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[100U * view.stride + 100U] == 0U);
}

TEST_CASE("Color math half divides each channel of the final by two", "[unit][ppu]") {
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  WriteCgramWord(snes, 0U, static_cast<uint16_t>(10U | (10U << 5U) | (10U << 10U)), now);
  BusWrite(snes, sppu::regs::kColdata, 0x20U | 10U, now++);
  BusWrite(snes, sppu::regs::kColdata, 0x40U | 10U, now++);
  BusWrite(snes, sppu::regs::kColdata, 0x80U | 10U, now++);
  BusWrite(snes, sppu::regs::kCgwsel, 0x00U, now++);
  // Add + halve: result per channel = (10+10) / 2 = 10.
  BusWrite(snes, sppu::regs::kCgadsub,
           static_cast<uint8_t>(sppu::regs::kCgadsubBackdropMask | sppu::regs::kCgadsubHalfMask), now++);
  BusWrite(snes, sppu::regs::kTm, 0x00U, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  const uint16_t expected = static_cast<uint16_t>(10U | (10U << 5U) | (10U << 10U));
  REQUIRE(view.pixels[100U * view.stride + 100U] == expected);
}

TEST_CASE("Sub-screen BG2 pixel is the math source when CGWSEL.1 is set", "[unit][ppu]") {
  // Full path: backdrop math-enabled, sub-screen BG2 enabled, CGWSEL.1 set so
  // BG2 pixels (where rendered) feed the sub-screen instead of COLDATA.
  // Replicates SMW title's "BG2 cloud silhouettes visible inside the
  // backdrop region".
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  // CGRAM[0] = black backdrop. CGRAM[1] = bright green (BG2 palette 0 colour 1).
  WriteCgramWord(snes, 0U, 0x0000U, now);
  WriteCgramWord(snes, 1U, static_cast<uint16_t>(0U | (31U << 5U) | 0U), now);

  // BG2 tile 0: leftmost pixel of row 0 is palette index 1, rest transparent.
  uint8_t tile[64] = {};
  tile[0] = 1U;
  WriteTile4bpp(snes, /*char_word_base=*/0x2000U, /*char_index=*/0, tile, now);
  // BG2 tilemap entry (0,0) → char 0, palette 0, no flip.
  WriteVramWord(snes, /*word_addr=*/0x1000U, /*value=*/0x0000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  // BG2SC: tilemap base $1000 words = data byte $10 << 2 = $40; layout 32x32.
  BusWrite(snes, sppu::regs::kBg2Sc, 0x40U, now++);
  // BG12NBA high nibble = BG2 char base = 2 → $2000 words.
  BusWrite(snes, sppu::regs::kBg12Nba, 0x20U, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);

  // TM = 0 (everything resolves to backdrop on main).
  BusWrite(snes, sppu::regs::kTm, 0x00U, now++);
  // TS = BG2 only — BG2 renders on sub-screen.
  BusWrite(snes, sppu::regs::kTs, sppu::regs::kTmBg2Mask, now++);
  // CGWSEL.1 set: sub-screen BG/OBJ participate. COLDATA = 0 so backdrop +
  // BG2 pixel = BG2 pixel.
  BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselSubScreenEnableMask, now++);
  BusWrite(snes, sppu::regs::kCgadsub, sppu::regs::kCgadsubBackdropMask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // Pixel (0, 0) should show BG2's green; pixel (4, 0) is still BG2-transparent
  // → falls back to COLDATA (0) → backdrop + 0 = backdrop = black.
  const uint16_t green = static_cast<uint16_t>(0U | (31U << 5U) | 0U);
  REQUIRE(view.pixels[0U * view.stride + 0U] == green);
  REQUIRE(view.pixels[0U * view.stride + 4U] == 0U);
}

TEST_CASE("Main and sub screens independently resolve shared BG pixels across priorities and masks", "[unit][ppu]") {
  for (const uint8_t mode : {uint8_t{0}, uint8_t{1}, uint8_t{9}}) {
    CAPTURE(mode);
    SNES snes;
    Ppu& ppu = snes.GetPpu();
    ppu.Reset();
    TimeMasterT now = 1;
    BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
    WriteCgramWord(snes, 0U, 1U, now);  // Main backdrop: red 1.

    // BG1 low priority, BG2/BG3 high priority. Mode 1's BG3-high bit
    // moves BG3 from below BG1 to above BG2. Alternating transparent
    // pixels force both failed high-priority tests and backdrop fallbacks.
    constexpr uint16_t kColors[] = {4U, 4U << 5U, 4U << 10U};
    for (uint8_t bg = 0; bg < 3; ++bg) {
      const uint8_t index = static_cast<uint8_t>(bg + 1U);
      const uint8_t palette_index = mode == 0U ? static_cast<uint8_t>(bg * 32U + index) : index;
      WriteCgramWord(snes, palette_index, kColors[bg], now);
      uint8_t tile[64] = {};
      for (uint16_t p = 0; p < 64; ++p) {
        tile[p] = (p & (1U << bg)) == 0U ? index : 0U;
      }
      const uint16_t base = static_cast<uint16_t>((bg + 1U) * 0x1000U);
      if (mode == 0U || bg == 2U) {
        WriteTile2bpp(snes, base, 0U, tile, now);
      } else {
        WriteTile4bpp(snes, base, 0U, tile, now);
      }
      const uint16_t map = static_cast<uint16_t>(bg * 0x400U);
      for (uint16_t entry = 0; entry < 8; ++entry) {
        WriteVramWord(snes, static_cast<uint16_t>(map + entry), bg == 0U ? 0U : 0x2000U, now);
      }
      BusWrite(snes, static_cast<uint16_t>(sppu::regs::kBg1Sc + bg), static_cast<uint8_t>(bg * 4U), now++);
    }
    BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
    BusWrite(snes, sppu::regs::kBg12Nba, 0x21U, now++);
    BusWrite(snes, sppu::regs::kBg34Nba, 0x03U, now++);
    BusWrite(snes, sppu::regs::kBgmode, mode, now++);
    BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselSubScreenEnableMask, now++);
    BusWrite(snes, sppu::regs::kCgadsub, 0x3FU, now++);
    BusWrite(snes, sppu::regs::kColdata, 0x81U, now++);  // Sub fallback: blue 1.
    REQUIRE(now < 1452U);

    for (uint32_t x = 0; x < 64; ++x) {
      const TimeMasterT dot_start = 1452U + 4U * x;
      BusWrite(snes, sppu::regs::kTm, static_cast<uint8_t>(x / 8U), dot_start);
      BusWrite(snes, sppu::regs::kTs, static_cast<uint8_t>(x % 8U), dot_start);
      ppu.CatchUpTo(dot_start + 4U);
    }
    ppu.CatchUpTo(kFrameEndNtsc);
    const FrameBufferView view = ppu.BuildFrontView();
    for (uint32_t x = 0; x < 64; ++x) {
      CAPTURE(x);
      const auto expected_screen = [&](uint8_t mask, uint16_t fallback) {
        const bool bg1 = (mask & 1U) != 0U && (x & 1U) == 0U;
        const bool bg2 = (mask & 2U) != 0U && (x & 2U) == 0U;
        const bool bg3 = (mask & 4U) != 0U && (x & 4U) == 0U;
        if (mode == 9U && bg3) return kColors[2];
        if (bg2) return kColors[1];
        if (bg1) return kColors[0];
        if (bg3) return kColors[2];
        return fallback;
      };
      // Channels never exceed 8 here, so integer addition equals channel
      // addition without saturation or a carry into the next channel.
      const uint16_t expected = static_cast<uint16_t>(expected_screen(static_cast<uint8_t>(x / 8U), 1U) +
                                                      expected_screen(static_cast<uint8_t>(x % 8U), 0x400U));
      REQUIRE(view.pixels[x] == expected);
    }
  }
}

TEST_CASE("Decoded BG rows preserve every color lane and horizontal flip", "[unit][ppu]") {
  for (const uint8_t bpp : {uint8_t{2}, uint8_t{4}}) {
    const uint8_t color_count = static_cast<uint8_t>(1U << bpp);
    for (uint8_t offset = 0; offset < color_count; ++offset) {
      CAPTURE(bpp, offset);
      SNES snes;
      Ppu& ppu = snes.GetPpu();
      ppu.Reset();
      TimeMasterT now = 1;
      BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
      for (uint8_t color = 0; color < color_count; ++color) WriteCgramWord(snes, color, color, now);
      uint8_t tile[64];
      for (uint32_t pixel = 0; pixel < 64; ++pixel) {
        tile[pixel] = static_cast<uint8_t>((pixel + offset) % color_count);
      }
      if (bpp == 2U) {
        WriteTile2bpp(snes, 0x1000U, 0U, tile, now);
      } else {
        WriteTile4bpp(snes, 0x1000U, 0U, tile, now);
      }
      WriteVramWord(snes, 0U, 0U, now);
      WriteVramWord(snes, 1U, 0x4000U, now);  // Same tile, horizontally flipped.
      BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
      BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
      BusWrite(snes, sppu::regs::kBgmode, bpp == 2U ? 0U : 1U, now++);
      BusWrite(snes, sppu::regs::kTm, 1U, now++);
      REQUIRE(now < 1452U);
      ppu.CatchUpTo(9U * 1364U);
      for (uint32_t y = 0; y < 8; ++y) {
        for (uint32_t x = 0; x < 8; ++x) {
          CAPTURE(x, y);
          const uint32_t row = (y + 1U) * sppu::regs::kFrameBufferWidth + sppu::regs::kVisibleHStart;
          REQUIRE(ppu.GetBackBuffer()[row + x] == tile[y * 8U + x]);
          REQUIRE(ppu.GetBackBuffer()[row + 8U + x] == tile[y * 8U + 7U - x]);
        }
      }
    }
  }
}

TEST_CASE("Every BG priority competes with every OBJ priority on both screens", "[unit][ppu]") {
  // Explicit highest-wins ranks for Mode 0, Mode 1, and Mode 1 BG3-high.
  // Keep this oracle independent of the renderer's compiled priority plans.
  constexpr uint8_t kModes[] = {0U, 1U, 9U};
  constexpr uint8_t kBgRanks[3][4][2] = {
      {{8U, 11U}, {7U, 10U}, {2U, 5U}, {1U, 4U}},
      {{6U, 9U}, {5U, 8U}, {1U, 3U}, {0U, 0U}},
      {{5U, 8U}, {4U, 7U}, {1U, 10U}, {0U, 0U}},
  };
  constexpr uint8_t kObjRanks[3][4] = {{3U, 6U, 9U, 12U}, {2U, 4U, 7U, 10U}, {2U, 3U, 6U, 9U}};
  for (uint8_t mode_index = 0; mode_index < 3; ++mode_index) {
    const uint8_t mode = kModes[mode_index];
    for (uint8_t bg = 0; bg < (mode == 0U ? 4U : 3U); ++bg) {
      for (uint8_t bg_priority = 0; bg_priority < 2; ++bg_priority) {
        for (uint8_t obj_priority = 0; obj_priority < 4; ++obj_priority) {
          CAPTURE(mode, bg, bg_priority, obj_priority);
          SNES snes;
          Ppu& ppu = snes.GetPpu();
          ppu.Reset();
          TimeMasterT now = 1;
          BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
          const uint8_t bg_palette = mode == 0U ? static_cast<uint8_t>(bg * 32U + 1U) : 1U;
          WriteCgramWord(snes, bg_palette, 7U, now);
          WriteCgramWord(snes, 0xC1U, 7U << 5U, now);
          uint8_t tile[64];
          for (auto& pixel : tile) pixel = 1U;
          WriteTile4bpp(snes, 0U, 1U, tile, now);  // OBJ tile 1.
          if (mode == 0U || bg == 2U) {
            WriteTile2bpp(snes, 0x1000U, 0U, tile, now);
          } else {
            WriteTile4bpp(snes, 0x1000U, 0U, tile, now);
          }
          WriteVramWord(snes, 0x2000U, static_cast<uint16_t>(bg_priority << 13U), now);
          BusWrite(snes, static_cast<uint16_t>(sppu::regs::kBg1Sc + bg), 0x20U, now++);
          BusWrite(snes, sppu::regs::kBg12Nba, 0x11U, now++);
          BusWrite(snes, sppu::regs::kBg34Nba, 0x11U, now++);
          WriteOamLowEntry(snes, 0U, 0U, 0U, 1U,
                           static_cast<uint8_t>((static_cast<unsigned>(obj_priority) << 4U) | 0x08U), now);
          WriteOamHighGroupByte(snes, 0U, 0U, now);
          BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
          BusWrite(snes, sppu::regs::kBgmode, mode, now++);
          const uint8_t mask = static_cast<uint8_t>((1U << bg) | sppu::regs::kTmObjMask);
          BusWrite(snes, sppu::regs::kTm, mask, now++);
          BusWrite(snes, sppu::regs::kTs, mask, now++);
          BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselSubScreenEnableMask, now++);
          BusWrite(snes, sppu::regs::kCgadsub, 0x3FU, now++);
          REQUIRE(now < 1452U);
          // Test the next row, after OBJ preparation has consumed the setup.
          ppu.CatchUpTo(2820U);
          const bool bg_wins = kBgRanks[mode_index][bg][bg_priority] > kObjRanks[mode_index][obj_priority];
          // Both screens have the same winner. OBJ palette 4 enables its
          // color math, so the selected red/green channel doubles to 14.
          const uint16_t expected = bg_wins ? 14U : (14U << 5U);
          const uint32_t index = 2U * sppu::regs::kFrameBufferWidth + sppu::regs::kVisibleHStart;
          REQUIRE(ppu.GetBackBuffer()[index] == expected);
        }
      }
    }
  }
}

TEST_CASE("CGADSUB layer mask gates math per-layer", "[unit][ppu]") {
  // Confirm a foreground layer (BG1) that ISN'T in CGADSUB stays untouched
  // while backdrop pixels still get math applied. Strategy: BG1 tile 0 has
  // exactly one opaque pixel (top-left of the 8×8); the rest is transparent
  // and falls through to the backdrop. With the BG1 tilemap left zeroed,
  // every BG cell points to char 0 — so the visible result is a tight grid
  // of opaque dots over a backdrop field.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);  // backdrop = black
  WriteCgramWord(snes, 1U, 0x7C00U, now);  // BG1 palette 0 colour 1 = blue
  // Tile 0: only pixel (0,0) is palette index 1; all others are 0 (transparent).
  uint8_t tile[64] = {};
  tile[0] = 1U;
  WriteTile4bpp(snes, /*char_word_base=*/0x1000U, /*char_index=*/0, tile, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);
  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);  // low nibble = BG1 base = 1 ($1000 words)
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  // COLDATA = R=15 only; CGWSEL.1 = 0 so sub source = fixed.
  BusWrite(snes, sppu::regs::kColdata, 0x20U | 15U, now++);
  BusWrite(snes, sppu::regs::kCgwsel, 0x00U, now++);
  // CGADSUB: backdrop only (BG1 NOT included).
  BusWrite(snes, sppu::regs::kCgadsub, sppu::regs::kCgadsubBackdropMask, now++);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  // Pixel (0,0): BG1 opaque dot — math doesn't apply because BG1 isn't in
  // CGADSUB, so we see the raw palette colour.
  REQUIRE(view.pixels[0U * view.stride + 0U] == 0x7C00U);
  // Pixel (1,0): BG1 transparent at this tile-local position → backdrop.
  // Backdrop is in CGADSUB and gets `0 + 15` on R = 15.
  REQUIRE(view.pixels[0U * view.stride + 1U] == 15U);
}

// ---------------------------------------------------------------------------
// SMW end-to-end visual check ([smwbug]). Boots the ROM and verifies that the
// "far background" in the middle of the title screen is no longer the black
// backdrop — it should resolve through color math to a non-zero blue derived
// from COLDATA (and BG2 cloud silhouettes where they paint on the sub-screen).
// Tagged [smwbug] so the diagnostic dump can also be invoked in isolation.
// ---------------------------------------------------------------------------

#include "pupsnes/hw/5a22/cpu.h"
#include "pupsnes/hw/rom/rom_format.h"

namespace {
std::vector<uint8_t> ReadRomFile(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
}  // namespace

TEST_CASE("SMW title-screen color-math fills the sky region", "[smwbug]") {
  using namespace pupsnes;
  std::filesystem::path rom_path = "roms/Super Mario World (U) [!].smc";
  auto rom = ReadRomFile(rom_path);
  if (rom.empty()) {
    // Commercial ROM not present in this checkout — skip rather than fail so
    // contributors without the file can still pull and build cleanly. The
    // unit tests above cover the color-math logic itself.
    SKIP("Super Mario World ROM not present at " << rom_path);
  }
  StripSmcCopierHeader(rom);

  SNES snes;
  snes.LoadRom(rom);
  snes.Reset();

  const uint32_t kFrames = 600;
  const TimeMasterT cycles_per_frame = 262U * 1364U;
  const TimeMasterT target = static_cast<TimeMasterT>(kFrames) * cycles_per_frame;
  while (snes.GetMasterTime() < target) {
    TimeMasterT next_event = snes.GetScheduler().NextEventMasterTime();
    TimeMasterT tick_target = next_event > target ? target : next_event;
    (void)snes.GetCpu().TickToTarget(tick_target);
    TimeMasterT after = snes.GetMasterTime();
    snes.MachineSync(after);
    snes.GetScheduler().FireEventsThrough(after);
  }

  Ppu& ppu = snes.GetPpu();
  ppu.CatchUpTo(snes.GetMasterTime());

  // Dump a PPM snapshot for visual inspection of the rendered title screen.
  FrameBufferView view = ppu.BuildFrontView();
  {
    std::ofstream ppm("/tmp/smw_dump.ppm", std::ios::binary);
    ppm << "P6\n" << view.width << " " << view.height << "\n255\n";
    for (uint32_t y = 0; y < view.height; ++y) {
      for (uint32_t x = 0; x < view.width; ++x) {
        const uint16_t px = view.pixels[y * view.stride + x];
        ppm.put(static_cast<char>((px & 0x1FU) << 3));
        ppm.put(static_cast<char>(((px >> 5) & 0x1FU) << 3));
        ppm.put(static_cast<char>(((px >> 10) & 0x1FU) << 3));
      }
    }
  }

  // The pre-fix bug was: middle rows (where SMW's "far background" lives)
  // dropped to pure $0000 black because the backdrop never went through
  // color math. With math wired up, row 64 column 128 must no longer be
  // raw black — it should pick up COLDATA's accumulated sky-blue.
  const uint16_t mid_pixel = view.pixels[64U * view.stride + 128U];
  REQUIRE(mid_pixel != 0U);

  // Sanity: the same row should have at least one non-backdrop pixel from
  // BG2 sub-screen compositing if the cloud silhouettes hit there.
  uint32_t distinct = 0;
  uint16_t first = view.pixels[64U * view.stride + 0U];
  for (uint32_t x = 0; x < view.width; ++x) {
    if (view.pixels[64U * view.stride + x] != first) {
      ++distinct;
      break;
    }
  }
  REQUIRE(distinct > 0U);
}

TEST_CASE("Mid-line VRAM write to BG1 tile data propagates to subsequent pixels", "[unit][ppu]") {
  // Regression for the BG row cache: even when consecutive pixels stay within
  // the same tile (so tile_x doesn't change), a VMDATA write that lands
  // mid-line must invalidate the cached plane bytes — otherwise the cached
  // copy keeps painting the pre-write color.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);  // backdrop = black
  WriteCgramWord(snes, 1U, 0x001FU, now);  // BG1 palette idx 1 = red
  WriteCgramWord(snes, 3U, 0x7C00U, now);  // BG1 palette idx 3 = blue

  // Tile 0 starts as solid color-index 1 (red): plane 0 = 0xFF, planes 1/2/3
  // = 0 on every row. The blanking-time write sets bits in plane 1, row 0,
  // promoting that row's pixels to color-index 3 (blue).
  uint8_t tile_red[64];
  for (uint16_t i = 0; i < 64; ++i) tile_red[i] = 1U;
  WriteTile4bpp(snes, 0x1000U, 0U, tile_red, now);

  // Tilemap entry 0 at word base 0: tile index 0, palette group 0, no flip.
  WriteVramWord(snes, 0x0000U, 0x0000U, now);
  // Park VMADDR at word 0x1000 so the mid-line VMDATAH write targets byte
  // 0x2001 (plane-1, row-0) directly — no need to re-set the address mid-line.
  SetVramAddress(snes, 0x1000U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBg12Nba, 0x01U, now++);
  BusWrite(snes, sppu::regs::kBg1Sc, 0x00U, now++);
  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmBg1Mask, now++);

  constexpr uint16_t kExpectedRed = 0x001FU;
  constexpr uint16_t kExpectedBlue = 0x7C00U;
  SECTION("Main screen only") {}
  SECTION("Same background supplies both main and sub screens") {
    BusWrite(snes, sppu::regs::kTs, sppu::regs::kTmBg1Mask, now++);
    BusWrite(snes, sppu::regs::kCgwsel, sppu::regs::kCgwselSubScreenEnableMask, now++);
    BusWrite(snes, sppu::regs::kCgadsub, sppu::regs::kCgadsubBg1Mask | sppu::regs::kCgadsubHalfMask, now++);
    // Half-addition of identical main/sub colors preserves their full intensity.
  }

  // Render through screen_x=5 of line V=1. Dot H=27 ends at master cycle
  // 1*1364 + (27 - 0 + 1)*4 = 1476 (each pre-long dot costs 4 mcyc).
  ppu.CatchUpTo(1476U);

  // Set the low four bits of plane 1. The byte also matches the unblank
  // value on the bus, avoiding a stale blank bit on pixel 7.
  bool upload = false;
  SECTION("active display blocks the write") {}
  SECTION("forced blank permits the write") { upload = true; }
  if (upload) BusWrite(snes, sppu::regs::kInidisp, 0x8FU, 1476U);
  BusWrite(snes, sppu::regs::kVmDataH, 0x0FU, 1477U);
  if (upload) BusWrite(snes, sppu::regs::kInidisp, 0x0FU, 1480U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0] == kExpectedRed);
  REQUIRE(view.pixels[5] == kExpectedRed);
  if (!upload) REQUIRE(view.pixels[6] == kExpectedRed);
  // Still in the same tile. Only an accepted write changes the cached row.
  REQUIRE(view.pixels[7] == (upload ? kExpectedBlue : kExpectedRed));
}

TEST_CASE("OBJ list latched per scanline — mid-line OAM write does not unrender sprite", "[unit][ppu]") {
  // Per-scanline OAM evaluation invariant: once a line's sprite list is
  // prepared on the previous line, an OAM write that lands mid-line must NOT
  // alter the sprite drawn on that line. Selection runs during dots 0..255,
  // followed by graphics fetching near the end of the previous scanline.
  SNES snes;
  Ppu& ppu = snes.GetPpu();
  ppu.Reset();
  TimeMasterT now = 1;

  BusWrite(snes, sppu::regs::kVmain, 0x80U, now++);
  WriteCgramWord(snes, 0U, 0x0000U, now);     // backdrop = black
  WriteCgramWord(snes, 0x81U, 0x001FU, now);  // OBJ palette 0 color 1 = red

  // Solid red OBJ tile at char index 1 in region 0.
  uint8_t solid_red[64];
  for (uint16_t i = 0; i < 64; ++i) solid_red[i] = 1U;
  WriteTile4bpp(snes, 0x0000U, 1U, solid_red, now);

  BusWrite(snes, sppu::regs::kObsel, 0x00U, now++);
  // OBJ 18: 8x8 sprite at screen (10, 20). H range of sprite = 32..39 on
  // dot grid; V = 21 (screen_y=20 → V=1+20=21).
  WriteOamLowEntry(snes, 18U, 10U, 20U, 1U, 0x00U, now);
  BusWrite(snes, sppu::regs::kInidisp, 0x0FU, now++);

  BusWrite(snes, sppu::regs::kBgmode, 0x01U, now++);
  BusWrite(snes, sppu::regs::kTm, sppu::regs::kTmObjMask, now++);

  // Render through screen_x=12 of V=21. Line 21 starts at cycle 21*1364 =
  // 28644; H=22 begins visible at 28644+22*4=28732; H=34 (screen_x=12) ends
  // at 28644+(34-22+1)*4+22*4 — easier: each dot is 4 mcyc and there are 13
  // dots from H=22..34 inclusive emitted, so target = 28732 + 13*4 = 28784.
  ppu.CatchUpTo(28784U);

  // At dot 36, the active port targets OBJ 18. Move it off the line.
  BusWrite(snes, sppu::regs::kOamData, 10U, 28788U);
  BusWrite(snes, sppu::regs::kOamData, 100U, 28792U);

  ppu.CatchUpTo(kFrameEndNtsc);
  const FrameBufferView view = ppu.BuildFrontView();

  // Sprite columns 10..12 emitted before the OAM write — red on any model.
  REQUIRE(view.pixels[20U * view.stride + 10U] == 0x001FU);
  REQUIRE(view.pixels[20U * view.stride + 12U] == 0x001FU);
  // Sprite columns 15..17 emitted after the OAM write. With the per-line
  // latch they STAY red because the list was already evaluated for line 21.
  // (Without the latch the per-pixel scan would see Y=100, drop the sprite,
  // and these pixels would fall through to the black backdrop.)
  REQUIRE(view.pixels[20U * view.stride + 15U] == 0x001FU);
  REQUIRE(view.pixels[20U * view.stride + 17U] == 0x001FU);
}

namespace {

struct Mode7Fixture {
  SNES snes;
  TimeMasterT now = 1;

  Mode7Fixture() {
    snes.GetPpu().Reset();
    Write(sppu::regs::kVmain, 0x80);
    Write(sppu::regs::kBgmode, 7);
    Write(sppu::regs::kTm, 1);
    Parameter(sppu::regs::kM7A, 0x100);
    Parameter(sppu::regs::kM7B, 0);
    Parameter(sppu::regs::kM7C, 0);
    Parameter(sppu::regs::kM7D, 0x100);
    Parameter(sppu::regs::kM7X, 0);
    Parameter(sppu::regs::kM7Y, 0);
    Parameter(sppu::regs::kBg1Hofs, 0);
    Parameter(sppu::regs::kBg1Vofs, 0);
    for (uint16_t i = 0; i < 256; ++i) WriteCgramWord(snes, static_cast<uint8_t>(i), i, now);
    // Each texel in tile zero has a distinct color; tilemap defaults to zero.
    for (uint16_t i = 0; i < 64; ++i) VramByte(i, true, static_cast<uint8_t>(i + 1U));
  }

  void Write(uint16_t reg, uint8_t value) { BusWrite(snes, reg, value, now++); }
  void Parameter(uint16_t reg, uint16_t value) {
    Write(reg, static_cast<uint8_t>(value));
    Write(reg, static_cast<uint8_t>(value >> 8U));
  }
  void VramByte(uint16_t word, bool high, uint8_t value) {
    SetVramAddress(snes, word, now);
    Write(high ? sppu::regs::kVmDataH : sppu::regs::kVmDataL, value);
  }
  void Render() {
    REQUIRE(now < 1452U);
    Write(sppu::regs::kInidisp, 0x0F);
    snes.GetPpu().CatchUpTo(kFrameEndNtsc);
  }
  uint16_t Pixel(uint32_t x, uint32_t y = 0) const {
    const auto view = snes.GetPpu().BuildFrontView();
    return view.pixels[y * view.stride + x];
  }
};

}  // namespace

TEST_CASE("Mode 7 reads packed high-byte characters and fixed low-byte tilemap", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  // These ordinary BG settings, including 16x16 tiles, have no Mode 7 effect.
  f.Write(sppu::regs::kBgmode, 0xFF);
  f.Write(sppu::regs::kBg1Sc, 0xFC);
  f.Write(sppu::regs::kBg12Nba, 0xFF);
  f.VramByte(1, false, 255);  // Map column one selects the last character.
  f.VramByte(255U * 64U + 8U, true, 255);
  f.Render();
  REQUIRE(f.Pixel(0) == 9);  // V=1, not zero, on the first visible scanline.
  REQUIRE(f.Pixel(7) == 16);
  REQUIRE(f.Pixel(8) == 255);
  REQUIRE(f.Pixel(9) == 0);  // Zero texel is transparent.
  REQUIRE(f.Pixel(16) == 9);
  REQUIRE(f.Pixel(0, 6) == 57);
  REQUIRE(f.Pixel(0, 7) == 1);
}

TEST_CASE("Mode 7 MOSAIC samples the upper-left pixel of each block", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  f.Write(sppu::regs::kMosaic, 0x31U);  // 4×4 blocks, BG1 enabled.
  f.Render();

  REQUIRE(f.Pixel(0, 0) == 9U);
  REQUIRE(f.Pixel(3, 0) == 9U);
  REQUIRE(f.Pixel(4, 0) == 13U);
  REQUIRE(f.Pixel(0, 3) == 9U);
  REQUIRE(f.Pixel(0, 4) == 41U);
}

TEST_CASE("Mode 7 applies signed scale rotation shear centers scroll and flips", "[unit][ppu][mode7]") {
  struct Transform {
    uint16_t a, b, c, d, cx, cy, h, v;
    uint8_t select;
    uint16_t expected;
  };
  // Expected texels at screen (3,2), i.e. hardware X=3,Y=3.
  constexpr Transform kCases[] = {
      {256, 0, 0, 256, 0, 0, 0, 0, 0, 28},        // identity -> (3,3)
      {512, 0, 0, 128, 0, 0, 0, 0, 0, 15},        // scale -> (6,1)
      {0, 256, 0xFF00, 0, 16, 16, 0, 0, 0, 44},   // quarter turn -> (3,29)
      {256, 128, 64, 256, 0, 0, 0, 0, 0, 29},     // shear -> (4,3)
      {256, 0, 0, 256, 0, 0, 5, 7, 0, 17},        // scroll -> (8,10)
      {256, 0, 0, 256, 0, 0, 0, 0, 1, 29},        // horizontal flip -> (252,3)
      {256, 0, 0, 256, 0, 0, 0, 0, 2, 36},        // vertical flip -> (3,252)
      {256, 0, 0, 256, 0, 0, 0, 0, 3, 37},        // both flips -> (252,252)
      {0xFF00, 0, 0, 0xFF00, 0, 0, 0, 0, 0, 46},  // negative scale -> (-3,-3)
      {0, 0, 0, 0, 0xFFFF, 0xFFFE, 0, 0, 0, 56},  // signed centers -> (-1,-2)
  };
  for (const auto& t : kCases) {
    CAPTURE(t.a, t.b, t.c, t.d, t.select);
    Mode7Fixture f;
    f.Parameter(sppu::regs::kM7A, t.a);
    f.Parameter(sppu::regs::kM7B, t.b);
    f.Parameter(sppu::regs::kM7C, t.c);
    f.Parameter(sppu::regs::kM7D, t.d);
    f.Parameter(sppu::regs::kM7X, t.cx);
    f.Parameter(sppu::regs::kM7Y, t.cy);
    f.Parameter(sppu::regs::kBg1Hofs, t.h);
    f.Parameter(sppu::regs::kBg1Vofs, t.v);
    f.Write(sppu::regs::kM7Sel, t.select);
    f.Render();
    REQUIRE(f.Pixel(3, 2) == t.expected);
  }
}

TEST_CASE("Mode 7 truncates each origin product before summation", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  SECTION("Positive fractional terms do not carry between products") {
    f.Parameter(sppu::regs::kM7A, 63);
    f.Parameter(sppu::regs::kM7B, 63);
    f.Parameter(sppu::regs::kBg1Hofs, 1);
    f.Parameter(sppu::regs::kBg1Vofs, 3);
    f.Render();
    REQUIRE(f.Pixel(0) == 33);  // (0,4); summing before truncation gives (1,4).
  }
  SECTION("Negative products round down") {
    f.Parameter(sppu::regs::kM7A, 0xFFFF);
    f.Parameter(sppu::regs::kBg1Hofs, 1);
    f.Render();
    REQUIRE(f.Pixel(0) == 16);  // (-1,1).
  }
}

TEST_CASE("Mode 7 clips scroll deltas and sign extends only thirteen bits", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  f.Write(sppu::regs::kM7Sel, 0x80);  // Outside is transparent.
  SECTION("Positive delta discards bits ten through twelve") {
    f.Parameter(sppu::regs::kBg1Hofs, 0xEC01);  // low 13 bits = +3073, clipped to +1.
    f.Parameter(sppu::regs::kBg1Vofs, 0xE801);  // +2049 clips to +1.
    f.Render();
    REQUIRE(f.Pixel(0) == 18);  // (1,2).
  }
  SECTION("Negative delta retains its sign and low ten bits") {
    f.Parameter(sppu::regs::kBg1Hofs, 0xF7FF);  // -2049 clips to -1.
    f.Render();
    REQUIRE(f.Pixel(0) == 0);
    REQUIRE(f.Pixel(1) == 9);
  }
  SECTION("Delta sign is taken after center subtraction") {
    f.Parameter(sppu::regs::kM7X, 4095);
    f.Parameter(sppu::regs::kBg1Hofs, 0xF000);  // -4096 - 4095 = -8191, clipped to -1023.
    f.Render();
    REQUIRE(f.Pixel(0) == 0);  // resulting X=3072, outside the map.
  }
}

TEST_CASE("Mode 7 repeat modes wrap clip or fill with character zero", "[unit][ppu][mode7]") {
  for (uint8_t repeat = 0; repeat < 4; ++repeat) {
    for (bool negative : {false, true}) {
      CAPTURE(repeat, negative);
      Mode7Fixture f;
      f.Write(sppu::regs::kM7Sel, static_cast<uint8_t>(repeat << 6U));
      f.Parameter(sppu::regs::kBg1Hofs, negative ? 0xFFFF : 1023);
      // The wrapped sample picks tile 255, while overflow fill picks tile 0.
      f.VramByte(negative ? 127U : 0U, false, 255);
      f.VramByte(static_cast<uint16_t>(255U * 64U + 8U + (negative ? 7U : 0U)), true, 200);
      f.Render();
      const uint32_t x = negative ? 0U : 1U;
      const uint16_t expected = repeat < 2U ? 200U : (repeat == 2U ? 0U : (negative ? 16U : 9U));
      REQUIRE(f.Pixel(x) == expected);
    }
  }
}

TEST_CASE("Mode 7 reaches the bottom right map word and last character byte", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  f.Parameter(sppu::regs::kBg1Hofs, 1023);
  f.Parameter(sppu::regs::kBg1Vofs, 1022);
  f.VramByte(0x3FFF, false, 255);
  f.VramByte(0x3FFF, true, 231);
  f.Render();
  REQUIRE(f.Pixel(0) == 231);
}

TEST_CASE("All Mode 7 parameter ports share a latch independently of BG scroll", "[unit][ppu][mode7]") {
  for (uint16_t port : {sppu::regs::kM7C, sppu::regs::kM7D, sppu::regs::kM7X, sppu::regs::kM7Y, sppu::regs::kBg1Hofs,
                        sppu::regs::kBg1Vofs}) {
    CAPTURE(port);
    Mode7Fixture f;
    f.Parameter(sppu::regs::kM7B, 0x0100);  // signed multiplier = 1.
    f.Write(port, 0x34);
    f.Write(sppu::regs::kBg2Hofs, 0xAB);  // Ordinary BG latch must not change M7_old.
    f.Write(sppu::regs::kM7Sel, 0xCD);    // Single-byte control must not change it either.
    f.Write(sppu::regs::kM7A, 0x12);
    REQUIRE(BusRead(f.snes, sppu::regs::kMpyL, f.now++).data == 0x34);
    REQUIRE(BusRead(f.snes, sppu::regs::kMpyM, f.now++).data == 0x12);
    REQUIRE(BusRead(f.snes, sppu::regs::kMpyH, f.now++).data == 0);
  }
  Mode7Fixture f;
  f.Parameter(sppu::regs::kM7A, 0);  // zero horizontal scale makes center directly observable.
  f.Write(sppu::regs::kBg1Hofs, 3);
  f.Write(sppu::regs::kM7X, 0);  // center becomes 3 through the scroll port's latch.
  f.Render();
  REQUIRE(f.Pixel(0) == 12);
}

TEST_CASE("Mode 7 EXTBG and OBJ priorities resolve independently on both screens", "[unit][ppu][mode7]") {
  for (bool extbg : {false, true}) {
    for (uint8_t bg_mask : {uint8_t{1}, uint8_t{2}, uint8_t{3}}) {
      for (uint8_t priority = 0; priority < 4; ++priority) {
        for (uint8_t texel : {uint8_t{1}, uint8_t{129}, uint8_t{128}, uint8_t{0}}) {
          for (bool sub : {false, true}) {
            CAPTURE(extbg, bg_mask, priority, texel, sub);
            Mode7Fixture f;
            f.Write(sppu::regs::kInidisp, 0x8F);
            f.VramByte(8, true, texel);
            WriteCgramWord(f.snes, 1, 3, f.now);
            WriteCgramWord(f.snes, 129, 7, f.now);
            WriteCgramWord(f.snes, 128, 11, f.now);
            WriteCgramWord(f.snes, 0xC1, 19, f.now);
            f.Write(sppu::regs::kObsel, 2);  // OBJ characters at word $4000, outside Mode 7 data.
            uint8_t tile[64];
            std::memset(tile, 1, sizeof(tile));
            WriteTile4bpp(f.snes, 0x4000, 0, tile, f.now);
            WriteOamLowEntry(f.snes, 0, 0, 0, 0, static_cast<uint8_t>((static_cast<uint32_t>(priority) << 4U) | 8U),
                             f.now);
            f.Write(sppu::regs::kInidisp, 0x0F);
            f.Write(sppu::regs::kSetini, extbg ? 0x40 : 0);
            f.Write(sppu::regs::kTm, sub ? 0 : static_cast<uint8_t>(bg_mask | 0x10U));
            if (sub) {
              f.Write(sppu::regs::kTs, static_cast<uint8_t>(bg_mask | 0x10U));
              f.Write(sppu::regs::kCgwsel, 2);
              f.Write(sppu::regs::kCgadsub, 0x20);  // black main backdrop + sub-screen winner.
            }
            // Allow the line-ahead OBJ pipeline to see the complete fixture.
            f.snes.GetPpu().CatchUpTo(2U * kFrameEndNtsc);
            // Explicit highest-first ladders, separate from the renderer's ranks.
            uint16_t expected = 19;
            const bool bg1 = (bg_mask & 1U) != 0U && texel != 0U;
            const bool bg2 = extbg && (bg_mask & 2U) != 0U && (texel & 0x7FU) != 0U;
            if (priority < 2U && bg2 && (texel & 0x80U) != 0U) {
              expected = 3;
            } else if (priority == 0U && bg1) {
              expected = texel == 1U ? 3U : (texel == 129U ? 7U : 11U);
            }
            REQUIRE(f.Pixel(0) == expected);
          }
        }
      }
    }
  }
}

TEST_CASE("Mode 7 direct color applies only to BG1 and still participates in math", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  f.Write(sppu::regs::kCgwsel, 1);
  f.VramByte(8, true, 0xFF);
  f.VramByte(9, true, 0);
  SECTION("BG1 direct color") {
    f.Render();
    REQUIRE(f.Pixel(0) == 0x639C);  // BB000 GGG00 RRR00, no palette bits.
    REQUIRE(f.Pixel(1) == 0);       // zero remains transparent.
  }
  SECTION("EXTBG BG2 stays paletted") {
    f.Write(sppu::regs::kSetini, 0x40);
    f.Write(sppu::regs::kTm, 2);
    f.Render();
    REQUIRE(f.Pixel(0) == 127);
  }
  SECTION("Fixed color subtraction and half math") {
    f.Write(sppu::regs::kCgadsub, 0xC1);
    f.Write(sppu::regs::kColdata, 0xE4);  // subtract four from every channel, then halve.
    f.Render();
    REQUIRE(f.Pixel(0) == 0x298C);  // (12,12,10).
  }
}

TEST_CASE("Mode 7 main and sub layers retain distinct color math eligibility", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  f.Write(sppu::regs::kSetini, 0x40);
  f.VramByte(8, true, 129);
  WriteCgramWord(f.snes, 129, 3, f.now);
  WriteCgramWord(f.snes, 1, 5U << 5U, f.now);
  f.Write(sppu::regs::kTm, 1);
  f.Write(sppu::regs::kTs, 2);
  f.Write(sppu::regs::kCgwsel, 2);
  SECTION("BG1 math enabled") {
    f.Write(sppu::regs::kCgadsub, 1);
    f.Render();
    REQUIRE(f.Pixel(0) == (3U | (5U << 5U)));
  }
  SECTION("Only BG2 math enabled") {
    f.Write(sppu::regs::kCgadsub, 2);
    f.Render();
    REQUIRE(f.Pixel(0) == 3);
  }
}

TEST_CASE("Mode 7 replays mid-line scroll but rejects active-display VRAM writes", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  // Preload the shared latch without changing horizontal translation.
  f.Write(sppu::regs::kM7C, 4);
  f.Parameter(sppu::regs::kM7C, 0);
  f.Write(sppu::regs::kM7Y, 4);      // Only the latch matters; identity cancels the center.
  f.Write(sppu::regs::kInidisp, 0x0F);
  f.snes.GetPpu().CatchUpTo(1476U);  // pixels 0..5 complete.
  f.now = 1477;
  f.Write(sppu::regs::kBg1Hofs, 0);  // one write forms horizontal scroll 4.
  f.snes.GetPpu().CatchUpTo(1500U);  // through pixel 11.
  f.now = 1501;
  // Change tile zero's row-1 texel 0; translated x=16 first reaches it at pixel 12,
  // but the port write arrives later, before the next occurrence at pixel 20.
  f.VramByte(8, true, 200);
  f.snes.GetPpu().CatchUpTo(kFrameEndNtsc);
  REQUIRE(f.Pixel(5) == 14);
  REQUIRE(f.Pixel(6) == 15);  // write was inside this dot.
  REQUIRE(f.Pixel(7) == 12);
  REQUIRE(f.Pixel(12) == 9);
  REQUIRE(f.Pixel(20) == 9);  // Active display blocked the texel write.
}

TEST_CASE("Mode 7 EXTBG renders low priority BG2 and treats index 128 as transparent", "[unit][ppu][mode7]") {
  Mode7Fixture f;
  f.Write(sppu::regs::kSetini, 0x40);
  f.Write(sppu::regs::kTm, 2);
  f.VramByte(8, true, 1);
  f.VramByte(9, true, 128);
  f.VramByte(10, true, 129);
  f.Render();
  REQUIRE(f.Pixel(0) == 1);
  REQUIRE(f.Pixel(1) == 0);
  REQUIRE(f.Pixel(2) == 1);
}

TEST_CASE("Mode 7 ROM renders HDMA scale bands across scheduler slice sizes", "[integration][ppu][mode7]") {
  std::ifstream input(std::filesystem::path(PUPSNES_TEST_ROM_DIR) / "ppu_mode7.sfc", std::ios::binary);
  REQUIRE(input.good());
  const std::vector<uint8_t> rom{std::istreambuf_iterator<char>(input), {}};
  constexpr TimeMasterT kTarget = 8U * 262U * 1364U;
  for (TimeMasterT slice : {TimeMasterT{379}, kTarget}) {
    CAPTURE(slice);
    SNES snes;
    REQUIRE(snes.LoadRom(rom).ok);
    snes.Reset();
    while (snes.GetMasterTime() < kTarget) {
      const TimeMasterT remaining = kTarget - snes.GetMasterTime();
      const auto error = pupsnes::tools::DriveMachineToMasterTime(
          snes, snes.GetMasterTime() + (slice < remaining ? slice : remaining));
      INFO(error.value_or(""));
      REQUIRE_FALSE(error.has_value());
    }
    const auto view = snes.GetPpu().BuildFrontView();
    constexpr uint16_t kColors[] = {0x001F, 0x03E0, 0x7C00, 0x7FFF};
    for (uint32_t y = 0; y < view.height; ++y) {
      const uint32_t scale = y < 64U ? 64U : (y < 128U ? 128U : 256U);
      for (uint32_t x = 0; x < view.width; ++x) {
        CAPTURE(x, y);
        const uint32_t u = (scale * x + 128U * (y + 1U)) / 256U;
        const uint32_t v = scale * (y + 1U) / 256U;
        const uint32_t quadrant = ((u / 4U) & 1U) + 2U * ((v / 4U) & 1U);
        REQUIRE(view.pixels[y * view.stride + x] == kColors[quadrant]);
      }
    }
  }
}

TEST_CASE("Mode 7 HDMA leaves a static frame unchanged after ten seconds", "[integration][ppu][mode7][hdma]") {
  std::ifstream input(std::filesystem::path(PUPSNES_TEST_ROM_DIR) / "ppu_mode7.sfc", std::ios::binary);
  REQUIRE(input.good());
  const std::vector<uint8_t> rom{std::istreambuf_iterator<char>(input), {}};
  SNES snes;
  REQUIRE(snes.LoadRom(rom).ok);
  snes.Reset();
  REQUIRE_FALSE(pupsnes::tools::DriveMachineToMasterTime(snes, 8U * 262U * 1364U).has_value());
  const auto first = snes.GetPpu().BuildFrontView();
  std::vector<uint16_t> expected;
  for (uint32_t y = 0; y < first.height; ++y) {
    expected.insert(expected.end(), first.pixels + y * first.stride, first.pixels + y * first.stride + first.width);
  }
  REQUIRE_FALSE(pupsnes::tools::DriveMachineToMasterTime(snes, 600U * 262U * 1364U).has_value());
  const auto later = snes.GetPpu().BuildFrontView();
  REQUIRE(later.width == first.width);
  REQUIRE(later.height == first.height);
  for (uint32_t y = 0; y < later.height; ++y) {
    for (uint32_t x = 0; x < later.width; ++x) {
      CAPTURE(x, y);
      REQUIRE(later.pixels[y * later.stride + x] == expected[y * later.width + x]);
    }
  }
}

TEST_CASE("OAM rotation ROM parks all byte phases and identifies each winning OBJ", "[integration][ppu][oam]") {
  std::ifstream input(std::filesystem::path(PUPSNES_TEST_ROM_DIR) / "ppu_oam_rotation.sfc", std::ios::binary);
  REQUIRE(input.good());
  const std::vector<uint8_t> rom{std::istreambuf_iterator<char>(input), {}};
  REQUIRE(rom.size() == 32768U);
  REQUIRE(rom[0x7FD7] == 5U);
  uint16_t sum = 0;
  for (auto byte : rom) sum += byte;
  REQUIRE((rom[0x7FDE] | (rom[0x7FDF] << 8)) == sum);
  REQUIRE((rom[0x7FDC] | (rom[0x7FDD] << 8)) == (sum ^ 0xFFFF));

  SNES snes;
  REQUIRE(snes.LoadRom(rom).ok);
  snes.Reset();
  auto& ppu = snes.GetPpu();
  constexpr TimeMasterT frame = 262U * 1364U;
  bool started = false;
  unsigned fields = 0;
  for (unsigned n = 1; n <= 72 && fields < 65; ++n) {
    REQUIRE_FALSE(tools::DriveMachineToMasterTime(snes, n * frame + 100U * 1364U).has_value());
    (void)BusRead(snes, sppu::regs::kStat77, snes.GetMasterTime());
    if (!started && ppu.GetCgram()[0] != 0x1084U) continue;
    started = true;
    CAPTURE(n, fields);
    const unsigned phase = (fields / 8) % 8;
    REQUIRE(ppu.GetOamByteAddrReload() == 68);
    REQUIRE(ppu.GetOamByteAddr() == 68 + phase % 4);
    REQUIRE(ppu.GetOamPriorityRotation() == (phase >= 4));

    // The front buffer is the previous field, including across case boundaries.
    ++fields;
    if (fields == 1) continue;
    const unsigned previous = (fields - 2) / 8;
    const auto view = ppu.BuildFrontView();
    REQUIRE(view.width == 256);
    REQUIRE(view.height == 224);
    const unsigned backdrop = 0x1084 + ((previous & 4) ? 12 : 0) + ((previous & 2) ? 384 : 0) +
                              ((previous & 1) ? 12288 : 0);
    for (unsigned y = 62; y <= 71; ++y) {
      const unsigned winner = previous < 4 ? 0 : previous == 7 ? 17 + y : 17;
      for (unsigned x = 123; x <= 132; ++x) {
        CAPTURE(previous, x, y);
        unsigned expected = backdrop;
        if (y >= 63 && y <= 70 && x >= 124 && x <= 131) {
          expected = ((128 + winner) & (128U >> (x - 124))) ? 0x7FFF : 0;
        }
        REQUIRE(view.pixels[y * view.stride + x] == expected);
      }
    }
  }
  REQUIRE(fields == 65);

  // Read back VRAM and both OAM tables only after the last measurement.
  // Check even the IDs that never win under this model.
  REQUIRE(ppu.GetObjSizeSelect() == 0);
  REQUIRE(ppu.GetObjRegion0Word() == 0);
  auto now = snes.GetMasterTime();
  BusWrite(snes, sppu::regs::kInidisp, 0x80, now++);
  BusWrite(snes, sppu::regs::kVmAddL, 0, now++);
  BusWrite(snes, sppu::regs::kVmAddH, 0, now++);
  (void)BusRead(snes, sppu::regs::kRdVramH, now++);  // Prime the read pipeline.
  for (unsigned id = 0; id < 128; ++id) {
    for (unsigned word = 0; word < 16; ++word) {
      CAPTURE(id, word);
      REQUIRE(BusRead(snes, sppu::regs::kRdVramL, now++).data == (word < 8 ? 127 - id : 0));
      REQUIRE(BusRead(snes, sppu::regs::kRdVramH, now++).data == (word < 8 ? 128 + id : 0));
    }
  }

  BusWrite(snes, sppu::regs::kOamAddL, 0, now++);
  BusWrite(snes, sppu::regs::kOamAddH, 0, now++);
  for (unsigned i = 0; i < 128; ++i) {
    CAPTURE(i);
    REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == 124);
    REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == 63);
    REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == i);
    REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == 0);
  }
  for (unsigned i = 0; i < 32; ++i) REQUIRE(BusRead(snes, sppu::regs::kRdOam, now++).data == 0);
}

TEST_CASE("Mosaic ROM repeats each 4x4 source block across the framebuffer", "[integration][ppu][mosaic]") {
  std::ifstream input(std::filesystem::path(PUPSNES_TEST_ROM_DIR) / "ppu_mosaic.sfc", std::ios::binary);
  REQUIRE(input.good());
  const std::vector<uint8_t> rom{std::istreambuf_iterator<char>(input), {}};

  SNES snes;
  REQUIRE(snes.LoadRom(rom).ok);
  snes.Reset();
  REQUIRE_FALSE(pupsnes::tools::DriveMachineToMasterTime(snes, 8U * 262U * 1364U).has_value());

  const auto view = snes.GetPpu().BuildFrontView();
  constexpr uint16_t kColors[] = {0x001FU, 0x03E0U, 0x7C00U, 0x7FFFU};
  for (uint32_t y = 0; y < view.height; ++y) {
    for (uint32_t x = 0; x < view.width; ++x) {
      const uint32_t block_x = (x & 7U) >> 2U;
      const uint32_t block_y = (y & 7U) >> 2U;
      CAPTURE(x, y);
      REQUIRE(view.pixels[y * view.stride + x] == kColors[block_x + block_y * 2U]);
    }
  }
}

namespace {

// These tests observe bus-programmed pixels, not the renderer's private helpers.
// Window truth tables and channel arithmetic are specified independently.
struct WindowFixture {
  SNES snes;
  TimeMasterT now = 1;
  static constexpr uint32_t kY = 64;
  static constexpr TimeMasterT kLine = (kY + 1U) * 1364U;

  WindowFixture() {
    snes.GetPpu().Reset();
    Write(sppu::regs::kVmain, 0x80);
    Write(sppu::regs::kBg12Nba, 0x21);
    Write(sppu::regs::kBg34Nba, 0x43);
    WriteCgramWord(snes, 0, 1, now);
    for (uint16_t bg = 0; bg < 4; ++bg) {
      WriteCgramWord(snes, static_cast<uint8_t>(bg * 32U + 1U), 10U + bg, now);
      // Solid index 1, usable as either a 2bpp or 4bpp tile.
      for (uint16_t row = 0; row < 8; ++row) {
        WriteVramWord(snes, static_cast<uint16_t>((bg + 1U) * 0x1000U + row), 0x00FF, now);
      }
    }
    WriteCgramWord(snes, 0x81, 15, now);
    for (uint16_t row = 0; row < 8; ++row) WriteVramWord(snes, 16U + row, 0x00FF, now);
    WriteOamLowEntry(snes, 0, 64, kY, 1, 0, now);
    Write(sppu::regs::kWh0, 66);
    Write(sppu::regs::kWh1, 69);
    Write(sppu::regs::kWh2, 68);
    Write(sppu::regs::kWh3, 71);
    Write(sppu::regs::kInidisp, 15);
  }
  void Write(uint16_t reg, uint8_t value) { BusWrite(snes, reg, value, now++); }
  void Select(uint8_t target, uint8_t select, uint8_t logic) {
    Write(static_cast<uint16_t>(sppu::regs::kW12Sel + target / 2U),
          static_cast<uint8_t>(select << ((target & 1U) * 4U)));
    Write(target < 4U ? sppu::regs::kWBgLog : sppu::regs::kWObjLog,
          static_cast<uint8_t>(logic << ((target & 3U) * 2U)));
  }
  void Render() { snes.GetPpu().CatchUpTo(kLine + 1112U); }
  uint16_t Pixel(uint32_t x) const {
    return snes.GetPpu().GetBackBuffer()[(kY + 1U) * sppu::regs::kFrameBufferWidth + sppu::regs::kVisibleHStart + x];
  }
};

bool ExpectedWindow(uint8_t select, uint8_t logic, uint32_t x, uint8_t left1 = 66, uint8_t right1 = 69,
                    uint8_t left2 = 68, uint8_t right2 = 71) {
  const bool first = (x >= left1 && x <= right1) != ((select & 1U) != 0U);
  const bool second = (x >= left2 && x <= right2) != ((select & 4U) != 0U);
  const unsigned enabled = ((select & 2U) != 0U ? 1U : 0U) + ((select & 8U) != 0U ? 2U : 0U);
  if (enabled == 0U) return false;
  if (enabled == 1U) return first;
  if (enabled == 2U) return second;
  // Truth-table bits indexed by (first * 2 + second): OR, AND, XOR, XNOR.
  constexpr uint32_t kTables[] = {0b1110, 0b1000, 0b0110, 0b1001};
  return ((kTables[logic] >> (static_cast<unsigned>(first) * 2U + static_cast<unsigned>(second))) & 1U) != 0U;
}

}  // namespace

TEST_CASE("Window selection and all logic operators apply independently to all six targets", "[unit][ppu][windows]") {
  for (uint8_t target = 0; target < 6; ++target) {
    for (uint8_t select = 0; select < 16; ++select) {
      for (uint8_t logic = 0; logic < 4; ++logic) {
        CAPTURE(target, select, logic);
        WindowFixture f;
        f.Select(target, select, logic);
        if (target < 5U) {
          f.Write(sppu::regs::kTm, static_cast<uint8_t>(1U << target));
          f.Write(sppu::regs::kTmw, static_cast<uint8_t>(1U << target));
        } else {
          f.Write(sppu::regs::kColdata, 0x27);  // red 7
          f.Write(sppu::regs::kCgadsub, 0x20);  // backdrop math
          f.Write(sppu::regs::kCgwsel, 0x10);   // math inside color window
        }
        f.Render();
        for (uint32_t x = 64; x < 72; ++x) {
          CAPTURE(x);
          const bool masked = ExpectedWindow(select, logic, x);
          const uint16_t layer = target == 4U ? 15U : 10U + target;
          const uint16_t expected = target == 5U ? (masked ? 8U : 1U) : (masked ? 1U : layer);
          REQUIRE(f.Pixel(x) == expected);
        }
      }
    }
  }
}

TEST_CASE("Window bounds include endpoints and inverted empty intervals", "[unit][ppu][windows]") {
  for (const auto bounds : {std::array<uint8_t, 2>{0, 255}, {0, 0}, {255, 255}, {90, 40}}) {
    for (uint8_t select : std::array<uint8_t, 4>{2, 3, 8, 12}) {
      CAPTURE(bounds[0], bounds[1], select);
      WindowFixture f;
      f.Select(0, select, 3);  // logic must not matter with only one window enabled
      f.Write(sppu::regs::kTm, 1);
      f.Write(sppu::regs::kTmw, 1);
      f.Write(sppu::regs::kWh0, bounds[0]);
      f.Write(sppu::regs::kWh1, bounds[1]);
      f.Write(sppu::regs::kWh2, bounds[0]);
      f.Write(sppu::regs::kWh3, bounds[1]);
      f.Render();
      for (uint32_t x = 0; x < 256; ++x) {
        CAPTURE(x);
        REQUIRE(f.Pixel(x) == (ExpectedWindow(select, 3, x, bounds[0], bounds[1], bounds[0], bounds[1]) ? 1U : 10U));
      }
    }
  }
}

TEST_CASE("Main and sub screen window enables are independent for BG and OBJ", "[unit][ppu][windows]") {
  for (uint8_t target = 0; target < 5; ++target) {
    for (uint8_t gates = 0; gates < 4; ++gates) {
      CAPTURE(target, gates);
      WindowFixture f;
      const uint8_t mask = static_cast<uint8_t>(1U << target);
      f.Select(target, 2, 0);
      f.Write(sppu::regs::kTm, mask);
      f.Write(sppu::regs::kTs, mask);
      f.Write(sppu::regs::kTmw, (gates & 1U) != 0U ? mask : 0U);
      f.Write(sppu::regs::kTsw, (gates & 2U) != 0U ? mask : 0U);
      f.Write(sppu::regs::kCgwsel, 2);
      f.Write(sppu::regs::kCgadsub, 0x3F);
      f.Write(sppu::regs::kColdata, 0x23);
      f.Render();
      const uint16_t layer = target == 4U ? 15U : 10U + target;
      const bool main_masked = (gates & 1U) != 0U;
      // OBJ palette 0 is ineligible for math even when CGADSUB.4 is set.
      const uint16_t expected =
          target == 4U && !main_masked ? layer : (main_masked ? 1U : layer) + ((gates & 2U) != 0U ? 3U : layer);
      REQUIRE(f.Pixel(67) == expected);
      REQUIRE(f.Pixel(65) == (target == 4U ? layer : 2U * layer));
    }
  }
}

TEST_CASE("Layer windows reveal the next priority layer and preserve its math eligibility", "[unit][ppu][windows]") {
  WindowFixture f;
  f.Write(sppu::regs::kBgmode, 1);
  // BG2 index 2 makes its color distinguishable from BG1 in Mode 1.
  f.Write(sppu::regs::kInidisp, 0x8F);
  for (uint16_t row = 0; row < 8; ++row) WriteVramWord(f.snes, 0x2000U + row, 0xFF00, f.now);
  f.Write(sppu::regs::kInidisp, 0x0F);
  WriteCgramWord(f.snes, 2, 20, f.now);
  f.Write(sppu::regs::kTm, 3);
  f.Write(sppu::regs::kTmw, 1);
  f.Select(0, 2, 0);
  f.Write(sppu::regs::kColdata, 0x23);
  f.Write(sppu::regs::kCgadsub, 2);  // only BG2 math
  f.Render();
  REQUIRE(f.Pixel(65) == 10);
  REQUIRE(f.Pixel(67) == 23);
}

TEST_CASE("Color window clipping and math regions compose with half eligibility", "[unit][ppu][windows][color-math]") {
  for (uint8_t clip = 0; clip < 4; ++clip) {
    for (uint8_t math = 0; math < 4; ++math) {
      for (bool enable : {false, true}) {
        CAPTURE(clip, math, enable);
        WindowFixture f;
        WriteCgramWord(f.snes, 0, 12, f.now);
        f.Select(5, 2, 0);
        // TMW/TSW don't gate the color window, including their unused high bits.
        f.Write(sppu::regs::kTmw, 0xE0);
        f.Write(sppu::regs::kTsw, 0xE0);
        f.Write(sppu::regs::kCgwsel,
                static_cast<uint8_t>((static_cast<uint32_t>(clip) << 6U) | (static_cast<uint32_t>(math) << 4U)));
        f.Write(sppu::regs::kCgadsub, enable ? 0x60 : 0x40);
        f.Write(sppu::regs::kColdata, 0x28);
        f.Render();
        for (uint32_t x : {65U, 67U}) {
          const bool inside = x == 67U;
          const bool visible[] = {true, inside, !inside, false};
          unsigned expected = visible[clip] ? 12U : 0U;
          if (enable && visible[math]) {
            expected += 8U;
            if (visible[clip]) expected /= 2U;
          }
          REQUIRE(f.Pixel(x) == expected);
        }
      }
    }
  }
}

TEST_CASE("Half math distinguishes fixed color from a transparent or windowed sub screen",
          "[unit][ppu][windows][color-math]") {
  for (uint8_t source = 0; source < 3; ++source) {
    CAPTURE(source);
    WindowFixture f;
    WriteCgramWord(f.snes, 0, 20, f.now);
    f.Write(sppu::regs::kColdata, 0x28);
    f.Write(sppu::regs::kCgadsub, 0x60);
    f.Write(sppu::regs::kCgwsel, source == 0U ? 0U : 2U);
    f.Write(sppu::regs::kTs, source == 2U ? 1U : 0U);
    f.Write(sppu::regs::kTsw, 1);
    f.Select(0, 2, 0);
    f.Render();
    REQUIRE(f.Pixel(67) == (source == 0U ? 14U : 28U));
    REQUIRE(f.Pixel(65) == (source == 0U ? 14U : source == 1U ? 28U : 15U));
  }
}

TEST_CASE("Color math exhaustively blends five-bit channels without losing carries", "[unit][ppu][color-math]") {
  for (uint8_t mode = 0; mode < 4; ++mode) {
    for (uint8_t a = 0; a < 32; ++a) {
      SNES snes;
      snes.GetPpu().Reset();
      TimeMasterT now = 1;
      WriteCgramWord(snes, 0, static_cast<uint16_t>(a | ((31U - a) << 5U) | ((a ^ 21U) << 10U)), now);
      BusWrite(snes, sppu::regs::kCgadsub, static_cast<uint8_t>(0x20U | (static_cast<uint32_t>(mode) << 6U)), now++);
      BusWrite(snes, sppu::regs::kInidisp, 15, now++);
      for (uint8_t b = 0; b < 32; ++b) {
        CAPTURE(mode, a, b);
        // Update fixed color before the sampled dot; three distinct channels
        // detect cross-channel carry/borrow as well as scalar arithmetic errors.
        now = 1452U + static_cast<TimeMasterT>(b) * 32U;
        BusWrite(snes, sppu::regs::kColdata, static_cast<uint8_t>(0x20U | b), now++);
        BusWrite(snes, sppu::regs::kColdata, static_cast<uint8_t>(0x40U | (31U - b)), now++);
        BusWrite(snes, sppu::regs::kColdata, static_cast<uint8_t>(0x80U | (b ^ 10U)), now++);
        snes.GetPpu().CatchUpTo(now + 5U);
        const auto expected_channel = [mode](int lhs, int rhs) {
          int result = (mode & 2U) != 0U ? lhs - rhs : lhs + rhs;
          if (result < 0) result = 0;
          if ((mode & 1U) != 0U) result /= 2;
          if (result > 31) result = 31;
          return static_cast<uint32_t>(result);
        };
        const uint16_t expected =
            static_cast<uint16_t>(expected_channel(a, b) | (expected_channel(31 - a, 31 - b) << 5U) |
                                  (expected_channel(static_cast<int>(a ^ 21U), static_cast<int>(b ^ 10U)) << 10U));
        const uint32_t index = sppu::regs::kFrameBufferWidth + sppu::regs::kVisibleHStart + b * 8U + 1U;
        REQUIRE(snes.GetPpu().GetBackBuffer()[index] == expected);
      }
    }
  }
}

TEST_CASE("Mode 7 and EXTBG apply independent main and sub layer windows", "[unit][ppu][mode7][windows]") {
  for (bool extbg : {false, true}) {
    Mode7Fixture f;
    f.Write(sppu::regs::kSetini, extbg ? 0x40 : 0);
    f.Write(sppu::regs::kTm, 1);
    f.Write(sppu::regs::kTs, extbg ? 2 : 1);
    f.Write(sppu::regs::kCgwsel, 2);
    f.Write(sppu::regs::kCgadsub, 0x61);  // BG1 and backdrop, half
    f.Write(sppu::regs::kColdata, 0x24);
    f.Write(sppu::regs::kW12Sel, 0x82);  // BG1 window1, BG2 window2
    f.Write(sppu::regs::kWh0, 2);
    f.Write(sppu::regs::kWh1, 3);
    f.Write(sppu::regs::kWh2, 4);
    f.Write(sppu::regs::kWh3, 5);
    f.Write(sppu::regs::kTmw, 1);
    f.Write(sppu::regs::kTsw, extbg ? 2 : 1);
    f.Render();
    REQUIRE(f.Pixel(0) == 9);                    // identical opaque main/sub, half
    REQUIRE(f.Pixel(2) == (extbg ? 5U : 4U));    // backdrop main; opaque sub only with EXTBG
    REQUIRE(f.Pixel(4) == (extbg ? 17U : 13U));  // transparent sub disables half
  }
}

TEST_CASE("Timed window register writes preserve prior pixels and scheduler slice invariance", "[unit][ppu][windows]") {
  const auto run = [](TimeMasterT slice) {
    WindowFixture f;
    f.Write(sppu::regs::kTm, 1);
    f.Write(sppu::regs::kTmw, 1);
    f.Select(0, 2, 0);
    f.Write(sppu::regs::kWh0, 0);
    f.Write(sppu::regs::kWh1, 255);
    // At dot start x=67 expose BG1. Mid-dot x=69 re-enable masking; it
    // takes effect at x=70 under the existing dot-start replay contract.
    BusWrite(f.snes, sppu::regs::kTmw, 0, WindowFixture::kLine + (22U + 67U) * 4U);
    BusWrite(f.snes, sppu::regs::kTmw, 1, WindowFixture::kLine + (22U + 69U) * 4U + 2U);
    BusWrite(f.snes, sppu::regs::kWh0, 100, WindowFixture::kLine + (22U + 75U) * 4U);
    BusWrite(f.snes, sppu::regs::kWh1, 76, WindowFixture::kLine + (22U + 77U) * 4U);
    BusWrite(f.snes, sppu::regs::kW12Sel, 3, WindowFixture::kLine + (22U + 79U) * 4U);
    BusWrite(f.snes, sppu::regs::kWBgLog, 3, WindowFixture::kLine + (22U + 81U) * 4U);
    BusWrite(f.snes, sppu::regs::kW12Sel, 10, WindowFixture::kLine + (22U + 83U) * 4U);
    BusWrite(f.snes, sppu::regs::kWBgLog, 0, WindowFixture::kLine + (22U + 85U) * 4U);
    for (TimeMasterT t = slice; t < WindowFixture::kLine + 1112U; t += slice) f.snes.GetPpu().CatchUpTo(t);
    f.Render();
    std::vector<uint16_t> pixels;
    for (uint32_t x = 0; x < 256; ++x) {
      const bool visible = (x >= 67U && x <= 69U) || (x >= 75U && x <= 78U) || x >= 85U;
      REQUIRE(f.Pixel(x) == (visible ? 10U : 1U));
      pixels.push_back(f.Pixel(x));
    }
    return pixels;
  };
  const auto baseline = run(100000);
  REQUIRE(run(1) == baseline);
  REQUIRE(run(113) == baseline);
}

TEST_CASE("Reset clears window selection, logic, bounds, and per-screen masks", "[unit][ppu][windows]") {
  WindowFixture f;
  f.Select(0, 15, 3);
  f.Select(5, 15, 3);
  f.Write(sppu::regs::kTmw, 31);
  f.Write(sppu::regs::kTsw, 31);
  f.Render();
  f.snes.Reset();
  f.now = 1;
  WriteCgramWord(f.snes, 0, 12, f.now);
  f.Write(sppu::regs::kInidisp, 15);
  f.Write(sppu::regs::kColdata, 0x24);
  f.Write(sppu::regs::kCgadsub, 0x20);
  f.Write(sppu::regs::kCgwsel, 0x10);  // no selected color window => no inside region
  f.Render();
  REQUIRE(f.Pixel(67) == 12);
  for (uint16_t reg = sppu::regs::kW12Sel; reg <= sppu::regs::kTsw; ++reg) {
    REQUIRE(f.snes.GetPpu().GetShadow(reg) == 0);
  }
}

TEST_CASE("Clipping keeps the original BG and OBJ palette math eligibility", "[unit][ppu][windows][color-math]") {
  for (uint8_t source = 0; source < 3; ++source) {
    CAPTURE(source);
    WindowFixture f;
    if (source == 2U) {
      WriteCgramWord(f.snes, 0xC1, 20, f.now);
      f.Write(sppu::regs::kInidisp, 0x8F);
      WriteOamLowEntry(f.snes, 0, 64, WindowFixture::kY, 1, 8, f.now);
      f.Write(sppu::regs::kInidisp, 0x0F);
    }
    f.Write(sppu::regs::kTm, source == 0U ? 1U : 16U);
    f.Write(sppu::regs::kCgadsub, source == 0U ? 0x41U : 0x50U);
    f.Write(sppu::regs::kCgwsel, 0xC0);  // clip everywhere, math everywhere
    f.Write(sppu::regs::kColdata, 0x28);
    f.Render();
    REQUIRE(f.Pixel(67) == (source == 1U ? 0U : 8U));
  }
}

TEST_CASE("HDMA window bounds affect the following scanline including its last pixel", "[unit][ppu][windows][hdma]") {
  SNES snes;
  snes.Reset();
  TimeMasterT now = 1;
  WriteCgramWord(snes, 0, 12, now);
  BusWrite(snes, sppu::regs::kInidisp, 15, now++);
  BusWrite(snes, sppu::regs::kWObjSel, 0x20, now++);
  BusWrite(snes, sppu::regs::kCgwsel, 0x40, now++);  // show only inside color window
  const uint8_t table[] = {0x83, 10, 19, 0, 255, 40, 30, 0};
  for (uint32_t i = 0; i < sizeof(table); ++i) BusWrite(snes, 0x7E0000U + i, table[i], now++);
  BusWrite(snes, 0x4300, 1, now++);  // mode 1: WH0 then WH1
  BusWrite(snes, 0x4301, 0x26, now++);
  BusWrite(snes, 0x4302, 0, now++);
  BusWrite(snes, 0x4303, 0, now++);
  BusWrite(snes, 0x4304, 0x7E, now++);
  BusWrite(snes, 0x420C, 1, now++);
  constexpr TimeMasterT kEnd = 5U * 1364U;
  while (snes.GetScheduler().NextEventMasterTime() <= kEnd) {
    const auto next = snes.GetScheduler().NextEventMasterTime();
    snes.MachineSync(next);
    snes.GetScheduler().FireEventsThrough(next);
  }
  snes.MachineSync(kEnd);
  for (uint32_t row = 0; row < 4; ++row) {
    for (uint32_t x = 0; x < 256; ++x) {
      CAPTURE(row, x);
      const bool visible = row == 1U || (row == 0U && x >= 10U && x <= 19U);
      const auto index = (row + 1U) * sppu::regs::kFrameBufferWidth + sppu::regs::kVisibleHStart + x;
      REQUIRE(snes.GetPpu().GetBackBuffer()[index] == (visible ? 12U : 0U));
    }
  }
}

TEST_CASE("OBJ window masking does not postpone the scanline OAM snapshot", "[unit][ppu][windows]") {
  WindowFixture f;
  f.Write(sppu::regs::kTm, 16);
  f.Write(sppu::regs::kTmw, 16);
  f.Select(4, 2, 0);
  f.Write(sppu::regs::kWh0, 0);
  f.Write(sppu::regs::kWh1, 66);
  // Complete the forced-blank update before the masked pixels.
  f.now = WindowFixture::kLine + (22U + 60U) * 4U;
  f.Write(sppu::regs::kInidisp, 0x8F);
  WriteOamLowEntry(f.snes, 0, 64, 100, 1, 0, f.now);
  f.Write(sppu::regs::kInidisp, 0x0F);
  f.Render();
  REQUIRE(f.Pixel(65) == 1);
  REQUIRE(f.Pixel(67) == 15);
}

namespace {

// Test scenes use the same limit/flip/X=-256 cases as the hardware diagnostic:
// https://github.com/undisbeliever/snes-test-roms/blob/master/src/hardware-tests/object-dropout-test.asm
// Colors identify tile columns without depending on that ROM's artwork.
struct ObjLimitFixture {
  SNES snes;
  TimeMasterT now = 1;
  std::array<uint8_t, 544> oam{};
  static constexpr uint8_t kY = 40;
  static constexpr TimeMasterT kAfterLine = 42U * 1364U;

  explicit ObjLimitFixture(ConsoleModel model = ConsoleModel::kThreeChip) {
    snes.SetConsoleModelPending(model);
    snes.Reset();
    Write(sppu::regs::kVmain, 0x80U);
    for (uint8_t color = 1; color <= 8U; ++color) {
      WriteCgramWord(snes, static_cast<uint8_t>(0x80U + color), color, now);
      uint8_t pixels[64];
      for (auto& pixel : pixels) pixel = color;
      WriteTile4bpp(snes, 0U, static_cast<uint16_t>(color - 1U), pixels, now);
    }
    // Fully off-screen, unlike X=-256 which still consumes sprite/tile slots.
    for (uint8_t obj = 0; obj < 128U; ++obj) Sprite(obj, -255);
    Write(sppu::regs::kTm, sppu::regs::kTmObjMask);
  }

  void Write(uint16_t reg, uint8_t value) { BusWrite(snes, reg, value, now++); }
  void Sprite(uint8_t index, int16_t x, bool large = false, uint8_t tile = 0, uint8_t attr = 0, uint8_t y = kY) {
    const auto base = static_cast<std::size_t>(index) * 4U;
    oam[base] = static_cast<uint8_t>(x);
    oam[base + 1U] = y;
    oam[base + 2U] = tile;
    oam[base + 3U] = attr;
    const unsigned shift = (index & 3U) * 2U;
    auto& high = oam[512U + index / 4U];
    high = static_cast<uint8_t>((high & ~(3U << shift)) |
                                ((static_cast<unsigned>(x < 0) | (static_cast<unsigned>(large) << 1U)) << shift));
  }
  void Start(uint8_t size = 0, uint8_t first = 0, bool rotate = false, bool blank = false) {
    SetOamByteAddress(snes, 0U, now);
    for (uint8_t byte : oam) Write(sppu::regs::kOamData, byte);
    Write(sppu::regs::kObsel, static_cast<uint8_t>(size << 5U));
    Write(sppu::regs::kOamAddL, static_cast<uint8_t>(first * 2U));
    Write(sppu::regs::kOamAddH, rotate ? 0x80U : 0U);
    Write(sppu::regs::kInidisp, blank ? 0x8FU : 0x0FU);
    REQUIRE(now < 40U * 1364U);
  }
  uint8_t Flags(TimeMasterT time = kAfterLine) { return BusRead(snes, sppu::regs::kStat77, time).data & 0xC0U; }
  void Render() { snes.GetPpu().CatchUpTo(kFrameEndNtsc); }
  uint16_t Pixel(uint32_t x, uint32_t y = kY) const {
    const auto view = snes.GetPpu().BuildFrontView();
    return view.pixels[y * view.stride + x];
  }
};

}  // namespace

TEST_CASE("OBJ range limit selects 32 sprites without time-over", "[unit][ppu][obj-limits]") {
  for (uint8_t count : std::array<uint8_t, 2>{32U, 33U}) {
    ObjLimitFixture f;
    for (uint8_t i = 0; i < 32U; ++i) f.Sprite(i, 0);
    // The rejected 33rd sprite must not contribute its eight tiles.
    if (count == 33U) f.Sprite(32, 80, true, 1);
    f.Start(2);
    REQUIRE(f.Flags() == (count == 33U ? 0x40U : 0U));
    f.Render();
    REQUIRE(f.Pixel(0) == 1U);
    REQUIRE(f.Pixel(80) == 0U);
  }
}

TEST_CASE("OBJ rotation wraps selection and pixel priority through sprite 127", "[unit][ppu][obj-limits]") {
  ObjLimitFixture f;
  for (uint8_t i = 0; i < 32U; ++i) f.Sprite(i, 0);
  f.Sprite(31, 80, false, 1);
  f.Sprite(127, 0, false, 2);
  bool rotate = false;
  SECTION("disabled ignores OAM address") {}
  SECTION("enabled starts at sprite 127") { rotate = true; }
  f.Start(0, 127, rotate);
  REQUIRE(f.Flags() == 0x40U);
  f.Render();
  REQUIRE(f.Pixel(0) == (rotate ? 3U : 1U));
  REQUIRE(f.Pixel(80) == (rotate ? 0U : 2U));
}

TEST_CASE("OBJ rotation follows OAM port increments and VBlank address reload", "[unit][ppu][obj-limits]") {
  ObjLimitFixture f;
  f.Sprite(0, 0, false, 0);
  f.Sprite(1, 0, false, 1);
  f.Start(0, 0, true);
  SECTION("read increments") {
    for (int i = 0; i < 4; ++i) (void)BusRead(f.snes, sppu::regs::kRdOam, f.now++);
  }
  SECTION("write increments") {
    // Write while the scanner is away from the two competing sprites.
    f.now = 10U * 1364U + 120U * 4U;
    for (int i = 0; i < 4; ++i) f.Write(sppu::regs::kOamData, f.oam[static_cast<std::size_t>(i)]);
  }
  f.Render();
  REQUIRE(f.Pixel(0) == 2U);
  REQUIRE(f.snes.GetPpu().GetOamByteAddr() == 0U);
  f.snes.GetPpu().CatchUpTo(kFrameEndNtsc * 2U);
  REQUIRE(f.Pixel(0) == 1U);
}

TEST_CASE("OBJ rotation on a record's last byte advances the first sprite per line", "[unit][ppu][obj-limits]") {
  // Anomie's register doc, "Sprite Priority": when the internal OAM address
  // rests on the last byte of a 4-byte sprite record, the rotation point
  // becomes ((address >> 2) + Y) & 0x7F for line Y instead of a fixed index.
  // His worked example: all 128 8x8 sprites at Y=63, $8000 to $2102/$2103,
  // then three reads of $2138 make sprites 63-70 take priority across
  // successive scanlines. The colours here play the same role as those
  // indices: sprite 40 is drawn over sprite 41 unless sprite 41 is first.
  // https://raw.githubusercontent.com/gilligan/snesdev/master/docs/snes_registers.txt
  ObjLimitFixture f;
  f.Sprite(40, 16, false, 0);  // tile 0 reads as colour 1
  f.Sprite(41, 16, false, 1);  // tile 1 reads as colour 2
  bool odd_address = false;
  bool rotate = true;
  SECTION("record boundary holds a fixed rotation point") {}
  SECTION("last byte of a record advances the rotation point") { odd_address = true; }
  SECTION("rotation disabled ignores the address") {
    odd_address = true;
    rotate = false;
  }
  f.Start(0, 0, rotate);
  if (odd_address) {
    for (int i = 0; i < 3; ++i) (void)BusRead(f.snes, sppu::regs::kRdOam, f.now++);
    REQUIRE(f.snes.GetPpu().GetOamByteAddr() == 3U);
  }
  f.Render();
  REQUIRE(f.Pixel(16, 40) == 1U);
  // Only the quirk moves sprite 41 ahead of sprite 40 on the following line.
  REQUIRE(f.Pixel(16, 41) == (rotate && odd_address ? 2U : 1U));
}

TEST_CASE("OBJ fetch limit keeps the last selected sprites and leftmost columns", "[unit][ppu][obj-limits]") {
  ObjLimitFixture f;
  bool flipped = false;
  SECTION("normal") {}
  SECTION("horizontal flip still drops screen-right columns") { flipped = true; }
  // Four later 64-pixel sprites cost 32 tiles. Only two columns of sprite 0 fit.
  f.Sprite(0, 0, true, 0, flipped ? 0x40U : 0U);
  for (uint8_t i = 1; i <= 4U; ++i) f.Sprite(i, 128, true);
  f.Start(2);
  REQUIRE(f.Flags() == 0x80U);
  f.Render();
  REQUIRE(f.Pixel(0) == (flipped ? 8U : 1U));
  REQUIRE(f.Pixel(8) == (flipped ? 7U : 2U));
  REQUIRE(f.Pixel(15) == (flipped ? 7U : 2U));
  REQUIRE(f.Pixel(16) == 0U);
  REQUIRE(f.Pixel(63) == 0U);
  REQUIRE(f.Pixel(128) == 1U);
}

TEST_CASE("OBJ time-over requires a 35th tile and counts transparent tiles", "[unit][ppu][obj-limits]") {
  for (uint8_t extra : std::array<uint8_t, 2>{2U, 3U}) {
    ObjLimitFixture f;
    for (uint8_t i = 0; i < 4U; ++i) f.Sprite(i, 128, true);
    // Tile 32 is zero-filled (transparent), but each fetch still consumes time.
    for (uint8_t i = 0; i < extra; ++i) f.Sprite(static_cast<uint8_t>(4U + i), 0, false, 32);
    f.Start(2);
    REQUIRE(f.Flags() == (extra == 3U ? 0x80U : 0U));
    f.Render();
    REQUIRE(f.Pixel(0) == 0U);
    // First sprite's last column is missing at 35, revealing the next sprite.
    REQUIRE(f.Pixel(128) == 1U);
  }
}

TEST_CASE("OBJ fetch order reverses the rotated selection order", "[unit][ppu][obj-limits]") {
  ObjLimitFixture f;
  f.Sprite(127, 0, true);
  for (uint8_t i = 0; i < 4U; ++i) f.Sprite(i, 128, true);
  f.Start(2, 127, true);
  REQUIRE(f.Flags() == 0x80U);
  f.Render();
  REQUIRE(f.Pixel(8) == 2U);
  REQUIRE(f.Pixel(16) == 0U);
}

TEST_CASE("OBJ off-screen clipping counts only eligible sprites and tile columns", "[unit][ppu][obj-limits]") {
  SECTION("fully hidden sprites do not exhaust the range limit") {
    ObjLimitFixture f;
    for (uint8_t i = 0; i < 32U; ++i) f.Sprite(i, -8);
    f.Sprite(32, -7);
    f.Start();
    REQUIRE(f.Flags() == 0U);
    f.Render();
    REQUIRE(f.Pixel(0) == 1U);
    REQUIRE(f.Pixel(1) == 0U);
  }
  SECTION("wide sprites clipped at either edge cost one tile each") {
    ObjLimitFixture f;
    for (uint8_t i = 0; i < 32U; ++i) f.Sprite(i, i < 16U ? -63 : 255, true);
    f.Start(2);
    REQUIRE(f.Flags() == 0U);
    f.Render();
    REQUIRE(f.Pixel(0) == 8U);
    REQUIRE(f.Pixel(1) == 0U);
    REQUIRE(f.Pixel(254) == 0U);
    REQUIRE(f.Pixel(255) == 1U);
  }
  SECTION("a tile ending at x=-1 is excluded but ending at x=0 counts") {
    for (int16_t x : std::array<int16_t, 2>{-16, -15}) {
      ObjLimitFixture f;
      for (uint8_t i = 0; i < 8U; ++i) f.Sprite(i, 128, true);
      f.Sprite(8, x, true);
      f.Start(1);  // Eight 32px sprites = 32; left sprite contributes 2 or 3.
      REQUIRE(f.Flags() == (x == -16 ? 0U : 0x80U));
      f.Render();
      REQUIRE(f.Pixel(0) == (x == -16 ? 3U : 2U));
    }
  }
}

TEST_CASE("OBJ X=-256 consumes slots and all tile columns without drawing", "[unit][ppu][obj-limits]") {
  SECTION("range only") {
    ObjLimitFixture f;
    for (uint8_t i = 0; i < 32U; ++i) f.Sprite(i, -256);
    f.Sprite(32, 80);
    f.Start();
    REQUIRE(f.Flags() == 0x40U);
    f.Render();
    REQUIRE(f.Pixel(0) == 0U);
    REQUIRE(f.Pixel(80) == 0U);
  }
  SECTION("time only, including invisible wide sprites") {
    ObjLimitFixture f;
    f.Sprite(0, 0, true);
    for (uint8_t i = 1; i <= 4U; ++i) f.Sprite(i, -256, true);
    f.Start(2);
    REQUIRE(f.Flags() == 0x80U);
    f.Render();
    REQUIRE(f.Pixel(8) == 2U);
    REQUIRE(f.Pixel(16) == 0U);
    REQUIRE(f.Pixel(128) == 0U);
  }
}

TEST_CASE("STAT77 overflows latch across lines and reads until frame start", "[unit][ppu][obj-limits]") {
  ObjLimitFixture f;
  for (uint8_t i = 0; i < 33U; ++i) f.Sprite(i, 0, true);
  f.Start();  // 32 selected 16px sprites exceed both limits.
  REQUIRE(f.Flags() == 0xC0U);
  REQUIRE(f.Flags(ObjLimitFixture::kAfterLine + 1U) == 0xC0U);
  REQUIRE(f.Flags(100U * 1364U) == 0xC0U);  // Empty scanline.
  REQUIRE(f.Flags(225U * 1364U) == 0xC0U);  // VBlank does not clear.
  f.now = 226U * 1364U;
  f.Write(sppu::regs::kInidisp, 0x8FU);
  REQUIRE(f.Flags(227U * 1364U) == 0xC0U);  // Forced blank does not clear.
  REQUIRE(f.Flags(262U * 1364U - 1U) == 0xC0U);
  REQUIRE(f.Flags(262U * 1364U) == 0U);
}

TEST_CASE("OBJ overflow evaluation is independent of layer enables and windows", "[unit][ppu][obj-limits]") {
  ObjLimitFixture f;
  for (uint8_t i = 0; i < 33U; ++i) f.Sprite(i, 0, true);
  bool blank = false;
  SECTION("TM and TS disable OBJ") { f.Write(sppu::regs::kTm, 0U); }
  SECTION("window hides OBJ") {
    f.Write(sppu::regs::kWObjSel, 0x02U);
    f.Write(sppu::regs::kWh0, 0U);
    f.Write(sppu::regs::kWh1, 255U);
    f.Write(sppu::regs::kTmw, sppu::regs::kTmObjMask);
  }
  SECTION("forced blank suppresses evaluation") { blank = true; }
  f.Start(0, 0, false, blank);
  REQUIRE(f.Flags() == (blank ? 0U : 0xC0U));
  f.Render();
  REQUIRE(f.Pixel(0) == 0U);
}

namespace {

// Start of an NTSC dot, including the two long dots near the line end.
TimeMasterT ObjDotTime(uint32_t line, uint32_t dot) {
  return line * 1364U + dot * 4U + (dot > 323U ? 2U : 0U) + (dot > 327U ? 2U : 0U);
}

// The first two pixels identify the source tile row and its local Y, so
// adjacent fields, tile crossings and the two halves of tall OBJ are distinct.
void WriteObjRowMarkers(ObjLimitFixture& f) {
  for (uint8_t tile = 0; tile < 8U; ++tile) {
    uint8_t pixels[64]{};
    for (uint8_t y = 0; y < 8U; ++y) {
      pixels[y * 8U] = static_cast<uint8_t>(tile + 1U);
      pixels[y * 8U + 1U] = static_cast<uint8_t>(y + 1U);
    }
    WriteTile4bpp(f.snes, 0U, static_cast<uint16_t>(tile * 16U), pixels, f.now);
  }
}

void CheckObjRow(const ObjLimitFixture& f, uint32_t x, uint32_t y, uint32_t source) {
  CAPTURE(x, y, source);
  REQUIRE(f.Pixel(x, y) == source / 8U + 1U);
  REQUIRE(f.Pixel(x + 1U, y) == source % 8U + 1U);
}

}  // namespace

TEST_CASE("OBJ fields alternate source rows within each flipped square", "[unit][ppu][obj-interlace]") {
  struct Size {
    uint32_t width;
    uint32_t height;
  };
  constexpr Size sizes[8][2] = {
      {{8, 8}, {16, 16}},   {{8, 8}, {32, 32}},   {{8, 8}, {64, 64}},   {{16, 16}, {32, 32}},
      {{16, 16}, {64, 64}}, {{32, 32}, {64, 64}}, {{16, 32}, {32, 64}}, {{16, 32}, {32, 32}},
  };
  for (uint8_t mode = 0; mode < 8U; ++mode) {
    ObjLimitFixture f;
    WriteObjRowMarkers(f);
    for (uint8_t i = 0; i < 4U; ++i) {
      f.Sprite(i, static_cast<int16_t>(64 * i), i >= 2U, 0, (i & 1U) ? 0x80U : 0U);
    }
    f.Write(sppu::regs::kSetini, 2U);
    f.Start(mode);
    for (uint32_t field = 0; field < 2U; ++field) {
      CAPTURE(mode, field);
      f.snes.GetPpu().CatchUpTo((field + 1U) * kFrameEndNtsc);
      for (uint32_t i = 0; i < 4U; ++i) {
        const auto [width, height] = sizes[mode][i / 2U];
        for (uint32_t row = field; row < height; row += 2U) {
          const auto square = row / width * width;
          const auto flipped = square + width - 1U - row % width;
          CheckObjRow(f, 64U * i, f.kY + row / 2U, (i & 1U) ? flipped : row);
        }
        REQUIRE(f.Pixel(64U * i, f.kY + height / 2U) == 0U);
      }
    }
  }
}

TEST_CASE("OBJ wrap uses eight-bit Y before field expansion independently of screen mode",
          "[unit][ppu][obj-interlace]") {
  for (uint8_t mode = 0; mode < 4U; ++mode) {
    ObjLimitFixture f;
    WriteObjRowMarkers(f);
    f.Sprite(0, 0, false, 0, 0, 254);
    f.Sprite(1, 8, false, 0, 0x80, 254);
    f.Write(sppu::regs::kSetini, mode);
    f.Start();
    // Setup finishes after the initial line zero. Observe the next two fields.
    for (uint32_t frame : {2U, 3U}) {
      CAPTURE(mode, frame);
      const bool woven = (mode & 1U) != 0U;
      f.snes.GetPpu().CatchUpTo(frame * kFrameEndNtsc + (woven && frame == 3U ? 1364U : 0U));
      const bool interlace = (mode & 2U) != 0U;
      const auto first = interlace ? (frame == 2U ? 5U : 4U) : 2U;
      const uint32_t row = woven && frame == 2U ? 1U : 0U;
      CheckObjRow(f, 0, row, first);
      CheckObjRow(f, 8, row, 7U - first);
      REQUIRE(f.Pixel(0, (interlace ? 2U : 6U) * (woven ? 2U : 1U) + row) == 0U);
    }
  }
}

TEST_CASE("OBJ interlace samples range before limits and row at tile address setup", "[unit][ppu][obj-interlace]") {
  SECTION("the range check samples SETINI after position") {
    for (uint32_t dot : {1U, 2U}) {
      ObjLimitFixture f;
      WriteObjRowMarkers(f);
      for (uint8_t i = 0; i < 33U; ++i) f.Sprite(i, 0, true, 0, 0, 32);
      f.Start(0, 0, false, true);
      f.now = ObjDotTime(39, 340);
      f.Write(sppu::regs::kInidisp, 0x0FU);
      f.now = ObjDotTime(40, dot);
      f.Write(sppu::regs::kSetini, 2U);
      f.now = ObjDotTime(40, 256);
      f.Write(sppu::regs::kSetini, 0U);  // Fetch normally after selection.
      REQUIRE(f.Flags(ObjDotTime(41, 0)) == 0U);
      f.Render();
      REQUIRE(f.Pixel(0) == (dot == 1U ? 0U : 2U));
    }
  }
  SECTION("switching after address setup leaves the sampled row intact") {
    for (uint32_t dot : {271U, 272U}) {
      ObjLimitFixture f;
      WriteObjRowMarkers(f);
      f.Sprite(0, 0);
      f.Start();
      f.now = ObjDotTime(42, dot);
      f.Write(sppu::regs::kSetini, 2U);
      f.Render();
      CheckObjRow(f, 0, 42, dot == 271U ? 4U : 2U);
      CheckObjRow(f, 0, 43, 6U);
      REQUIRE(f.Pixel(0, 44) == 0U);
    }
  }
}

TEST_CASE("OBJ interlace keeps both overflow limits and reverse fetch order", "[unit][ppu][obj-interlace]") {
  ObjLimitFixture f;
  for (uint8_t i = 0; i < 33U; ++i) f.Sprite(i, 0, true);
  f.Sprite(14, 32, true);  // Would need tile 35.
  f.Sprite(15, 64, true);  // Last two slots after fetching sprites 31..16.
  f.Sprite(32, 96, true);  // Outside the 32 selected indices.
  f.Write(sppu::regs::kSetini, 2U);
  f.Start();
  for (uint32_t field = 0; field < 2U; ++field) {
    CAPTURE(field);
    REQUIRE(f.Flags(field * 262U * 1364U + f.kAfterLine) == 0xC0U);
    f.snes.GetPpu().CatchUpTo((field + 1U) * kFrameEndNtsc);
    REQUIRE(f.Pixel(32) == 0U);
    REQUIRE(f.Pixel(64) == 1U);
    REQUIRE(f.Pixel(72) == 2U);
    REQUIRE(f.Pixel(96) == 0U);
  }
}

TEST_CASE("OBJ range-over asserts during the preceding line's 33rd selection", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  for (uint8_t i = 0; i < 33U; ++i) f.Sprite(i, 0);
  f.Start();
  // Index 32: position at dot 64, selection at dot 65. Reads observe
  // completed dots, consistent with the PPU's partial-dot catch-up contract.
  REQUIRE(f.Flags(ObjDotTime(40, 65)) == 0U);
  REQUIRE(f.Flags(ObjDotTime(40, 66) - 1U) == 0U);
  REQUIRE(f.Flags(ObjDotTime(40, 66)) == 0x40U);
  REQUIRE(f.Flags(ObjDotTime(41, 0)) == 0x40U);
}

TEST_CASE("Mid-dot blanking cannot cancel selection or expose STAT77 before completion",
          "[unit][ppu][obj-timing][replay]") {
  ObjLimitFixture f;
  for (uint8_t i = 0; i < 33U; ++i) f.Sprite(i, 0);
  f.Start();
  f.now = ObjDotTime(40, 65) + 1U;
  f.Write(sppu::regs::kInidisp, 0x8FU);
  CHECK(f.Flags(f.now) == 0U);
  CHECK(f.snes.GetPpu().IsForcedBlank());
  CHECK(f.Flags(ObjDotTime(40, 66)) == 0x40U);
}

TEST_CASE("OBJ time-over distinguishes the 34th fetch from the 35th tile setup", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  for (uint8_t i = 0; i < 4U; ++i) f.Sprite(i, 0, true);
  for (uint8_t i = 4; i < 7U; ++i) f.Sprite(i, 128);
  f.Start(2);  // 4*8 + 3 = 35 tiles, no range overflow.
  REQUIRE(f.Flags(ObjDotTime(40, 338)) == 0U);
  REQUIRE(f.Flags(ObjDotTime(40, 339)) == 0U);
  REQUIRE(f.Flags(ObjDotTime(41, 0)) == 0x80U);
}

TEST_CASE("OBJ selection retains indices and fetch resamples OAM before latching pixels", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40);
  f.Start();
  // Selection already found sprite 0. Fetch must consume its later X/tile.
  f.now = ObjDotTime(40, 100);
  f.Write(sppu::regs::kInidisp, 0x8F);
  WriteOamLowEntry(f.snes, 0, 80, 40, 1, 0, f.now);
  f.Write(sppu::regs::kInidisp, 0x0F);
  // After the fetch window, changes must leave the prepared line intact.
  f.now = ObjDotTime(41, 4);
  f.Write(sppu::regs::kInidisp, 0x8F);
  WriteOamLowEntry(f.snes, 0, 120, 40, 2, 0, f.now);
  f.Write(sppu::regs::kInidisp, 0x0F);
  f.Render();
  REQUIRE(f.Pixel(40) == 0U);
  REQUIRE(f.Pixel(80) == 2U);
  REQUIRE(f.Pixel(120) == 0U);
  REQUIRE(f.Pixel(80, 41) == 0U);
  REQUIRE(f.Pixel(120, 41) == 3U);
}

TEST_CASE("OBJ changes after selection cannot add a sprite to the prepared line", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40, false, 0, 0, 100);  // Vertically absent at selection.
  f.Start();
  f.now = ObjDotTime(40, 100);
  f.Write(sppu::regs::kInidisp, 0x8F);
  WriteOamLowEntry(f.snes, 0, 40, 40, 0, 0, f.now);
  f.Write(sppu::regs::kInidisp, 0x0F);
  f.Render();
  REQUIRE(f.Pixel(40) == 0U);
  REQUIRE(f.Pixel(40, 41) == 1U);
}

TEST_CASE("OBJ fetches observe only accepted VRAM uploads preceding the fetch", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40);
  f.Start();
  SetVramAddress(f.snes, 0U, f.now);
  uint16_t expected = 1U;
  SECTION("HBlank cannot replace planes 0 and 1 at the fetch") {
    f.now = ObjDotTime(40, 272);
    f.Write(sppu::regs::kVmDataL, 0U);
  }
  SECTION("HBlank cannot replace planes 2 and 3 at the fetch") {
    SetVramAddress(f.snes, 8U, f.now);
    f.now = ObjDotTime(40, 273);
    f.Write(sppu::regs::kVmDataL, 0xFFU);
  }
  SECTION("forced blank upload before or after both words") {
    bool before = false;
    SECTION("before") {
      before = true;
      expected = 0U;
    }
    SECTION("after") {}
    f.now = ObjDotTime(40, before ? 268U : 276U);
    f.Write(sppu::regs::kInidisp, 0x8FU);
    f.Write(sppu::regs::kVmDataL, 0U);
    f.Write(sppu::regs::kInidisp, 0x0FU);
  }
  f.Render();
  REQUIRE(f.Pixel(40) == expected);
}

TEST_CASE("OBJ planes 2 and 3 are sampled one dot after planes 0 and 1", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40);
  f.Start();
  SetVramAddress(f.snes, 8U, f.now);
  // Synthetic sub-dot ordering tests the fetch fence, not CPU throughput.
  // The low word was sampled at 272. Replay the blanked upload and
  // unblank at 273, with bit 7 clear on the bus for the second fetch.
  f.now = ObjDotTime(40, 272) + 1U;
  f.Write(sppu::regs::kInidisp, 0x8FU);
  f.Write(sppu::regs::kVmDataL, 0x0FU);
  f.Write(sppu::regs::kInidisp, 0x0FU);
  f.Render();
  REQUIRE(f.Pixel(40) == 1U);
  REQUIRE(f.Pixel(44) == 5U);
}

TEST_CASE("OBJ fetched rows survive visible-line VRAM and OBSEL changes", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40);
  f.Start();
  SetVramAddress(f.snes, 0U, f.now);
  f.now = ObjDotTime(41, 22U + 44U);
  f.Write(sppu::regs::kVmDataL, 0U);
  f.Write(sppu::regs::kObsel, 1U);  // Switch to a blank tile region.
  f.Render();
  REQUIRE(f.Pixel(40) == 1U);
  REQUIRE(f.Pixel(47) == 1U);
  REQUIRE(f.Pixel(40, 41) == 0U);
}

TEST_CASE("OBJ line buffers preserve live palette windows and screen enables", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40);
  f.Start();
  SECTION("palette writes change already-fetched sprite colors") {
    f.now = ObjDotTime(41, 22U + 42U);
    WriteCgramWord(f.snes, 0x81U, 0x03E0U, f.now);
    f.Render();
    REQUIRE(f.Pixel(40) == 1U);
    REQUIRE(f.Pixel(47) == 0x03E0U);
  }
  SECTION("TM changes expose already-fetched sprites") {
    f.Write(sppu::regs::kTm, 0U);
    f.now = ObjDotTime(41, 22U + 44U);
    f.Write(sppu::regs::kTm, sppu::regs::kTmObjMask);
    f.Render();
    REQUIRE(f.Pixel(40) == 0U);
    REQUIRE(f.Pixel(47) == 1U);
  }
  SECTION("window changes expose already-fetched sprites") {
    f.Write(sppu::regs::kWObjSel, 0x02U);
    f.Write(sppu::regs::kWh0, 0U);
    f.Write(sppu::regs::kWh1, 255U);
    f.Write(sppu::regs::kTmw, sppu::regs::kTmObjMask);
    f.now = ObjDotTime(41, 22U + 44U);
    f.Write(sppu::regs::kTmw, 0U);
    f.Render();
    REQUIRE(f.Pixel(40) == 0U);
    REQUIRE(f.Pixel(47) == 1U);
  }
}

TEST_CASE("OBJ enabling display after selection cannot retroactively populate a line", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40);
  f.Start(0, 0, false, true);
  f.now = ObjDotTime(40, 260);
  f.Write(sppu::regs::kInidisp, 0x0FU);
  f.Render();
  REQUIRE(f.Pixel(40) == 0U);
  REQUIRE(f.Pixel(40, 41) == 1U);
}

TEST_CASE("OBJ forced blank during graphics fetch suppresses the fetched tile", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40);
  f.Start();
  f.now = ObjDotTime(40, 272);
  f.Write(sppu::regs::kInidisp, 0x8FU);
  f.now = ObjDotTime(41, 0);
  f.Write(sppu::regs::kInidisp, 0x0FU);
  f.Render();
  REQUIRE(f.Pixel(40) == 0U);
  REQUIRE(f.Pixel(40, 41) == 1U);
}

TEST_CASE("INIDISP stale forced blank disrupts only the overlapping OBJ graphics word on 3-chip",
          "[unit][ppu][inidisp][obj-timing][model]") {
  for (const auto model : {ConsoleModel::kEarlyThreeChip, ConsoleModel::kThreeChip, ConsoleModel::kOneChip}) {
    for (const uint32_t dot : {2U, 271U, 272U, 273U}) {
      CAPTURE(static_cast<int>(model), dot);
      ObjLimitFixture f(model);
      f.Sprite(0, 80, false, 1);  // Fetched second, colour 2.
      f.Sprite(1, 40);            // Fetched first, colour 1 (low planes only).
      f.Start();
      f.now = ObjDotTime(40, dot);
      BusWrite(f.snes, 0x7E0000U, 0x8FU, f.now - 6U);
      f.Write(sppu::regs::kInidisp, 0x0FU);  // Register already says unblanked.
      (void)f.Flags(f.now + 1U);             // Let a mid-dot read drain the write first.
      f.Render();

      // The missing sliver is this model's approximation, not a claim that
      // real hardware always returns transparent pixels for a missed word.
      const bool missed_word = model != ConsoleModel::kOneChip && dot >= 272U;
      CHECK(f.Pixel(40, 40) == (missed_word ? 0U : 1U));
      CHECK(f.Pixel(80, 40) == 2U);  // The next tile still fetches normally.
      CHECK(f.Pixel(40, 41) == 1U);  // The transient does not carry to the next row.
    }
  }
}

TEST_CASE("OBJ rotation is latched at selection start rather than the first pixel", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  f.Sprite(0, 40, false, 0);
  f.Sprite(1, 40, false, 1);
  f.Start(0, 0, true);
  f.now = ObjDotTime(40, 100);
  f.Write(sppu::regs::kOamAddL, 2U);
  f.Render();
  REQUIRE(f.Pixel(40) == 1U);
  REQUIRE(f.Pixel(40, 41) == 2U);
}

TEST_CASE("OBJ rectangular vertical flips preserve the order of square halves", "[unit][ppu][obj-timing]") {
  ObjLimitFixture f;
  uint8_t pixels[64];
  for (uint16_t row = 0; row < 4U; ++row) {
    std::fill(std::begin(pixels), std::end(pixels), static_cast<uint8_t>(row + 1U));
    WriteTile4bpp(f.snes, 0, static_cast<uint16_t>(row * 16U), pixels, f.now);
  }
  f.Sprite(0, 40, false, 0, 0x80U);
  f.Start(6);  // 16x32, top and bottom 16x16 halves each flip independently.
  f.Render();
  REQUIRE(f.Pixel(40, 40) == 2U);
  REQUIRE(f.Pixel(40, 48) == 1U);
  REQUIRE(f.Pixel(40, 56) == 4U);
  REQUIRE(f.Pixel(40, 64) == 3U);
}

TEST_CASE("OBJ pipeline catch-up partitioning preserves fetched output and status", "[unit][ppu][obj-timing]") {
  auto whole = std::make_unique<ObjLimitFixture>();
  auto sliced = std::make_unique<ObjLimitFixture>();
  for (auto* f : {whole.get(), sliced.get()}) {
    for (uint8_t i = 0; i < 33U; ++i) f->Sprite(i, static_cast<int16_t>((i * 23U) % 256U), true);
    f->Start(2, 17, true);
    f->now = ObjDotTime(40, 100) + 1U;
    WriteOamLowEntry(f->snes, 20, 180, 40, 2, 0x40, f->now);
    f->now = ObjDotTime(40, 301) + 2U;
    f->Write(sppu::regs::kObsel, 0x20U);
    f->now = ObjDotTime(41, 50) + 3U;
    WriteCgramWord(f->snes, 0x81, 0x03E0, f->now);
  }
  whole->snes.GetPpu().CatchUpTo(ObjDotTime(40, 0));
  sliced->snes.GetPpu().CatchUpTo(ObjDotTime(40, 0));
  // Include boundaries in both long dots and both fetch words, one cycle at a time.
  for (TimeMasterT t = ObjDotTime(40, 0) + 1U; t <= ObjDotTime(42, 0); ++t) {
    sliced->snes.GetPpu().CatchUpTo(t);
  }
  whole->snes.GetPpu().CatchUpTo(ObjDotTime(42, 0));
  REQUIRE(whole->Flags() == sliced->Flags());
  whole->Render();
  sliced->Render();
  for (uint32_t y = 0; y < 224U; ++y) {
    for (uint32_t x = 0; x < 256U; ++x) REQUIRE(whole->Pixel(x, y) == sliced->Pixel(x, y));
  }
}

TEST_CASE("Interlace weaves successive low-resolution fields and exits without stale rows", "[unit][ppu][hires]") {
  SNES snes;
  snes.Reset();
  auto& ppu = snes.GetPpu();
  TimeMasterT now = 0;
  constexpr TimeMasterT kPeriod = 262U * 1364U;
  BusWrite(snes, sppu::regs::kInidisp, 15U, now++);
  BusWrite(snes, sppu::regs::kSetini, 5U, now++);
  WriteCgramWord(snes, 0, 31U, now);
  ppu.CatchUpTo(kPeriod);
  REQUIRE(ppu.BuildFrontView().height == 239U);
  const auto second = 2U * kPeriod;
  ppu.CatchUpTo(second);
  auto view = ppu.BuildFrontView();
  REQUIRE(view.height == 478U);
  REQUIRE(view.width == 256U);
  REQUIRE(view.pixels[0] == 31U);
  REQUIRE(view.pixels[477U * view.stride + 255U] == 31U);
  now = second;
  WriteCgramWord(snes, 0, 992U, now);
  const auto third = second + 263U * 1364U;
  REQUIRE(ppu.ProjectHvAt(third - 4U).v == 262U);
  ppu.CatchUpTo(third);
  view = ppu.BuildFrontView();
  REQUIRE(view.pixels[0] == 992U);
  REQUIRE(view.pixels[view.stride] == 31U);
  BusWrite(snes, sppu::regs::kSetini, 0U, third);
  ppu.CatchUpTo(third + kPeriod);
  REQUIRE_FALSE(ppu.IsInterlaced());
  ppu.CatchUpTo(third + 2U * kPeriod);
  REQUIRE(ppu.BuildFrontView().height == 224U);
}

TEST_CASE("Hires OBJ covers two samples per dot and ranks against both BG priorities", "[unit][ppu][hires]") {
  for (uint8_t mode : {uint8_t{5}, uint8_t{6}}) {
    ObjLimitFixture f;
    f.Write(sppu::regs::kBgmode, mode);
    f.Write(sppu::regs::kTm, 0x11U);
    f.Write(sppu::regs::kTs, 0x11U);
    f.Write(sppu::regs::kBg1Sc, 0x40U);
    WriteCgramWord(f.snes, 1U, 31U, f.now);
    WriteCgramWord(f.snes, 2U, 31U, f.now);
    // The fixture's adjacent OBJ characters are solid indices 1 and 2.
    // Use the same characters for BG1, with a distinct palette.
    for (uint8_t i = 0; i < 8U; ++i) {
      f.Sprite(i, i * 8, false, 0, static_cast<uint8_t>((i % 4U) << 4U));
      WriteVramWord(f.snes, static_cast<uint16_t>(0x4000U + 5U * 32U + i), i < 4U ? 0U : 0x2000U, f.now);
    }
    f.Start();
    f.Render();
    const auto view = f.snes.GetPpu().BuildFrontView();
    REQUIRE(view.width == 512U);
    for (uint32_t x = 0; x < 128U; ++x) {
      CAPTURE(mode, x);
      const auto priority = x / 16U % 4U;
      const bool obj_wins = priority >= (x < 64U ? 1U : 3U);
      REQUIRE(f.Pixel(x) == (obj_wins ? 1U : 31U));
    }
  }
}

TEST_CASE("Active OAM reads follow the scan and reverse fetch with CPU byte phase", "[unit][ppu][oam]") {
  ObjLimitFixture f;
  f.Sprite(8, 17);
  f.Sprite(44, 91, true, 0, 0, 32);
  f.Sprite(127, 123, false, 0, 0, 90);
  f.Start();
  auto read = [&](uint32_t line, uint32_t dot) {
    return BusRead(f.snes, sppu::regs::kRdOam, ObjDotTime(line, dot)).data;
  };
  REQUIRE(read(40, 16) == 17U);
  REQUIRE(read(40, 17) == 40U);
  REQUIRE(read(40, 254) == 123U);
  REQUIRE(read(40, 255) == 90U);
  // Two tile slots for sprite 44, then one for 8. HBlank retains 8.
  REQUIRE(read(40, 270) == 91U);
  REQUIRE(read(40, 271) == 32U);
  REQUIRE(read(40, 272) == 91U);
  REQUIRE(read(40, 273) == 32U);
  REQUIRE(read(40, 274) == 17U);
  REQUIRE(read(40, 300) == 40U);
  REQUIRE(read(40, 339) == 17U);
  REQUIRE(read(48, 257) == 40U);
  REQUIRE(read(48, 300) == 17U);
  REQUIRE(f.snes.GetPpu().GetOamByteAddr() == 13U);
  REQUIRE(f.snes.GetPpu().GetOamByteAddrReload() == 0U);
}

TEST_CASE("Active OAM writes change only selected XY pairs and their high bytes", "[unit][ppu][oam]") {
  for (bool sliced : {false, true}) {
    CAPTURE(sliced);
    ObjLimitFixture f;
    f.Sprite(8, 17, false, 3, 0x30);
    f.Sprite(44, 91, false, 4, 0x80);
    f.Start();
    f.now = ObjDotTime(40, 4);
    SetOamByteAddress(f.snes, 0x3FEU, f.now);
    // Even write to sprite 4, odd write to 8. The latch travels with the
    // CPU phase. The physical high byte changes separately on each write.
    BusWrite(f.snes, sppu::regs::kOamData, 87, ObjDotTime(40, 8));
    BusWrite(f.snes, sppu::regs::kOamData, 40, ObjDotTime(40, 16));
    f.oam[513] = 87;
    f.oam[32] = 87;
    // Sprite 44 is first in reverse order. A later single write after
    // fetch updates only the retained high byte of sprite 8.
    BusWrite(f.snes, sppu::regs::kOamData, 88, ObjDotTime(40, 270));
    BusWrite(f.snes, sppu::regs::kOamData, 52, ObjDotTime(40, 271));
    BusWrite(f.snes, sppu::regs::kOamData, 0xDA, ObjDotTime(40, 323) + 2U);
    f.oam[176] = 88;
    f.oam[177] = 52;
    f.oam[523] = 52;
    f.oam[514] = 0xDA;
    auto& ppu = f.snes.GetPpu();
    if (sliced) {
      for (auto t = ObjDotTime(40, 0); t < ObjDotTime(40, 340); ++t) ppu.CatchUpTo(t);
    }
    f.now = ObjDotTime(40, 340);
    ppu.CatchUpTo(f.now);
    REQUIRE(ppu.GetOamByteAddr() == 3U);
    REQUIRE(ppu.GetOamByteAddrReload() == 0x3FEU);
    f.Write(sppu::regs::kInidisp, 0x8F);
    SetOamByteAddress(f.snes, 0, f.now);
    for (std::size_t i = 0; i < f.oam.size(); ++i) {
      CAPTURE(i);
      REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == f.oam[i]);
    }
  }
}

TEST_CASE("OAM reads preserve the active write latch across forced blank", "[unit][ppu][oam]") {
  ObjLimitFixture f;
  f.Sprite(12, 23);
  f.Start();
  f.now = ObjDotTime(40, 24);
  f.Write(sppu::regs::kOamData, 0x64);
  REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 40U);
  REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 23U);
  f.Write(sppu::regs::kInidisp, 0x8F);
  f.Write(sppu::regs::kOamData, 0xAB);
  SetOamByteAddress(f.snes, 2, f.now);
  REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 0x64U);
  REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 0xABU);
}

TEST_CASE("OAM resumes CPU addressing at VBlank and reloads on first-line unblank", "[unit][ppu][oam]") {
  for (bool overscan : {false, true}) {
    for (bool blank : {false, true}) {
      CAPTURE(overscan, blank);
      ObjLimitFixture f;
      f.Sprite(3, 77, false, 2, 3, 52);
      f.Write(sppu::regs::kSetini, overscan ? sppu::regs::kSetiniOverscanMask : 0U);
      f.Start(0, 3);
      const uint32_t line = overscan ? 240U : 225U;
      f.now = ObjDotTime(line - 1U, 320);
      if (blank) {
        f.Write(sppu::regs::kInidisp, 0x8F);
        REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 77U);
        REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, ObjDotTime(line, 0)).data == 52U);
        BusWrite(f.snes, sppu::regs::kInidisp, 0x0F, ObjDotTime(line, 1));
      } else {
        (void)BusRead(f.snes, sppu::regs::kRdOam, f.now++);
      }
      f.now = ObjDotTime(line, 2);
      REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 77U);
      f.Write(sppu::regs::kOamData, 0x45);
      SetOamByteAddress(f.snes, 12, f.now);
      (void)BusRead(f.snes, sppu::regs::kRdOam, f.now++);
      REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 0x45U);
    }
  }
}

TEST_CASE("A redirected XY commit reaches the current position sample only before it runs", "[unit][ppu][oam]") {
  for (uint32_t dot : {16U, 17U}) {
    CAPTURE(dot);
    ObjLimitFixture f;
    f.Sprite(8, 17, false, 0, 0, 100);
    f.Start();
    BusWrite(f.snes, sppu::regs::kOamData, 87, ObjDotTime(40, 8));
    BusWrite(f.snes, sppu::regs::kOamData, 40, ObjDotTime(40, dot));
    f.Render();
    REQUIRE(f.Pixel(87) == (dot == 16U ? 1U : 0U));
    REQUIRE(f.Pixel(87, 41) == 1U);
  }
}

TEST_CASE("OAM scan wraps from the line's rotated start despite address writes", "[unit][ppu][oam]") {
  ObjLimitFixture f;
  f.Sprite(127, 75);
  f.Sprite(0, 31);
  f.Start(0, 127, true);
  f.now = ObjDotTime(40, 0);
  REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 75U);
  // Reset the CPU phase and change the rotation point after dot zero.
  BusWrite(f.snes, sppu::regs::kOamAddL, 6, ObjDotTime(40, 1));
  REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, ObjDotTime(40, 2)).data == 31U);
  REQUIRE(f.snes.GetPpu().GetOamByteAddr() == 13U);
}

TEST_CASE("Interlaced OAM scan visits wrapped sprites that reverse fetch excludes", "[unit][ppu][oam][obj-interlace]") {
  ObjLimitFixture f;
  WriteObjRowMarkers(f);
  f.Sprite(8, 16, false, 0, 0, 254);
  f.Sprite(44, 64, false, 0, 0, 254);
  f.Sprite(76, 96, false, 0, 0, 252);  // Distance four is outside either field.
  f.Write(sppu::regs::kSetini, 2U);
  f.Start();
  // Skip the upload field. The odd NTSC field has one short line.
  TimeMasterT start = 262U * 1364U;
  for (uint32_t field : {1U, 0U}) {
    CAPTURE(field);
    auto read = [&](uint32_t line, uint32_t dot) {
      return BusRead(f.snes, sppu::regs::kRdOam, start + ObjDotTime(line, dot)).data;
    };
    REQUIRE(read(0, 152) == 96U);
    REQUIRE(read(0, 153) == 252U);
    REQUIRE(read(0, 270) == 64U);
    REQUIRE(read(0, 271) == 254U);
    REQUIRE(read(0, 272) == 16U);
    REQUIRE(read(0, 273) == 254U);
    // Line two is empty. The last fetch of line one still drives the port.
    REQUIRE(read(2, 300) == 16U);
    REQUIRE(read(2, 301) == 254U);
    start += 262U * 1364U - field * 4U;
    f.snes.GetPpu().CatchUpTo(start);
    CheckObjRow(f, 16, 0, 4U + field);
    CheckObjRow(f, 64, 1, 6U + field);
    REQUIRE(f.Pixel(96, 0) == 0U);
    REQUIRE(f.Pixel(16, 2) == 0U);
  }
}

TEST_CASE("Interlaced OAM fetch resumes after blank and replays XY commits around position setup",
          "[unit][ppu][oam][obj-interlace]") {
  for (bool sliced : {false, true}) {
    for (uint32_t commit : {272U, 273U}) {
      CAPTURE(sliced, commit);
      ObjLimitFixture f;
      WriteObjRowMarkers(f);
      f.Sprite(0, 120, false, 0, 0, 90);
      f.Sprite(8, 16);
      f.Sprite(44, 64, false, 0, 0, 38);
      f.Write(sppu::regs::kSetini, 2U);
      f.Start();
      f.now = ObjDotTime(40, 270);
      f.Write(sppu::regs::kInidisp, 0x8FU);
      REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 120U);
      REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, f.now++).data == 90U);
      // Blank skipped the first setup slot. The next slot still targets 44.
      f.now = ObjDotTime(40, 271);
      f.Write(sppu::regs::kInidisp, 0x0FU);
      f.Write(sppu::regs::kOamData, 88);
      BusWrite(f.snes, sppu::regs::kOamData, 40, ObjDotTime(40, commit));
      if (sliced) {
        for (auto t = f.now; t < ObjDotTime(40, 274); ++t) f.snes.GetPpu().CatchUpTo(t);
      }
      REQUIRE(BusRead(f.snes, sppu::regs::kRdOam, ObjDotTime(40, 274)).data == 16U);
      f.Render();
      CheckObjRow(f, 16, 40, 0);
      CheckObjRow(f, commit == 272U ? 88U : 64U, 40, commit == 272U ? 0U : 4U);
      CheckObjRow(f, 88, 41, 2);
    }
  }
}
