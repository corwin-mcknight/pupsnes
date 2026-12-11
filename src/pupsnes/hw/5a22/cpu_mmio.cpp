#include "pupsnes/hw/5a22/cpu_mmio.h"

#include <optional>

#include "pupsnes/core/emu_event.h"
#include "pupsnes/core/scheduler.h"
#include "pupsnes/core/signal_event.h"
#include "pupsnes/core/snes.h"
#include "pupsnes/hw/5a22/cpu.h"
#include "pupsnes/hw/5a22/dma_controller.h"
#include "pupsnes/hw/input/joypad.h"
#include "pupsnes/hw/rom/cartridge.h"
#include "pupsnes/hw/sppu/ppu.h"
#include "pupsnes/hw/sppu/ppu_regs.h"
#include "pupsnes/memory/systembus.h"

namespace pupsnes {

namespace {

// Pages $40-$43 cover both the legacy joypad serial ports ($4016/$4017 on
// page $40) and the standard 5A22 MMIO block ($4200-$43FF). Mapping the whole
// span keeps stray reads in this region from falling through to "unmapped" on
// the bus log even though most addresses inside $40-$41 are unimplemented.
//
// Access timing splits the span in two:
//   * Pages $40-$41 ($4000-$41FF) — manual joypad area. Each access costs 12
//     master cycles on real hardware (slowest bus class). The only live regs
//     here are $4016/$4017; everything else on these pages is unmapped but
//     still charged the 12-cycle slot.
//   * Pages $42-$43 ($4200-$43FF) — CPU/DMA register block. Real hardware
//     bills 6 master cycles (the "fast" bus class), matching the PPU/APU
//     register block at $2100-$21FF.
constexpr uint8_t kFirstMmioPage = 0x40U;
constexpr uint8_t kLastMmioPage = 0x43U;
constexpr uint8_t kFirstJoypadPage = 0x40U;
constexpr uint8_t kLastJoypadPage = 0x41U;
constexpr uint8_t kJoypadAccessCycles = 12U;
constexpr uint8_t kMmioAccessCycles = 6U;

void MapMmioBank(SystemBus& bus, DeviceIdT device_id, uint8_t bank) {
  for (uint16_t page = kFirstMmioPage; page <= kLastMmioPage; ++page) {
    const uint32_t base_offset = static_cast<uint32_t>(page) * 0x100U;
    const uint8_t access_cycles =
        (page >= kFirstJoypadPage && page <= kLastJoypadPage) ? kJoypadAccessCycles : kMmioAccessCycles;
    bus.MapPage({bank, static_cast<uint8_t>(page), device_id, base_offset, PageDeviceKind::kSameClockMmio,
                 access_cycles, nullptr, nullptr});
  }
}

}  // namespace

CpuMmio::CpuMmio(SNES& snes) : Device(snes) {}

void CpuMmio::Reset() {
  const bool was_fast = (memsel_ & 0x01U) != 0U;
  memsel_ = 0;
  nmitimen_ = 0;
  wrio_ = 0xFFU;
  multiplicand_ = 0xFFU;
  dividend_ = 0xFFFFU;
  quotient_ = 0;
  product_remainder_ = 0;
  math_shift_ = 0;
  math_cycles_remaining_ = 0;
  math_dividing_ = false;
  htime_ = 0;
  vtime_ = 0;
  timeup_latch_ = false;
  scheduled_match_time_ = kNoMatch;
  // Mirror the write path: only rebuild the page table when FASTROM was
  // actually on. No-op remap on a cold machine where both state and bus
  // already agree.
  if (was_fast) {
    snes_->cartridge->OnMemSelChanged(*snes_->system_bus, false);
  }
}

void CpuMmio::MapSystemBus(SystemBus& bus) {
  for (uint8_t bank_base : {uint8_t{0x00U}, uint8_t{0x80U}}) {
    for (uint8_t bank_offset = 0; bank_offset < 0x40U; ++bank_offset) {
      MapMmioBank(bus, GetDeviceId(), static_cast<uint8_t>(bank_base + bank_offset));
    }
  }
}

MmioReadResult CpuMmio::ReadRegister(uint32_t offset, TimeMasterT current_time) {
  const uint32_t reg = offset & 0xFFFFU;
  switch (reg) {
    case kMemSelOffset: return {memsel_, 0xFFU};
    case kRdDivLOffset: return {static_cast<uint8_t>(quotient_), 0xFFU};
    case kRdDivHOffset: return {static_cast<uint8_t>(quotient_ >> 8U), 0xFFU};
    case kRdMpyLOffset: return {static_cast<uint8_t>(product_remainder_), 0xFFU};
    case kRdMpyHOffset: return {static_cast<uint8_t>(product_remainder_ >> 8U), 0xFFU};

    case kRdioOffset:
      // No external programmable-I/O devices are modeled, so High-Z lines
      // read high through their pull-ups and output-low lines read low.
      return {wrio_, 0xFFU};

    case kRdNmiOffset: {
      // RDNMI read both samples and clears the VBlank NMI latch. Polling loops
      // of the form `BIT $4210 / BPL` see bit 7 high once per frame at VBlank
      // entry and fall back to 0 on the next read until the latch re-arms.
      const bool vblank_nmi = snes_->ppu->QueryAndClearVblankNmiFlag(current_time);
      uint8_t value = GetConsoleModelInfo(snes_->GetConsoleModelLive()).cpu_version;
      if (vblank_nmi) value = static_cast<uint8_t>(value | kRdNmiVblankFlagMask);
      return {value, kRdNmiDrivenMask};
    }

    case kTimeUpOffset: {
      // TIMEUP read: bit 7 reports the latch; reading clears it and de-asserts
      // /IRQ. Bits 6:0 are open-bus on hardware.
      const uint8_t value = timeup_latch_ ? kTimeUpFlagMask : uint8_t{0};
      if (timeup_latch_) {
        events::EmitWithHv(
            snes_->GetEmuEventSink(), current_time, [&] { return snes_->ppu->ProjectHvAt(current_time); },
            EmuEventKind::kIrqAcknowledged);
      }
      timeup_latch_ = false;
      return {value, kTimeUpFlagMask};
    }

    case kHvbJoyOffset: {
      // Query the PPU directly so the flags reflect the bus cycle's master time.
      // The PPU catches up internally; missing the call would leak stale h/v
      // from whenever the PPU last advanced.
      const PpuHvbStatus status = snes_->ppu->QueryHvbStatus(current_time);
      uint8_t value = 0;
      if (status.vblank) value = static_cast<uint8_t>(value | kHvbJoyVblankMask);
      if (status.hblank) value = static_cast<uint8_t>(value | kHvbJoyHblankMask);
      if (snes_->joypad->AutoReadBusy(current_time)) value = static_cast<uint8_t>(value | kHvbJoyAutoJoypadMask);
      return {value, kHvbJoyDrivenMask};
    }

    case kJoySer0Offset:
      // Manual serial port for P1. Only bit 0 carries pad data; leave bits 7-1
      // as open-bus rather than fabricating zeros — real hardware exposes a few
      // open I/O pins in that window.
      snes_->joypad->CatchUpTo(current_time);
      return {snes_->joypad->ReadJoySer0(), 0x01U};

    case kJoySer1Offset:
      // P2 manual serial port; bits 7-1 stay open-bus.
      snes_->joypad->CatchUpTo(current_time);
      return {snes_->joypad->ReadJoySer1(), 0x01U};

    case kAutoJoyResultFirst: {
      snes_->joypad->CatchUpTo(current_time);
      // $4218 JOY1L — A, X, L, R in bits 7..4, controller-type ID in bits 3..0.
      const uint8_t value = snes_->joypad->ReadJoy1L();
      return {value, 0xFFU};
    }

    case kAutoJoyResultFirst + 1U: {
      snes_->joypad->CatchUpTo(current_time);
      // $4219 JOY1H — B, Y, Select, Start, Up, Down, Left, Right.
      const uint8_t value = snes_->joypad->ReadJoy1H();
      return {value, 0xFFU};
    }

    case kAutoJoyResultFirst + 2U: snes_->joypad->CatchUpTo(current_time); return {snes_->joypad->ReadJoy2L(), 0xFFU};
    case kAutoJoyResultFirst + 3U: snes_->joypad->CatchUpTo(current_time); return {snes_->joypad->ReadJoy2H(), 0xFFU};

    default:
      if (reg > kAutoJoyResultFirst + 3U && reg <= kAutoJoyResultLast) {
        // $421C-$421F: JOY3/JOY4. No P3-P4 controllers; drive zero so
        // polling doesn't pick up open-bus garbage as phantom button presses.
        return {0x00U, 0xFFU};
      }
      // Write-only and unimplemented registers leave the bus undriven, so
      // the bus retains its last data value instead of receiving a hard zero.
      return {0x00U, 0x00U};
  }
}

void CpuMmio::WriteRegister(uint32_t offset, uint8_t data, TimeMasterT current_time) {
  const uint32_t reg = offset & 0xFFFFU;
  switch (reg) {
    case kWrMpyAOffset: multiplicand_ = data; return;
    case kWrDivLOffset: dividend_ = static_cast<uint16_t>((dividend_ & 0xFF00U) | data); return;
    case kWrDivHOffset:
      dividend_ = static_cast<uint16_t>((dividend_ & 0x00FFU) | (static_cast<uint32_t>(data) << 8U));
      return;
    case kWrMpyBOffset:
      // Even a busy trigger clears the product, but does not restart the
      // current operation or replace its shift register.
      product_remainder_ = 0;
      if (math_cycles_remaining_ != 0U) return;
      quotient_ = static_cast<uint16_t>((static_cast<uint32_t>(data) << 8U) | multiplicand_);
      math_shift_ = data;
      math_cycles_remaining_ = 8;
      math_dividing_ = false;
      return;
    case kWrDivBOffset:
      product_remainder_ = dividend_;
      if (math_cycles_remaining_ != 0U) return;
      math_shift_ = static_cast<uint32_t>(data) << 16U;
      math_cycles_remaining_ = 16;
      math_dividing_ = true;
      return;
    default: break;
  }
  if (reg == kMemSelOffset) {
    const bool was_fast = (memsel_ & 0x01U) != 0U;
    memsel_ = data;
    const bool now_fast = (memsel_ & 0x01U) != 0U;
    // Re-map the LoROM fast-bank pages only when the FASTROM bit actually
    // flipped. ROMs commonly re-poke $420D with the same value; avoid
    // reshuffling 126 banks * 128 pages of page-table entries on no-op writes.
    if (was_fast != now_fast) {
      snes_->cartridge->OnMemSelChanged(*snes_->system_bus, now_fast);
    }
    return;
  }
  if (reg == kNmiTimenOffset) {
    snes_->joypad->CatchUpTo(current_time);
    const uint8_t prev = nmitimen_;
    nmitimen_ = data;
    // NMI-enable transitions trigger the two NMITIMEN.7 quirks (0→1
    // transparency while /NMI is asserted → immediate NMI; 1→0 cancels any
    // pending NMI). The CPU owns the flip-flop and runs the transition
    // logic, since it's the one with the edge-tracker state.
    if (((prev ^ data) & kNmiTimenNmiEnableMask) != 0U) {
      snes_->cpu->OnNmiTimenChanged(prev, data, current_time);
    }
    // H/V-IRQ mode transitions: 5:4 = 00 clears any pending latch (per
    // fullsnes "writing $4200 with bits 5/4=0 cancels the IRQ"), and
    // re-arming a different mode reschedules from the current cycle.
    const uint8_t prev_mode = static_cast<uint8_t>(prev & kNmiTimenIrqModeMask);
    const uint8_t new_mode = static_cast<uint8_t>(data & kNmiTimenIrqModeMask);
    if (prev_mode != new_mode) {
      if (new_mode == 0U) {
        // Cancellation: drop the latch and the pending scheduler signal.
        timeup_latch_ = false;
        scheduled_match_time_ = kNoMatch;
      } else {
        RescheduleIrqMatchFrom(current_time);
      }
    }
    return;
  }
  if (reg == kWrioOffset) {
    const uint8_t prev = wrio_;
    wrio_ = data;
    if ((prev & kWrioHvLatchMask) != 0U && (data & kWrioHvLatchMask) == 0U) {
      snes_->ppu->LatchHvCounters(current_time);
    }
    return;
  }
  if (reg == kHTimeLOffset || reg == kHTimeHOffset || reg == kVTimeLOffset || reg == kVTimeHOffset) {
    if (reg == kHTimeLOffset) {
      htime_ = static_cast<uint16_t>((htime_ & 0x0100U) | data);
    } else if (reg == kHTimeHOffset) {
      const uint16_t high_bit = static_cast<uint16_t>((data & 0x01U) << 8U);
      htime_ = static_cast<uint16_t>((htime_ & 0x00FFU) | high_bit);
    } else if (reg == kVTimeLOffset) {
      vtime_ = static_cast<uint16_t>((vtime_ & 0x0100U) | data);
    } else {
      const uint16_t high_bit = static_cast<uint16_t>((data & 0x01U) << 8U);
      vtime_ = static_cast<uint16_t>((vtime_ & 0x00FFU) | high_bit);
    }
    // Re-arming on every write — even when the IRQ mode is 00 the cost is
    // tiny (early-out inside the helper). Updating mid-frame causes the
    // already-queued event to be replaced by one at the new target.
    if ((nmitimen_ & kNmiTimenIrqModeMask) != 0U) {
      RescheduleIrqMatchFrom(current_time);
    }
    return;
  }
  if (reg == kMdmaEnOffset) {
    if (data != 0U) {
      const TimeMasterT end_time = snes_->dma->Trigger(data, current_time);
      // Stall the CPU: bump master time and the CPU's local-time mirror so the
      // next bus access sees the post-DMA cycle. Real hardware halts the 65816
      // for the DMA duration; this models the same effect inline.
      snes_->SetMasterTime(end_time);
      snes_->cpu->SetLocalTime(end_time);
    }
    return;
  }
  if (reg == kHdmaEnOffset) {
    // DmaController samples this at frame init and on every active line.
    hdmaen_ = data;
    return;
  }
  if (reg == kJoySer0Offset) {
    snes_->joypad->CatchUpTo(current_time);
    // $4016 write — bit 0 is the manual-serial strobe for both controller
    // ports. Bits 7-1 are programmable I/O pins on the controller connector;
    // ignored here because we don't model the I/O port.
    snes_->joypad->WriteJoySer0(data);
    return;
  }
  // Stub: writes to other registers are accepted silently so ROMs can poke
  // them without the bus rejecting the transaction.
}

std::optional<uint8_t> CpuMmio::HandleDebugRead(uint32_t offset) const {
  switch (offset & 0xFFFFU) {
    case kWrMpyAOffset: return multiplicand_;
    case kWrDivLOffset: return static_cast<uint8_t>(dividend_);
    case kWrDivHOffset: return static_cast<uint8_t>(dividend_ >> 8U);
    case kRdDivLOffset: return static_cast<uint8_t>(quotient_);
    case kRdDivHOffset: return static_cast<uint8_t>(quotient_ >> 8U);
    case kRdMpyLOffset: return static_cast<uint8_t>(product_remainder_);
    case kRdMpyHOffset: return static_cast<uint8_t>(product_remainder_ >> 8U);
    case kMemSelOffset: return memsel_;
    case kNmiTimenOffset:
      // $4200 is write-only on real hardware; expose the shadow for the debugger.
      return nmitimen_;
    case kWrioOffset: return wrio_;
    case kRdioOffset: return wrio_;
    case kHTimeLOffset: return static_cast<uint8_t>(htime_ & 0xFFU);
    case kHTimeHOffset: return static_cast<uint8_t>((htime_ >> 8U) & 0x01U);
    case kVTimeLOffset: return static_cast<uint8_t>(vtime_ & 0xFFU);
    case kVTimeHOffset: return static_cast<uint8_t>((vtime_ >> 8U) & 0x01U);
    // Every other offset in CpuMmio's owned pages ($40-$43) is either
    // write-only, unimplemented, or open-bus at the bus level (e.g. the
    // $4016/$4017 serial ports and the $4218-$421F auto-joypad block, which the
    // runtime ReadRegister path serves). A debugger inspecting a *mapped*
    // address should see open-bus rather than a "refused" failure, so return 0
    // instead of nullopt. (This is the out-of-band debug path; emulation-time
    // open-bus accuracy is handled by ReadRegister.)
    default: return 0;
  }
}

bool CpuMmio::HandleDebugWrite(uint32_t offset, uint8_t data) {
  const uint32_t reg = offset & 0xFFFFU;
  if (reg == kMemSelOffset || reg == kNmiTimenOffset || reg == kWrioOffset || reg == kHTimeLOffset ||
      reg == kHTimeHOffset || reg == kVTimeLOffset || reg == kVTimeHOffset ||
      (reg >= kWrMpyAOffset && reg <= kWrDivBOffset)) {
    // Debug writes are out-of-band. This path uses time zero; NMI transitions,
    // H/V latching, and IRQ scheduling inside WriteRegister consume that time.
    // Other devices provide their own HandleDebugWrite overrides.
    WriteRegister(reg, data, 0);
  }
  return true;
}

void CpuMmio::StepMath() {
  --math_cycles_remaining_;
  if (math_dividing_) {
    quotient_ = static_cast<uint16_t>(static_cast<uint32_t>(quotient_) << 1U);
    math_shift_ >>= 1U;
    if (product_remainder_ >= math_shift_) {
      product_remainder_ = static_cast<uint16_t>(product_remainder_ - math_shift_);
      quotient_ = static_cast<uint16_t>(quotient_ | 1U);
    }
  } else {
    if ((quotient_ & 1U) != 0U) {
      product_remainder_ = static_cast<uint16_t>(product_remainder_ + math_shift_);
    }
    quotient_ >>= 1U;
    math_shift_ <<= 1U;
  }
}

void CpuMmio::HandleIrqMatch(TimeMasterT t) {
  // Fence-fired at the master cycle a programmed (H, V) match landed on.
  // MachineSync has already advanced every device to t, so it's safe to
  // latch + re-arm without worrying about stale PPU state.
  scheduled_match_time_ = kNoMatch;
  if ((nmitimen_ & kNmiTimenIrqModeMask) == 0U) {
    return;  // mode was cleared between scheduling and firing.
  }
  timeup_latch_ = true;
  // Fence-fired post-MachineSync: the PPU is already caught up to t, so the
  // projection is a zero-length walk reading the live counters.
  events::EmitWithHv(
      snes_->GetEmuEventSink(), t, [&] { return snes_->ppu->ProjectHvAt(t); }, EmuEventKind::kIrqAsserted, htime_,
      vtime_);
  RescheduleIrqMatchFrom(t);
}

namespace {

// Compute the next master cycle >= `now` at which the configured trigger mode
// fires. `now` is the master cycle the caller is asking from. Returns
// CpuMmio::kNoMatch when no match is reachable (e.g., VTIME out of range).
//
// NMITIMEN bits 5:4: 01 = H only, 10 = V only, 11 = both.
constexpr TimeMasterT kMatchNoMatch = static_cast<TimeMasterT>(-1);

TimeMasterT ComputeNextMatch(uint8_t irq_mode, uint16_t htime, uint16_t vtime, TimeMasterT now, const Ppu& ppu) {
  // Derive the frame origin from the PPU's current cursor, then walk forward
  // to a match strictly after `now`. Ppu::LineCycles preserves the alternating
  // NTSC short-line cadence; we do not approximate every frame as 262×1364.
  const bool h_enabled = (irq_mode & CpuMmio::kNmiTimenHIrqEnableMask) != 0U;
  const bool v_enabled = (irq_mode & CpuMmio::kNmiTimenVIrqEnableMask) != 0U;
  const uint32_t target_h = h_enabled ? static_cast<uint32_t>(htime) : 0U;

  // VTIME out-of-range when V-mode is engaged: no match this frame, but the V
  // counter wraps each frame so the next frame will still skip. Treat as "no
  // match" — game programmer error.
  if (v_enabled && vtime >= sppu::regs::kLinesPerFrameNtsc) {
    return kMatchNoMatch;
  }
  // HTIME out-of-range similarly.
  if (h_enabled && target_h >= sppu::regs::kDotsPerLine) {
    return kMatchNoMatch;
  }

  Ppu::Cursor cursor = ppu.GetCursor();
  // Frame origin = master cycle at which (h=0, v=0) of the cursor's frame
  // entered. Cursor's local_time is the most recently caught-up master cycle;
  // subtract the cycles into the frame so we land on the frame boundary.
  TimeMasterT frame_origin = cursor.local_time;
  {
    // Subtract the master cycles inside the current frame so far.
    TimeMasterT inside = 0;
    for (uint32_t v = 0; v < cursor.v; ++v) {
      inside += Ppu::LineCycles(v, cursor.field);
    }
    for (uint32_t h = 0; h < cursor.h; ++h) {
      inside += Ppu::DotCost(h, cursor.v, cursor.field);
    }
    frame_origin -= inside;
  }
  // When the bus write happens before any PPU catch-up, GetCursor() may report
  // (h=0, v=0) at master_time=0 — i.e., frame_origin = 0 and cursor.field =
  // false. Either way `frame_origin` is the absolute master cycle of the
  // frame the cursor sits inside.

  bool field = cursor.field;
  // V-only mode means "match at (h=0, V=VTIME) of every frame"; H-only mode
  // means "match at (H=HTIME, every V)". Both means "(H, V) once per frame".
  if (h_enabled && !v_enabled) {
    // H-only: walk forward scanline-by-scanline.
    uint32_t v = cursor.v;
    while (true) {
      const TimeMasterT cand = Ppu::MasterCycleAt(target_h, v, frame_origin, field);
      if (cand > now) {
        return cand;
      }
      ++v;
      if (v >= sppu::regs::kLinesPerFrameNtsc) {
        // Compute full frame length and roll over.
        TimeMasterT frame_len = 0;
        for (uint32_t vv = 0; vv < sppu::regs::kLinesPerFrameNtsc; ++vv) {
          frame_len += Ppu::LineCycles(vv, field);
        }
        // Reset frame_origin by adding frame length; PPU's actual frame origin
        // is independent but the cursor walks linearly.
        frame_origin = Ppu::MasterCycleAt(0U, 0U, frame_origin, field) + frame_len;
        field = !field;
        v = 0;
      }
    }
  }

  // V-only (mode 10) or both (mode 11): match once per frame at (target_h,
  // target_v). For mode 10, target_h is 0 (start of line). For mode 11, both
  // h_enabled and v_enabled are true. Walk frames forward.
  while (true) {
    const TimeMasterT cand = Ppu::MasterCycleAt(target_h, vtime, frame_origin, field);
    if (cand > now) {
      return cand;
    }
    // Roll to next frame.
    TimeMasterT frame_len = 0;
    for (uint32_t vv = 0; vv < sppu::regs::kLinesPerFrameNtsc; ++vv) {
      frame_len += Ppu::LineCycles(vv, field);
    }
    frame_origin += frame_len;
    field = !field;
  }
}

}  // namespace

void CpuMmio::RescheduleIrqMatchFrom(TimeMasterT now) {
  const uint8_t mode = static_cast<uint8_t>(nmitimen_ & kNmiTimenIrqModeMask);
  if (mode == 0U) {
    scheduled_match_time_ = kNoMatch;
    return;
  }
  const TimeMasterT t = ComputeNextMatch(mode, htime_, vtime_, now, *snes_->ppu);
  if (t == kMatchNoMatch) {
    scheduled_match_time_ = kNoMatch;
    return;
  }
  scheduled_match_time_ = t;
  // Note: a previously scheduled kHIrqMatch handler may still fire at its old
  // time; HandleIrqMatch compares against scheduled_match_time_ and treats a
  // mismatch as stale (the queue has no cancel API). The handler captures the
  // expected time so re-scheduling correctly supersedes the prior event.
  const TimeMasterT expected = scheduled_match_time_;
  snes_->scheduler->ScheduleSignal(t, SignalKind::kHIrqMatch, [this, expected](TimeMasterT fire_time) {
    // Drop stale events: a write to the timer regs after we were
    // scheduled supersedes us.
    if (scheduled_match_time_ != expected) return;
    HandleIrqMatch(fire_time);
  });
}

}  // namespace pupsnes
