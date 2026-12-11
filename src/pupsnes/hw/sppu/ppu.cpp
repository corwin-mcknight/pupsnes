#include "pupsnes/hw/sppu/ppu.h"

#include <algorithm>
#include <memory>
#include <utility>

#include "pupsnes/core/emu_event.h"
#include "pupsnes/core/scheduler.h"
#include "pupsnes/core/signal_event.h"
#include "pupsnes/core/snes.h"
#include "pupsnes/hw/5a22/cpu_mmio.h"
#include "pupsnes/hw/apu/apu.h"
#include "pupsnes/hw/input/joypad.h"
#include "pupsnes/memory/systembus.h"
#include "pupsnes/memory/wram.h"

namespace pupsnes {

namespace {

// Resolve floating bits on the chip's own bus before driving the full byte
// onto the CPU bus. See docs/ppu-open-bus.md for the register map.
MmioReadResult ReadPpuBus(uint8_t& latch, uint8_t value, uint8_t driven = 0xFFU) {
  latch = static_cast<uint8_t>((value & driven) | (latch & static_cast<uint8_t>(~driven)));
  return {latch, 0xFFU};
}

// Pack two VRAM bytes (low, high) into a 16-bit word for the prefetch buffer.
constexpr uint16_t PackWord(uint8_t lo, uint8_t hi) {
  return static_cast<uint16_t>(static_cast<uint16_t>(lo) | (static_cast<uint16_t>(hi) << 8));
}

// Wrap an OAM byte address into its physical slot. OAM is 544 bytes: 512
// low-table + 32 high-table starting at $200. Byte addresses in $220-$3FF
// mirror back into the 32-byte high table.
constexpr uint16_t OamByteSlot(uint16_t byte_addr) {
  const uint16_t addr = byte_addr & 0x3FFU;
  if (addr < 0x200U) {
    return addr;
  }
  return static_cast<uint16_t>(0x200U | (addr & 0x1FU));
}

// 5-bit BGR555 channels.
struct Bgr5 {
  uint8_t r;
  uint8_t g;
  uint8_t b;
};
constexpr Bgr5 UnpackBgr555(uint16_t bgr) {
  return {static_cast<uint8_t>(bgr & 0x1FU), static_cast<uint8_t>((bgr >> 5U) & 0x1FU),
          static_cast<uint8_t>((bgr >> 10U) & 0x1FU)};
}
constexpr uint16_t PackBgr555(uint8_t r, uint8_t g, uint8_t b) {
  return static_cast<uint16_t>(r | (static_cast<uint16_t>(g) << 5U) | (static_cast<uint16_t>(b) << 10U));
}

// Expand one bitplane into eight 4-bit pixel lanes. OR-ing planes shifted
// by 0..3 decodes an entire tile row without repeating bit extraction for
// each pixel. Numeric shifts make this independent of host byte order.
constexpr auto kExpandedPlane = [] {
  std::array<uint32_t, 256> table{};
  for (uint32_t value = 0; value < table.size(); ++value) {
    for (uint32_t x = 0; x < 8; ++x) {
      table[value] |= ((value >> (7U - x)) & 1U) << (x * 4U);
    }
  }
  return table;
}();

}  // namespace

Ppu::Ppu(SNES& snes)
    : Device(snes),
      vram_(std::make_unique<std::array<uint8_t, sppu::regs::kVramSize>>()),
      oam_(std::make_unique<std::array<uint8_t, sppu::regs::kOamSize>>()),
      cgram_(std::make_unique<std::array<uint16_t, sppu::regs::kCgramWords>>()),
      front_buffer_(std::make_unique<std::array<uint16_t, sppu::regs::kFrameBufferPixels>>()),
      back_buffer_(std::make_unique<std::array<uint16_t, sppu::regs::kFrameBufferPixels>>()),
      drawn_mask_(std::make_unique<std::array<uint8_t, (sppu::regs::kFrameBufferPixels + 7U) / 8U>>()),
      pending_writes_(std::make_unique<std::array<PpuPokeLogEntry, kPendingWriteLogSize>>()) {}

void Ppu::MapSystemBus(SystemBus& bus) {
  // Page $21 covers the B-bus PPU window ($2100-$21FF). The PPU owns the
  // whole page — offsets $2100-$213F dispatch to PPU registers, and
  // $2140-$217F forward to the APU, which catches up its independent clock.
  // $2180-$2183 forward to WRAM; $2184-$21FF remain open-bus / dropped writes.
  //
  // Real hardware bills 6 master cycles for the $2000-$3FFF B-bus register
  // block (the "fast" bus class), so each access to this page costs 6.
  constexpr uint8_t kPpuMmioAccessCycles = 6;
  for (uint8_t bank_base : {uint8_t{0x00U}, uint8_t{0x80U}}) {
    for (uint8_t bank_offset = 0; bank_offset < 0x40U; ++bank_offset) {
      const uint8_t bank = static_cast<uint8_t>(bank_base + bank_offset);
      bus.MapPage({bank, 0x21U, GetDeviceId(), 0x2100U, PageDeviceKind::kSameClockMmio, kPpuMmioAccessCycles, nullptr,
                   nullptr});
    }
  }
}

void Ppu::Reset() {
  shadow_.fill(0);
  // Deterministic emulator reset value; hardware power-on charge is unspecified.
  ppu1_read_latch_ = 0;
  ppu2_read_latch_ = 0;
  // INIDISP power-on: forced blank set, brightness 0. ROMs disable forced
  // blank and ramp brightness in their init code.
  forced_blank_ = true;
  brightness_ = 0;
  inidisp_window_open_ = false;
  inidisp_window_glitch_ = 0;
  requested_interlace_ = interlace_ = front_interlace_ = false;
  obj_interlace_ = false;
  overscan_ = false;

  bg_mode_ = 0;
  bg3_priority_ = false;
  bg_tile_16x16_.fill(false);
  bg_tilemap_word_base_.fill(0);
  bg_tilemap_layout_.fill(0);
  bg_char_word_base_.fill(0);
  bg_hofs_.fill(0);
  bg_vofs_.fill(0);
  bg_scroll_prev_ = 0;
  mosaic_size_ = 1;
  mosaic_vertical_size_ = 1;
  mosaic_vertical_index_ = 0;
  mosaic_enabled_ = 0;
  main_screen_layers_ = 0;
  sub_screen_layers_ = 0;
  window_select_.fill(0);
  window_bounds_.fill(0);
  window_logic_.fill(0);
  window_region_masks_.fill(0);
  main_window_layers_ = 0;
  sub_window_layers_ = 0;
  cgwsel_ = 0;
  cgadsub_ = 0;
  coldata_r_ = 0;
  coldata_g_ = 0;
  coldata_b_ = 0;

  obj_size_select_ = 0;
  obj_region0_word_ = 0;
  obj_region1_word_ = 0;

  cgadd_ = 0;
  cgram_write_latch_data_ = 0;
  cgram_high_ = false;
  cgram_render_address_ = 0;
  cgram_previous_address_ = 0;

  vmadd_ = 0;
  vmain_ = 0;
  vram_prefetch_ = 0;

  oam_byte_addr_ = 0;
  oam_byte_addr_reload_ = 0;
  oam_priority_rotation_ = false;
  oam_write_latch_ = 0;

  h_ = 0;
  v_ = 0;
  field_ = false;

  pending_writes_count_ = 0;
  pending_writes_cursor_ = 0;
  partial_dot_cycles_ = 0;
  partial_sample_.reset();

  obj_pixel_lines_ = {};
  obj_fetched_tiles_ = {};
  obj_fetched_count_ = {};
  obj_output_ = obj_pixel_lines_[0].data();
  obj_output_ready_ = false;
  obj_selected_ = {};
  obj_next_dot_ = 0;
  obj_sync_dot_ = 0;
  obj_first_ = 0;
  obj_last_fetch_ = 0;
  obj_selected_count_ = 0;
  obj_fetch_remaining_ = 0;
  obj_fetch_column_ = 0;
  obj_tile_count_ = 0;
  obj_position_ = {};
  obj_fetch_position_valid_ = false;
  obj_tile_fetch_ = {};
  obj_range_over_ = false;
  obj_time_over_ = false;

  // Per-BG row cache: -1 sentinel + dirty=true forces a refetch.
  for (auto& c : bg_row_cache_) c = {};
  bg_row_dirty_.fill(true);

  vblank_nmi_flag_ = false;

  // Documented cold-boot values. Reset() currently represents a power cycle;
  // split cold/soft/deterministic reset policies before changing that model.
  ophct_ = 0x01FFU;
  opvct_ = 0x01FFU;
  ophct_read_high_ = false;
  opvct_read_high_ = false;
  hv_latch_flag_ = false;

  m7a_ = 0xFFFFU;
  m7b_ = 0xFFFFU;
  m7c_ = 0xFFFFU;
  m7d_ = 0xFFFFU;
  m7x_ = 0xFFFFU;
  m7y_ = 0xFFFFU;
  m7hofs_ = 0;
  m7vofs_ = 0;
  m7sel_ = 0;
  m7_extbg_ = false;
  m7_old_ = 0xFFU;
  m7_product_ = 0x000001U;

  vram_->fill(0);
  oam_->fill(0);
  cgram_->fill(0);
  front_hires_ = back_hires_ = false;
  front_buffer_->fill(0);
  back_buffer_->fill(0);
  drawn_mask_->fill(0);

  // Schedule the first frame-end signal. CatchUpTo drives all dot emission;
  // the signal fires when the frame boundary arrives so OnFrameEndSignal can
  // chain the next frame's signal.
  snes_->scheduler->ScheduleSignal(NextFramePeriod(), SignalKind::kFrameEnd,
                                   [this](TimeMasterT t) { OnFrameEndSignal(t); });
  // VBlank-NMI boundary: the CPU's NMI flip-flop is edge-triggered on the
  // /NMI line's falling edge, which lands when V transitions onto the
  // VBlank entry line (225 normally, 240 with SETINI overscan — SETINI
  // starts clear at reset so V=225). Scheduling this as a scheduler signal
  // gives a sync fence: the CPU cannot run past the assertion cycle in a
  // single tick budget, which is the only way to guarantee it can't
  // "time-travel over" an NMI that real hardware would have delivered.
  const TimeMasterT nmi_boundary_mcyc = static_cast<TimeMasterT>(VblankStartLine()) * sppu::regs::kNormalLineCycles;
  snes_->scheduler->ScheduleSignal(nmi_boundary_mcyc, SignalKind::kVblankNmiBoundary,
                                   [this](TimeMasterT t) { OnVblankNmiBoundarySignal(t); });
}

void Ppu::CatchUpTo(TimeMasterT target) {
  if (target <= local_time_) {
    return;  // idempotent
  }
  while (local_time_ < target) {
    const TimeMasterDeltaT dot_cost = DotCost(h_, v_, field_ && !interlace_);
    const TimeMasterDeltaT remaining_dot = dot_cost - partial_dot_cycles_;
    const TimeMasterDeltaT available = target - local_time_;

    if (available < remaining_dot) {
      // Target lands mid-dot. Bank the partial progress without emitting yet.
      partial_dot_cycles_ += available;
      local_time_ += available;
      return;
    }

    const DotColors colors = partial_sample_ ? partial_sample_->colors : SampleDot();
    partial_sample_.reset();
    const uint32_t idx = FramebufferIndexFor(h_, v_);
    (*back_buffer_)[idx] = colors.main;
    (*even_buffer_)[idx] = colors.even;
    if (idx < sppu::regs::kFrameBufferPixels) {
      (*drawn_mask_)[idx >> 3U] |= static_cast<uint8_t>(1U << (idx & 7U));
    }

    // Advance local time before stepping H/V so AdvanceHv observes the dot's
    // end cycle — the architectural time of the V transition (used to stamp
    // the NMI-assert event). AdvanceHv itself never reads local_time_ for
    // emulation decisions, so the swap is behavior-neutral otherwise.
    local_time_ += remaining_dot;
    partial_dot_cycles_ = 0;
    AdvanceHv();

    if (h_ == 0 && v_ == 0) {
      // Frame boundary: swap buffers, fire frontend callback, toggle field,
      // clear drawn mask for the new frame.
      OnEndOfFrame();
      field_ = !field_;
      // Latch the next field as a unit so the scheduled frame and VBlank
      // fences agree with the counter and the completed image.
      if (interlace_ != requested_interlace_) {
        interlace_ = requested_interlace_;
        snes_->GetCpuMmio().OnFieldTimingChange(local_time_);
      }
      drawn_mask_->fill(0);
    }
  }
}

EmuEventHv Ppu::ProjectHvAt(TimeMasterT t) const {
  uint32_t h = h_;
  uint32_t v = v_;
  bool field = field_;
  bool interlace = interlace_;
  // Anchor at the in-progress dot's start cycle, mirroring CatchUpTo.
  TimeMasterT dot_start = local_time_ - static_cast<TimeMasterT>(partial_dot_cycles_);
  // Finish the current line dot by dot, then skip whole lines, then walk the
  // final partial line — bounded by ~2 line walks + one line skip per frame.
  while (true) {
    if (h == 0) {
      // At a line boundary: skip whole lines while `t` lies past them.
      while (true) {
        const auto line_cycles = static_cast<TimeMasterT>(LineCycles(v, field && !interlace));
        if (t < dot_start + line_cycles) {
          break;
        }
        dot_start += line_cycles;
        ++v;
        if (v >= FieldLines(field, interlace)) {
          v = 0;
          field = !field;  // Matches the frame-wrap toggle in CatchUpTo.
          interlace = requested_interlace_;
        }
      }
    }
    const auto dot_cycles = static_cast<TimeMasterT>(DotCost(h, v, field && !interlace));
    if (t < dot_start + dot_cycles) {
      break;
    }
    dot_start += dot_cycles;
    ++h;
    if (h >= sppu::regs::kDotsPerLine) {
      h = 0;
      ++v;
      if (v >= FieldLines(field, interlace)) {
        v = 0;
        field = !field;
        interlace = requested_interlace_;
      }
    }
  }
  return {static_cast<uint16_t>(v), static_cast<uint16_t>(h)};
}

bool Ppu::QueryAndClearVblankNmiFlag(TimeMasterT current_time) {
  CatchUpTo(current_time);
  const bool was_set = vblank_nmi_flag_;
  vblank_nmi_flag_ = false;
  return was_set;
}

bool Ppu::SampleNmiLine(TimeMasterT current_time) {
  CatchUpTo(current_time);
  return PeekNmiLine();
}

bool Ppu::PeekNmiLine() const {
  // The PPU /NMI output pin asserts for the duration of the VBlank entry line
  // (V == 225 normally, V == 240 with SETINI overscan). It releases as V
  // advances past that line. See fullsnes §PPU NMI.
  return v_ == VblankStartLine();
}

void Ppu::OnVblankNmiBoundarySignal(TimeMasterT master_time) {
  snes_->joypad->OnVblankStart(master_time);
  // The interval to the next falling edge includes this field’s blanking.
  // Only the falling edge needs a fence. The rising edge doesn't latch
  // anything new — the CPU's NMI flip-flop was already set on the falling
  // edge and persists until interrupt acknowledge or NMITIMEN.7 clear.
  // $4210's line-end latch clear is observed lazily via read-triggered
  // catch-up, so one signal per frame suffices.
  //
  // SETINI overscan mid-frame toggle is not compensated: if overscan flipped
  // between scheduling and firing, the fence is one frame out of phase with
  // the true threshold until the next AdvanceHv/reschedule realigns. The
  // CPU's lazy-pull line check still sees the real assertion whenever the
  // PPU is caught up past the new threshold, so correctness holds — only
  // the sync-granularity is coarser in that edge case.
  snes_->scheduler->ScheduleSignal(master_time + NextFramePeriod(), SignalKind::kVblankNmiBoundary,
                                   [this](TimeMasterT t) { OnVblankNmiBoundarySignal(t); });
}

PpuHvbStatus Ppu::QueryHvbStatus(TimeMasterT current_time) {
  CatchUpTo(current_time);
  // h_/v_ point at the next dot to emit after catch-up. VBlank start tracks
  // SETINI overscan live — fullsnes notes the bit can flip mid-frame; v1
  // scaffold follows the current overscan_ value rather than a per-frame
  // latch.
  const bool vblank = v_ >= VblankStartLine();
  // HBlank canonical boundary: H>=274 (fullsnes). Narrower than the
  // "outside visible window" definition by 4 dots, matching how games that
  // poll HVBJOY bit 6 expect the edge to land.
  const bool hblank = h_ >= 274U;
  return {vblank, hblank};
}

void Ppu::OnFrameEndSignal(TimeMasterT master_time) {
  // MachineSync has already called our CatchUpTo(master_time), so the frame
  // boundary (h==0, v==0) has already triggered OnEndOfFrame + buffer swap.
  // Schedule the next frame's boundary signal.
  snes_->scheduler->ScheduleSignal(master_time + NextFramePeriod(), SignalKind::kFrameEnd,
                                   [this](TimeMasterT t) { OnFrameEndSignal(t); });
}

uint8_t Ppu::CgramPortAddress(TimeMasterT cycle) const {
  // A mid-dot write can drain at the next dot start or immediately on a
  // register read. Sample the same palette address in either replay path.
  const bool previous = cycle < local_time_ - partial_dot_cycles_;
  if (h_ == 0U) return cgadd_;
  const uint32_t dot = previous ? h_ - 1U : h_;
  // ares/bsnes CGRAM arbitration spans master clocks [88,1096), a
  // narrower interval than the output raster. See docs/cgram.md.
  if (forced_blank_ || v_ == 0 || v_ >= VblankStartLine() || dot < 22U || dot >= 274U) return cgadd_;
  return (previous || partial_sample_) ? cgram_previous_address_ : cgram_render_address_;
}

MmioReadResult Ppu::ReadRegister(uint32_t offset, TimeMasterT current_time) {
  // Lazy-replay contract: any write with cycle <= current_time must be
  // visible to this read. CatchUpTo stops exactly at the requested time,
  // retaining any partial dot. Its rendering loop drains only through each
  // completed dot's start time, so writes later in that dot can remain
  // queued. Drain through the read timestamp before sampling decoded state.
  DrainBusWrites(current_time);

  const uint16_t reg = static_cast<uint16_t>(offset & 0xFFFFU);
  if (reg < sppu::regs::kBase || reg >= sppu::regs::kEnd) {
    if (reg >= Apu::kPortBase && reg < Apu::kPortEnd) {
      return snes_->apu->ReadRegister(reg, current_time);
    }
    if (reg >= WRAM::kPortBase && reg < WRAM::kPortEnd) {
      return snes_->GetWram().ReadPort(reg);
    }
    return {0x00U, 0x00U};
  }

  switch (reg) {
    case sppu::regs::kMpyL: return ReadPpuBus(ppu1_read_latch_, static_cast<uint8_t>(m7_product_ & 0xFFU));
    case sppu::regs::kMpyM: return ReadPpuBus(ppu1_read_latch_, static_cast<uint8_t>((m7_product_ >> 8U) & 0xFFU));
    case sppu::regs::kMpyH: return ReadPpuBus(ppu1_read_latch_, static_cast<uint8_t>((m7_product_ >> 16U) & 0xFFU));
    case sppu::regs::kSlhv: {
      // Dummy-read latches the current H/V counters into OPHCT/OPVCT and
      // sets the latch flag (STAT78.bit6). Per fullsnes the gating condition
      // is WRIO.bit7 being set. The read value itself is CPU open-bus.
      if (snes_->cpu_mmio->IsHvLatchEnabled()) {
        LatchHvCounters(current_time);
      }
      return {0x00U, 0x00U};
    }
    case sppu::regs::kRdOam: {
      SyncObjPipeline(h_);
      const uint8_t value = ReadOamByte(OamPortAddress());
      oam_byte_addr_ = static_cast<uint16_t>((oam_byte_addr_ + 1U) & 0x3FFU);
      return ReadPpuBus(ppu1_read_latch_, value);
    }
    case sppu::regs::kRdVramL: {
      const uint8_t value = static_cast<uint8_t>(vram_prefetch_ & 0xFFU);
      MaybeAdvanceVramReadOnPort(/*is_high_port=*/false, current_time);
      return ReadPpuBus(ppu1_read_latch_, value);
    }
    case sppu::regs::kRdVramH: {
      const uint8_t value = static_cast<uint8_t>((vram_prefetch_ >> 8) & 0xFFU);
      MaybeAdvanceVramReadOnPort(/*is_high_port=*/true, current_time);
      return ReadPpuBus(ppu1_read_latch_, value);
    }
    case sppu::regs::kRdCgram: {
      const uint16_t word = (*cgram_)[CgramPortAddress(current_time)];
      if (!cgram_high_) {
        cgram_high_ = true;
        return ReadPpuBus(ppu2_read_latch_, static_cast<uint8_t>(word & 0xFFU));
      }
      cgram_high_ = false;
      const uint8_t high_byte = static_cast<uint8_t>((word >> 8) & 0x7FU);
      cgadd_ = static_cast<uint8_t>(cgadd_ + 1U);
      return ReadPpuBus(ppu2_read_latch_, high_byte, 0x7FU);
    }
    case sppu::regs::kOphct: return ReadOpct(ophct_, ophct_read_high_);
    case sppu::regs::kOpvct: return ReadOpct(opvct_, opvct_read_high_);
    case sppu::regs::kStat77: {
      SyncObjPipeline(h_);
      // Reading does not clear overflow. Bit 4 retains PPU1 open bus, not CPU
      // open bus; bit 5 is master/slave (0). See Anomie's register document:
      // https://raw.githubusercontent.com/gilligan/snesdev/master/docs/snes_registers.txt
      const uint8_t version = GetConsoleModelInfo(snes_->GetConsoleModelLive()).ppu1_version;
      const bool range = partial_sample_ ? partial_sample_->prior_range_over : obj_range_over_;
      const bool time = partial_sample_ ? partial_sample_->prior_time_over : obj_time_over_;
      const uint8_t value = static_cast<uint8_t>(version | (range ? sppu::regs::kStat77RangeOverMask : 0U) |
                                                 (time ? sppu::regs::kStat77TimeOverMask : 0U));
      return ReadPpuBus(ppu1_read_latch_, value, 0xEFU);
    }
    case sppu::regs::kStat78: {
      // Bits 3:0 = PPU2 version, bit 4 = NTSC/PAL (0=NTSC), bit 5 is
      // open bus, bit 6 = H/V latch flag, bit 7 = interlace field toggle.
      // WRIO.7 low holds bit 6 high. Only a high-gate read acknowledges
      // the pending capture, but every read restarts both counter ports.
      uint8_t value = GetConsoleModelInfo(snes_->GetConsoleModelLive()).ppu2_version;
      if (field_) {
        value = static_cast<uint8_t>(value | sppu::regs::kStat78FieldMask);
      }
      const bool latch_enabled = snes_->cpu_mmio->IsHvLatchEnabled();
      if (!latch_enabled || hv_latch_flag_) {
        value = static_cast<uint8_t>(value | sppu::regs::kStat78LatchFlagMask);
      }
      const uint8_t driven = static_cast<uint8_t>(sppu::regs::kStat78VersionMask | sppu::regs::kStat78PalMask |
                                                  sppu::regs::kStat78FieldMask | sppu::regs::kStat78LatchFlagMask);
      ophct_read_high_ = false;
      opvct_read_high_ = false;
      if (latch_enabled) {
        hv_latch_flag_ = false;
      }
      return ReadPpuBus(ppu2_read_latch_, value, driven);
    }
    default: {
      // Only $21x4-$21x6 and $21x8-$21xA (x = 0, 1, 2) expose PPU1.
      const uint16_t port = reg & 0x0FU;
      if (reg < 0x2130U && ((port >= 4U && port <= 6U) || (port >= 8U && port <= 10U))) {
        return {ppu1_read_latch_, 0xFFU};
      }
      return {0x00U, 0x00U};
    }
  }
}

void Ppu::LatchHvCounters(TimeMasterT current_time) {
  CatchUpTo(current_time);
  ophct_ = static_cast<uint16_t>(h_ & 0x01FFU);
  opvct_ = static_cast<uint16_t>(v_ & 0x01FFU);
  hv_latch_flag_ = true;
}

void Ppu::WriteRegister(uint32_t offset, uint8_t data, TimeMasterT current_time) {
  const uint16_t reg = static_cast<uint16_t>(offset & 0xFFFFU);
  if (reg < sppu::regs::kBase || reg >= sppu::regs::kEnd) {
    if (reg >= Apu::kPortBase && reg < Apu::kPortEnd) {
      snes_->apu->WriteRegister(reg, data, current_time);
    }
    if (reg >= WRAM::kPortBase && reg < WRAM::kPortEnd) {
      snes_->GetWram().WritePort(reg, data);
    }
    return;
  }
  // Mirror the written byte into the shadow immediately so the debugger can
  // observe last-written-value without waiting for log replay. Decoded state
  // (`forced_blank_`, latches, etc.) only updates when the pending-write log
  // replays during CatchUpTo or a register read.
  shadow_[static_cast<std::size_t>(reg - sppu::regs::kBase)] = data;
  // INIDISP latches the data bus one clock early: the byte driven by the
  // preceding bus cycle is what the PPU sees first. SystemBus updates its
  // latch after WriteRegister returns, so the value read here is that byte.
  const uint8_t prior_bus_data =
      (reg == sppu::regs::kInidisp && snes_->system_bus != nullptr) ? snes_->system_bus->GetDataBusValue() : 0xFFU;
  (void)EnqueueWrite(reg, data, current_time, prior_bus_data);
}

FrameBufferView Ppu::BuildFrontView() const {
  const uint32_t logical_height = (force_overscan_draw_ || overscan_) ? 239U : 224U;
  if (front_hires_ || front_interlace_) {
    return {display_->data(), front_hires_ ? 512U : 256U, logical_height * (front_interlace_ ? 2U : 1U), 512U};
  }
  // Point at the first visible pixel (H=22, V=1) of the grid so consumers can
  // treat the view as a logical 256×(224|239) image. The full 341×313 grid
  // stays accessible via GetFrontBuffer() for overlays that need H/V-blank
  // regions.
  const std::size_t visible_origin =
      static_cast<std::size_t>(sppu::regs::kVisibleVStartNtsc) * sppu::regs::kFrameBufferWidth +
      static_cast<std::size_t>(sppu::regs::kVisibleHStart);
  return {front_buffer_->data() + visible_origin, sppu::regs::kLogicalWidth, logical_height,
          sppu::regs::kFrameBufferWidth};
}

bool Ppu::EnqueueWrite(uint16_t offset, uint8_t data, TimeMasterT cycle, uint8_t prior_bus_data) {
  if (pending_writes_count_ >= kPendingWriteLogSize) {
    // Replay completed dots at their own beam positions. Only writes through
    // the current dot's start can be applied without changing its pixel.
    CatchUpTo(cycle);
    DrainPendingWritesUpTo(local_time_ - partial_dot_cycles_);
    if (pending_writes_cursor_ != 0) {
      auto first = pending_writes_->begin();
      std::move(first + pending_writes_cursor_, first + pending_writes_count_, first);
      pending_writes_count_ -= pending_writes_cursor_;
      pending_writes_cursor_ = 0;
    } else if (pending_writes_count_ == kPendingWriteLogSize) {
      // Synthetic callers can enqueue a full log within one partial dot.
      DrainBusWrites(cycle);
    }
  }
  (*pending_writes_)[pending_writes_count_++] = {cycle, offset, data, prior_bus_data};
  return true;
}

void Ppu::DrainPendingWritesUpTo(TimeMasterT cutoff) {
  // Entries are appended monotonically by bus time, so we can scan forward
  // from the cursor and stop at the first entry past the cutoff. Once the
  // cursor reaches the tail, reset both indices so the next enqueue starts
  // at the beginning of the array.
  while (pending_writes_cursor_ < pending_writes_count_) {
    const PpuPokeLogEntry& entry = (*pending_writes_)[pending_writes_cursor_];
    if (entry.cycle > cutoff) {
      break;
    }
    ReplayWrite(entry.offset, entry.data, entry.cycle, entry.prior_bus_data);
    ++pending_writes_cursor_;
  }
  if (pending_writes_cursor_ == pending_writes_count_) {
    pending_writes_cursor_ = 0;
    pending_writes_count_ = 0;
  }
}

void Ppu::AdvanceHv() {
  ++h_;
  if (h_ >= sppu::regs::kDotsPerLine) {
    h_ = 0;
    ++v_;
    // Start next-line OBJ preparation and invalidate the BG row caches.
    obj_next_dot_ = 0;
    obj_sync_dot_ = 0;
    for (auto& c : bg_row_cache_) c.key = -1;
    if (v_ >= FieldLines(field_, interlace_)) {
      v_ = 0;
      obj_range_over_ = false;
      obj_time_over_ = false;
    }
    AdvanceMosaicVerticalCounter();
    // Drive the VBlank NMI latch off live scanline transitions. Arm it the
    // instant V steps onto the first VBlank line; clear it at the frame-start
    // wrap so a subsequent VBlank can re-arm. Real hardware fires a pulse
    // from the NMI line at this boundary; we only need the latch until CPU
    // interrupt delivery lands.
    if (v_ == VblankStartLine()) {
      if (!forced_blank_) oam_byte_addr_ = oam_byte_addr_reload_;
      vblank_nmi_flag_ = true;
      events::Emit(snes_->GetEmuEventSink(), local_time_, CursorHv(), EmuEventKind::kNmiAsserted, v_);
    } else if (v_ == 0) {
      vblank_nmi_flag_ = false;
    }
  }
}

namespace {

// Priority ladder for one BG mode. Each Slot is either an OBJ slot at a
// specific OBJ priority (0..3), or a BG slot for (bg index, BG priority bit).
struct Slot {
  bool is_obj;
  uint8_t bg;
  uint8_t priority;
};

// Mode 0 priority (highest first): BG palette regions stagger by 32 entries.
constexpr std::array<Slot, 12> kOrderMode0 = {{
    {true, 0U, 3U},
    {false, 0U, 1U},
    {false, 1U, 1U},
    {true, 0U, 2U},
    {false, 0U, 0U},
    {false, 1U, 0U},
    {true, 0U, 1U},
    {false, 2U, 1U},
    {false, 3U, 1U},
    {true, 0U, 0U},
    {false, 2U, 0U},
    {false, 3U, 0U},
}};

// Mode 1, BGMODE.3 clear — BG3 priority "normal".
constexpr std::array<Slot, 10> kOrderMode1Normal = {{
    {true, 0U, 3U},
    {false, 0U, 1U},
    {false, 1U, 1U},
    {true, 0U, 2U},
    {false, 0U, 0U},
    {false, 1U, 0U},
    {true, 0U, 1U},
    {false, 2U, 1U},
    {true, 0U, 0U},
    {false, 2U, 0U},
}};

// Mode 1, BGMODE.3 set — BG3 priority-1 tiles climb above BG1/BG2.
constexpr std::array<Slot, 10> kOrderMode1Bg3High = {{
    {false, 2U, 1U},
    {true, 0U, 3U},
    {false, 0U, 1U},
    {false, 1U, 1U},
    {true, 0U, 2U},
    {false, 0U, 0U},
    {false, 1U, 0U},
    {true, 0U, 1U},
    {true, 0U, 0U},
    {false, 2U, 0U},
}};

// Modes 2/3/4 priority: OBJ3, BG1.1, OBJ2, BG2.1, OBJ1, BG1.0, OBJ0, BG2.0.
constexpr std::array<Slot, 8> kOrderMode234 = {{
    {true, 0U, 3U},
    {false, 0U, 1U},
    {true, 0U, 2U},
    {false, 1U, 1U},
    {true, 0U, 1U},
    {false, 0U, 0U},
    {true, 0U, 0U},
    {false, 1U, 0U},
}};

struct RankedBg {
  uint8_t bg = 0;
  uint8_t mask = 0;
  uint8_t bpp = 0;
  uint8_t cgram_base = 0;
  uint8_t low_rank = 0;
  uint8_t high_rank = 0;
  uint8_t max_rank = 0;
};

struct BgFormat {
  uint8_t bpp = 0;
  uint8_t cgram_base = 0;
};

struct PriorityPlan {
  std::array<RankedBg, sppu::regs::kBgCount> backgrounds{};
  std::array<uint8_t, 4> obj_ranks{};
  uint8_t count = 0;
};

// Compile the existing highest-first ladders into one candidate per BG.
// Rank zero is backdrop. First occurrence orders BGs by their maximum
// possible rank; candidates that cannot beat either winner need no fetch.
template <std::size_t N>
consteval PriorityPlan BuildPriorityPlan(const std::array<Slot, N>& order,
                                         const std::array<BgFormat, sppu::regs::kBgCount>& formats) {
  PriorityPlan plan;
  for (std::size_t i = 0; i < N; ++i) {
    const Slot slot = order[i];
    const uint8_t rank = static_cast<uint8_t>(N - i);
    if (slot.is_obj) {
      plan.obj_ranks[slot.priority] = rank;
      continue;
    }
    uint8_t entry = 0;
    while (entry < plan.count && plan.backgrounds[entry].bg != slot.bg) ++entry;
    if (entry == plan.count) {
      ++plan.count;
      plan.backgrounds[entry] = {
          slot.bg, static_cast<uint8_t>(1U << slot.bg), formats[slot.bg].bpp, formats[slot.bg].cgram_base, 0U, 0U,
          rank};
    }
    if (slot.priority != 0U) {
      plan.backgrounds[entry].high_rank = rank;
    } else {
      plan.backgrounds[entry].low_rank = rank;
    }
  }
  return plan;
}

constexpr std::array<BgFormat, sppu::regs::kBgCount> kFormatsMode0 = {{
    {2U, 0U},
    {2U, 32U},
    {2U, 64U},
    {2U, 96U},
}};
constexpr std::array<BgFormat, sppu::regs::kBgCount> kFormatsMode1 = {{
    {4U, 0U},
    {4U, 0U},
    {2U, 0U},
    {0U, 0U},
}};
constexpr std::array<BgFormat, sppu::regs::kBgCount> kFormatsMode2 = {{
    {4U, 0U},
    {4U, 0U},
    {0U, 0U},
    {0U, 0U},
}};
constexpr std::array<BgFormat, sppu::regs::kBgCount> kFormatsMode3 = {{
    {8U, 0U},
    {4U, 0U},
    {0U, 0U},
    {0U, 0U},
}};
constexpr std::array<BgFormat, sppu::regs::kBgCount> kFormatsMode4 = {{
    {8U, 0U},
    {2U, 0U},
    {0U, 0U},
    {0U, 0U},
}};

constexpr std::array<BgFormat, sppu::regs::kBgCount> kFormatsMode5 = {{{4U, 0U}, {2U, 0U}, {}, {}}};
constexpr std::array<Slot, 6> kOrderMode6 = {{
    {true, 0U, 3U},
    {false, 0U, 1U},
    {true, 0U, 2U},
    {true, 0U, 1U},
    {false, 0U, 0U},
    {true, 0U, 0U},
}};
constexpr PriorityPlan kPlanMode5 = BuildPriorityPlan(kOrderMode234, kFormatsMode5);
constexpr PriorityPlan kPlanMode6 = BuildPriorityPlan(kOrderMode6, kFormatsMode5);
constexpr PriorityPlan kPlanMode0 = BuildPriorityPlan(kOrderMode0, kFormatsMode0);
constexpr PriorityPlan kPlanMode1Normal = BuildPriorityPlan(kOrderMode1Normal, kFormatsMode1);
constexpr PriorityPlan kPlanMode1Bg3High = BuildPriorityPlan(kOrderMode1Bg3High, kFormatsMode1);
constexpr PriorityPlan kPlanMode2 = BuildPriorityPlan(kOrderMode234, kFormatsMode2);
constexpr PriorityPlan kPlanMode3 = BuildPriorityPlan(kOrderMode234, kFormatsMode3);
constexpr PriorityPlan kPlanMode4 = BuildPriorityPlan(kOrderMode234, kFormatsMode4);

// 5-bit per-channel saturating subtraction (0..31).
constexpr uint8_t SatSub5(uint8_t a, uint8_t b) { return static_cast<uint8_t>(a > b ? a - b : 0U); }

}  // namespace

uint8_t Ppu::FetchMode7Pixel(uint32_t screen_x, uint32_t screen_y) const {
  // Mode 7 uses the hardware scanline counter: the first visible line is 1.
  const int32_t x = static_cast<int32_t>((m7sel_ & sppu::regs::kM7SelHflipMask) != 0U ? 255U - screen_x : screen_x);
  const int32_t line = static_cast<int32_t>(screen_y + sppu::regs::kVisibleVStartNtsc);
  const int32_t y = (m7sel_ & sppu::regs::kM7SelVflipMask) != 0U ? 255 - line : line;
  const auto signed16 = [](uint16_t value) -> int32_t {
    return (value & 0x8000U) != 0U ? static_cast<int32_t>(value) - 65536 : value;
  };
  const auto signed13 = [](uint16_t value) -> int32_t {
    return static_cast<int32_t>(value & 0x0FFFU) - static_cast<int32_t>(value & 0x1000U);
  };
  const int32_t a = signed16(m7a_), b = signed16(m7b_);
  const int32_t c = signed16(m7c_), d = signed16(m7d_);
  const int32_t cx = signed13(m7x_), cy = signed13(m7y_);
  // Hardware keeps the subtraction's sign bit and low ten bits. Each
  // origin product separately drops six fractional bits before summation.
  // See ares/sfc/ppu-performance/mode7.cpp; use multiplication for signed
  // centers to avoid shifting negative operands.
  const auto clip = [](int32_t value) -> int32_t {
    const uint32_t bits = static_cast<uint32_t>(value);
    return static_cast<int32_t>(bits & 1023U) - ((bits & 0x2000U) != 0U ? 1024 : 0);
  };
  const auto truncate = [](int32_t value) -> int32_t {
    return value - static_cast<int32_t>(static_cast<uint32_t>(value) & 63U);
  };
  const int32_t hx = clip(signed13(m7hofs_) - cx);
  const int32_t vy = clip(signed13(m7vofs_) - cy);
  const int32_t origin_x = truncate(a * hx) + truncate(b * vy) + truncate(b * y) + cx * 256;
  const int32_t origin_y = truncate(c * hx) + truncate(d * vy) + truncate(d * y) + cy * 256;
  // C++20 signed right shift rounds down, as required for negative texels.
  // NOLINTNEXTLINE(bugprone-signed-bitwise)
  const int32_t pixel_x = (origin_x + a * x) >> 8;
  // NOLINTNEXTLINE(bugprone-signed-bitwise)
  const int32_t pixel_y = (origin_y + c * x) >> 8;
  const bool outside = pixel_x < 0 || pixel_x >= 1024 || pixel_y < 0 || pixel_y >= 1024;
  const uint32_t repeat = static_cast<uint32_t>(m7sel_) >> 6U;
  if (outside && repeat == 2U) return 0;

  const uint32_t u = static_cast<uint32_t>(pixel_x) & 1023U;
  const uint32_t v = static_cast<uint32_t>(pixel_y) & 1023U;
  // The fixed 128x128 tilemap occupies low VRAM bytes; 256 packed 8x8
  // character patterns occupy high bytes of the same 16K words.
  const uint32_t map_word = (v >> 3U) * 128U + (u >> 3U);
  const uint8_t tile = outside && repeat == 3U ? 0U : (*vram_)[map_word * 2U];
  const uint32_t char_word = static_cast<uint32_t>(tile) * 64U + (v & 7U) * 8U + (u & 7U);
  return (*vram_)[char_word * 2U + 1U];
}

Ppu::ResolvedScreens Ppu::ResolveMode7Screens(uint32_t screen_x, uint32_t screen_y, const ObjPixel& obj_px,
                                              uint8_t main_mask, uint8_t sub_mask) const {
  const uint8_t visible_bg_mask = static_cast<uint8_t>(main_mask | sub_mask);
  const bool bg1_needed = (visible_bg_mask & sppu::regs::kTmBg1Mask) != 0U;
  const bool bg2_needed = m7_extbg_ && (visible_bg_mask & sppu::regs::kTmBg2Mask) != 0U;
  const uint8_t bg1_pixel = bg1_needed ? FetchMode7Pixel(MosaicSourceX(0U, screen_x), MosaicSourceY(0U, screen_y)) : 0U;
  const uint8_t bg2_pixel = bg2_needed ? FetchMode7Pixel(MosaicSourceX(1U, screen_x), MosaicSourceY(1U, screen_y)) : 0U;
  const auto resolve = [&](uint8_t mask) -> ResolvedPixel {
    uint8_t rank = 0;
    uint8_t index = 0;
    uint8_t layer = 5;
    if (!obj_px.transparent && (mask & sppu::regs::kTmObjMask) != 0U) {
      constexpr std::array<uint8_t, 4> kObjRanks = {1U, 3U, 4U, 5U};
      constexpr std::array<uint8_t, 4> kExtObjRanks = {2U, 4U, 6U, 7U};
      rank = m7_extbg_ ? kExtObjRanks[obj_px.priority] : kObjRanks[obj_px.priority];
      index = obj_px.cgram_index;
      layer = 4;
    }
    const uint8_t bg1_rank = m7_extbg_ ? 3U : 2U;
    if ((mask & sppu::regs::kTmBg1Mask) != 0U && bg1_pixel != 0U && bg1_rank > rank) {
      rank = bg1_rank;
      index = bg1_pixel;
      layer = 0;
    }
    const uint8_t bg2_rank = (bg2_pixel & 0x80U) != 0U ? 5U : 1U;
    if (m7_extbg_ && (mask & sppu::regs::kTmBg2Mask) != 0U && (bg2_pixel & 0x7FU) != 0U && bg2_rank > rank) {
      index = bg2_pixel & 0x7FU;
      layer = 1;
    }
    uint16_t color = (*cgram_)[index];
    if (layer == 0U && (cgwsel_ & sppu::regs::kCgwselDirectColorMask) != 0U) {
      // BBGGGRRR -> BB000 GGG00 RRR00. EXTBG BG2 always uses CGRAM.
      color = static_cast<uint16_t>(((index & 0x07U) << 2U) | ((index & 0x38U) << 4U) | ((index & 0xC0U) << 7U));
    }
    return {color, layer, layer == 4U && (index & 0x40U) != 0U, index};
  };
  return {resolve(main_mask), resolve(sub_mask)};
}

Ppu::ResolvedScreens Ppu::ResolveScreenPixels(uint32_t screen_x, uint32_t screen_y, const ObjPixel& obj_px,
                                              uint8_t main_mask, uint8_t sub_mask) const {
  const PriorityPlan* plan = nullptr;
  if (bg_mode_ == 0U) {
    plan = &kPlanMode0;
  } else if (bg_mode_ == 1U) {
    plan = bg3_priority_ ? &kPlanMode1Bg3High : &kPlanMode1Normal;
  } else if (bg_mode_ == 2U) {
    plan = &kPlanMode2;
  } else if (bg_mode_ == 3U) {
    plan = &kPlanMode3;
  } else if (bg_mode_ == 4U) {
    plan = &kPlanMode4;
  } else if (bg_mode_ == 5U) {
    plan = &kPlanMode5;
  } else if (bg_mode_ == 6U) {
    plan = &kPlanMode6;
  } else if (bg_mode_ == 7U) {
    return ResolveMode7Screens(screen_x, screen_y, obj_px, main_mask, sub_mask);
  } else {
    return {{(*cgram_)[0], 5U, false}, {(*cgram_)[0], 5U, false}};
  }

  uint8_t main_rank = 0, sub_rank = 0;
  uint8_t main_index = 0, sub_index = 0;
  uint16_t main_color = (*cgram_)[0], sub_color = (*cgram_)[0];
  uint8_t main_layer = 5U, sub_layer = 5U;
  if (!obj_px.transparent) {
    const uint8_t rank = plan->obj_ranks[obj_px.priority];
    if ((main_mask & sppu::regs::kTmObjMask) != 0U) {
      main_rank = rank;
      main_index = obj_px.cgram_index;
      main_color = (*cgram_)[main_index];
      main_layer = 4U;
    }
    if ((sub_mask & sppu::regs::kTmObjMask) != 0U) {
      sub_rank = rank;
      sub_index = obj_px.cgram_index;
      sub_color = (*cgram_)[sub_index];
      sub_layer = 4U;
    }
  }

  const auto decode_direct_color = [](uint8_t color_index, uint8_t palette_group) -> uint16_t {
    return static_cast<uint16_t>(((color_index & 0x07U) << 2U) | ((palette_group & 0x01U) << 1U) |
                                 ((color_index & 0x38U) << 4U) | ((palette_group & 0x02U) << 5U) |
                                 ((color_index & 0xC0U) << 7U) | ((palette_group & 0x04U) << 10U));
  };

  const RankedBg* const backgrounds = plan->backgrounds.data();
  for (uint8_t i = 0; i < plan->count; ++i) {
    const RankedBg& bg = backgrounds[i];
    const bool main_possible = (main_mask & bg.mask) != 0U && bg.max_rank > main_rank;
    const bool sub_possible = (sub_mask & bg.mask) != 0U && bg.max_rank > sub_rank;
    if (!main_possible && !sub_possible) continue;
    // Register writes cannot interleave this call. Both screens share this
    // dot's BG inputs, with no resolved screen state carried into the next dot.
    const BgPixel px = FetchBgPixel(bg.bg, bg.bpp, screen_x, screen_y);
    if (px.transparent) continue;
    const uint8_t rank = px.priority ? bg.high_rank : bg.low_rank;
    const uint8_t index = static_cast<uint8_t>(px.cgram_index + bg.cgram_base);
    const bool direct_color =
        (bg_mode_ == 3U || bg_mode_ == 4U) && bg.bg == 0U && (cgwsel_ & sppu::regs::kCgwselDirectColorMask) != 0U;
    const uint16_t color = direct_color ? decode_direct_color(px.color_index, px.palette_group) : (*cgram_)[index];
    if (main_possible && rank > main_rank) {
      main_rank = rank;
      main_index = index;
      main_color = color;
      main_layer = bg.bg;
    }
    if (sub_possible && rank > sub_rank) {
      sub_rank = rank;
      sub_index = index;
      sub_color = color;
      sub_layer = bg.bg;
    }
  }
  // OBJ palette 4..7 are math-eligible; BG/backdrop never use this flag.
  return {{main_color, main_layer, main_layer == 4U && (main_index & 0x40U) != 0U, main_index},
          {sub_color, sub_layer, sub_layer == 4U && (sub_index & 0x40U) != 0U, sub_index}};
}

void Ppu::RebuildWindowLogic() {
  window_region_masks_.fill(0);
  for (uint8_t target = 0; target < 6U; ++target) {
    const uint8_t select =
        static_cast<uint8_t>((static_cast<uint32_t>(window_select_[target / 2U]) >> ((target & 1U) * 4U)) & 15U);
    const bool one_enabled = (select & 2U) != 0U;
    const bool two_enabled = (select & 8U) != 0U;
    if (!one_enabled && !two_enabled) continue;
    const uint8_t logic =
        static_cast<uint8_t>((static_cast<uint32_t>(window_logic_[target / 4U]) >> ((target & 3U) * 2U)) & 3U);
    for (uint8_t region = 0; region < 4U; ++region) {
      const bool one = ((region & 1U) != 0U) != ((select & 1U) != 0U);
      const bool two = ((region & 2U) != 0U) != ((select & 4U) != 0U);
      bool masked = one_enabled ? one : two;
      if (one_enabled && two_enabled) {
        switch (logic) {
          case 0: masked = one || two; break;
          case 1: masked = one && two; break;
          case 2: masked = one != two; break;
          default: masked = one == two; break;  // XNOR (logic is two bits).
        }
      }
      if (masked) window_region_masks_[region] |= static_cast<uint8_t>(1U << target);
    }
  }
}

uint8_t Ppu::WindowMaskAt(uint32_t screen_x) const {
  const bool one = screen_x >= window_bounds_[0] && screen_x <= window_bounds_[1];
  const bool two = screen_x >= window_bounds_[2] && screen_x <= window_bounds_[3];
  return window_region_masks_[static_cast<std::size_t>(one) | (static_cast<std::size_t>(two) << 1U)];
}

namespace {

constexpr bool ColorWindowAllows(uint8_t mode, bool inside) {
  switch (mode) {
    case 0: return true;
    case 1: return inside;
    case 2: return !inside;
    default: return false;
  }
}

}  // namespace

uint16_t Ppu::ApplyColorMath(uint16_t main_bgr, uint8_t main_layer, bool main_obj_high, const ResolvedPixel& sub,
                             bool color_window) const {
  const bool main_visible = ColorWindowAllows(cgwsel_ >> 6U, color_window);
  if (!main_visible) main_bgr = 0;
  if (!ColorWindowAllows((static_cast<uint32_t>(cgwsel_) >> 4U) & 3U, color_window)) return main_bgr;
  // Determine if the main layer at this pixel is included in CGADSUB. The
  // OBJ case adds a "palette >= 4" gate per fullsnes.
  uint8_t layer_bit = 0;
  if (main_layer < 4U) {
    layer_bit = static_cast<uint8_t>(1U << main_layer);  // BG1..BG4
  } else if (main_layer == 4U) {
    layer_bit = main_obj_high ? sppu::regs::kCgadsubObjMask : 0U;
  } else {
    layer_bit = sppu::regs::kCgadsubBackdropMask;  // backdrop
  }
  if ((cgadsub_ & layer_bit) == 0U) {
    return main_bgr;
  }

  // Build the sub-screen contribution. With CGWSEL.1 set use the resolved
  // TS pixel; if nothing renders there, the sub-screen pixel falls back to
  // the COLDATA fixed colour. CGWSEL.1 clear short-circuits to fixed.
  uint16_t sub_bgr = PackBgr555(coldata_r_, coldata_g_, coldata_b_);
  if ((cgwsel_ & sppu::regs::kCgwselSubScreenEnableMask) != 0U) {
    if (sub.layer_id != 5U) {
      sub_bgr = sub.bgr;
    }
  }

  // Clipping preserves layer eligibility but disables halving. A transparent
  // sub-screen also disables halving; explicitly selected fixed color does not.
  const bool use_sub_screen = (cgwsel_ & sppu::regs::kCgwselSubScreenEnableMask) != 0U;
  const bool halve =
      (cgadsub_ & sppu::regs::kCgadsubHalfMask) != 0U && main_visible && (!use_sub_screen || sub.layer_id != 5U);
  const bool subtract = (cgadsub_ & sppu::regs::kCgadsubSubtractMask) != 0U;
  const auto blend = [subtract, halve](uint8_t a, uint8_t b) -> uint8_t {
    // Preserve the carry for half-addition: (31 + 31) / 2 is 31, not 15.
    uint8_t value = subtract ? SatSub5(a, b) : static_cast<uint8_t>(a + b);
    if (halve) value >>= 1U;
    return std::min<uint8_t>(value, 31U);
  };
  const Bgr5 m = UnpackBgr555(main_bgr);
  const Bgr5 s = UnpackBgr555(sub_bgr);
  return PackBgr555(blend(m.r, s.r), blend(m.g, s.g), blend(m.b, s.b));
}

void Ppu::DrainBusWrites(TimeMasterT cycle) {
  DrainPendingWritesUpTo(local_time_ - partial_dot_cycles_);
  if (pending_writes_cursor_ == pending_writes_count_ || (*pending_writes_)[pending_writes_cursor_].cycle > cycle) {
    return;
  }
  // The next write is newer than the current dot's sample point. Resolve
  // this dot once before changing any live inputs, including batched OBJ
  // work. Repeated drains in the same dot must reuse the original sample.
  if (!partial_sample_) {
    SyncObjPipeline(h_);
    const bool range = obj_range_over_;
    const bool time = obj_time_over_;
    const DotColors colors = SampleDot();
    SyncObjPipeline(h_ + 1U);
    partial_sample_ = PartialSample{colors, range, time};
  }
  DrainPendingWritesUpTo(cycle);
}

Ppu::DotColors Ppu::SampleDot() {
  DrainPendingWritesUpTo(local_time_ - partial_dot_cycles_);
  if (inidisp_window_open_ && !forced_blank_ && (inidisp_window_glitch_ & sppu::regs::kInidispForcedBlankMask) != 0U &&
      h_ >= kObjGraphicsStart && h_ < kObjGraphicsEnd &&
      GetConsoleModelInfo(snes_->GetConsoleModelLive()).inidisp_early_blank_blocks_obj_fetch) {
    // The transient gates only the coincident VRAM word. Consume it now,
    // after writes have replayed and before SamplePixel clears the window.
    SyncObjPipeline(h_);
    if (obj_next_dot_ == h_) StepObjPipeline(/*suppress_graphics_word=*/true);
  }
  if (h_ == obj_sync_dot_) {
    SyncObjPipeline(h_ + 1U);
    obj_sync_dot_ = sppu::regs::kDotsPerLine - 1U;
  }
  return SamplePixel(h_, v_);
}

Ppu::DotColors Ppu::SamplePixel(uint32_t h, uint32_t v) {
  const bool in_visible_h = (h >= sppu::regs::kVisibleHStart && h < sppu::regs::kVisibleHEnd);
  const uint32_t v_end =
      (force_overscan_draw_ || overscan_) ? sppu::regs::kVisibleVEnd239 : sppu::regs::kVisibleVEnd224;
  const bool in_visible_v = (v >= sppu::regs::kVisibleVStartNtsc && v < v_end);

  // The render path sees an open early-read window instead of the register
  // value, and the window covers exactly this dot.
  const bool blank_now =
      inidisp_window_open_ ? (inidisp_window_glitch_ & sppu::regs::kInidispForcedBlankMask) != 0U : forced_blank_;
  const uint8_t brightness_now = inidisp_window_open_
                                     ? static_cast<uint8_t>(inidisp_window_glitch_ & sppu::regs::kInidispBrightnessMask)
                                     : brightness_;

  cgram_previous_address_ = cgram_render_address_;
  if (h == 0U) cgram_render_address_ = 0;
  uint16_t color = 0;
  uint16_t even = 0;
  const bool hires = IsHires();
  if (in_visible_h && in_visible_v && hires) back_hires_ = true;
  if (in_visible_h && in_visible_v && !blank_now) {
    const uint32_t screen_x = h - sppu::regs::kVisibleHStart;
    const uint32_t screen_y = v - sppu::regs::kVisibleVStartNtsc;

    const uint8_t window_mask =
        (static_cast<uint32_t>(main_window_layers_) | sub_window_layers_ | (cgwsel_ & 0xF0U)) != 0U
            ? WindowMaskAt(screen_x)
            : 0U;
    const uint8_t main_mask =
        main_screen_layers_ & static_cast<uint8_t>(~(static_cast<uint32_t>(window_mask) & main_window_layers_));
    const bool direct = (bg_mode_ == 3U || bg_mode_ == 4U || bg_mode_ == 7U) &&
                        (cgwsel_ & sppu::regs::kCgwselDirectColorMask) != 0U;
    // Direct color can expose the sub-screen lookup even with math off.
    const bool use_sub = (cgwsel_ & sppu::regs::kCgwselSubScreenEnableMask) != 0U && (cgadsub_ & 0x3FU) != 0U;
    const uint8_t sub_mask =
        hires || use_sub || direct
            ? sub_screen_layers_ & static_cast<uint8_t>(~(static_cast<uint32_t>(window_mask) & sub_window_layers_))
            : 0U;

    const uint8_t obj_enable_mask = static_cast<uint8_t>(main_mask | sub_mask);
    ObjPixel obj_px = {0U, true, 0U};
    if ((obj_enable_mask & sppu::regs::kTmObjMask) != 0U) {
      if (!obj_output_ready_) BuildObjPixels();
      const uint16_t pixel = obj_output_[screen_x];
      obj_px = {static_cast<uint8_t>(pixel), pixel == 0U, static_cast<uint8_t>(pixel >> 8U)};
    }

    // OBJ and windows advance once per dot. Hires BGs supply two distinct
    // samples, TS first and TM second, regardless of the color math enable.
    const ResolvedScreens screens =
        hires ? ResolvedScreens{ResolveScreenPixels(2U * screen_x + 1U, screen_y, obj_px, main_mask, 0U).main,
                                ResolveScreenPixels(2U * screen_x, screen_y, obj_px, 0U, sub_mask).sub}
              : ResolveScreenPixels(screen_x, screen_y, obj_px, main_mask, sub_mask);
    // The DAC looks up sub then main. Direct-color BG1 bypasses CGRAM.
    if (!direct || screens.main.layer_id != 0U) {
      cgram_render_address_ = screens.main.palette_index;
    } else if (screens.sub.layer_id != 0U) {
      cgram_render_address_ = screens.sub.palette_index;
    }
    const uint16_t composed = ApplyColorMath(screens.main.bgr, screens.main.layer_id, screens.main.obj_palette_high,
                                             screens.sub, (window_mask & sppu::regs::kColorWindowMask) != 0U);
    color = BrightnessScale(composed, brightness_now);
    even = color;
    if (hires) {
      // The DAC applies the preceding main pixel's math controls to TS.
      // At the left edge pass through TS without a prior math operation.
      even = BrightnessScale(screens.sub.bgr, brightness_now);
      if (screen_x != 0U) {
        ResolvedPixel operand = previous_main_;
        operand.layer_id = previous_transparent_ ? 5U : 0U;
        even = BrightnessScale(ApplyColorMath(screens.sub.bgr, previous_main_.layer_id, previous_main_.obj_palette_high,
                                              operand, previous_window_),
                               brightness_now);
      }
    }
    previous_main_ = screens.main;
    previous_window_ = (window_mask & sppu::regs::kColorWindowMask) != 0U;
    previous_transparent_ = screens.sub.layer_id == 5U;
  }
  if (blank_now) {
    previous_main_ = {};
    previous_window_ = false;
    previous_transparent_ = true;
  }

  // The early-read window lasts one dot; every later pixel uses the register.
  inidisp_window_open_ = false;
  return {color, even};
}

void Ppu::OnEndOfFrame() {
  std::swap(front_buffer_, back_buffer_);
  const bool seed_other_field = !front_interlace_ || front_hires_ != back_hires_;
  front_interlace_ = interlace_;
  front_hires_ = back_hires_;
  back_hires_ = false;
  if (front_hires_ || front_interlace_) {
    for (uint32_t y = 0; y < 239U; ++y) {
      const auto src = FramebufferIndexFor(sppu::regs::kVisibleHStart, y + sppu::regs::kVisibleVStartNtsc);
      const auto row = interlace_ ? 2U * y + static_cast<uint32_t>(field_) : y;
      auto* dst = display_->data() + row * 512U;
      if (front_hires_) {
        for (uint32_t x = 0; x < 256U; ++x) {
          dst[2U * x] = (*even_buffer_)[src + x];
          dst[2U * x + 1U] = (*front_buffer_)[src + x];
        }
      } else {
        std::copy_n(front_buffer_->data() + src, 256U, dst);
      }
      // Never weave an unrelated previous resolution into the first field.
      if (interlace_ && seed_other_field) {
        std::copy_n(dst, front_hires_ ? 512U : 256U, display_->data() + (row ^ 1U) * 512U);
      }
    }
  }
  snes_->FireFrameReady(BuildFrontView());
}

void Ppu::ApplyInidisp(uint8_t value, TimeMasterT cycle) {
  const bool old_blank = forced_blank_;
  const uint8_t old_brightness = brightness_;
  forced_blank_ = (value & sppu::regs::kInidispForcedBlankMask) != 0U;
  brightness_ = value & sppu::regs::kInidispBrightnessMask;
  if (old_blank && !forced_blank_ && v_ == VblankStartLine()) oam_byte_addr_ = oam_byte_addr_reload_;
  if (old_blank != forced_blank_) {
    events::Emit(snes_->GetEmuEventSink(), cycle, CursorHv(), EmuEventKind::kPpuForcedBlankChange, old_blank,
                 forced_blank_);
  }
  if (old_brightness != brightness_) {
    events::Emit(snes_->GetEmuEventSink(), cycle, CursorHv(), EmuEventKind::kPpuBrightnessChange, old_brightness,
                 brightness_);
  }
}

void Ppu::ReplayWrite(uint16_t offset, uint8_t data, TimeMasterT cycle, uint8_t prior_bus_data) {
  // Consume prior OBJ operations before changing an input they sample.
  // Main/sub enables, windows, CGRAM and color math remain live at emission.
  switch (offset) {
    case sppu::regs::kInidisp:
    case sppu::regs::kObsel:
    case sppu::regs::kSetini:
    case sppu::regs::kOamData: SyncObjPipeline(h_); break;
    default: break;
  }
  switch (offset) {
    case sppu::regs::kInidisp: {
      ApplyInidisp(data, cycle);
      // Early-read window: if the preceding bus cycle drove different bits 7
      // or 3-0, this write's first dot renders from that byte and settles on
      // `data` afterwards. The register, its events, and OAM operations take
      // `data` immediately; OBJ graphics may also see the transient on 3-chip.
      constexpr uint8_t kLatchMask = sppu::regs::kInidispForcedBlankMask | sppu::regs::kInidispBrightnessMask;
      if ((prior_bus_data & kLatchMask) != (data & kLatchMask)) {
        inidisp_window_open_ = true;
        inidisp_window_glitch_ = static_cast<uint8_t>(prior_bus_data & kLatchMask);
      }
      break;
    }

    case sppu::regs::kOamAddL: {
      const uint32_t high_bit = static_cast<uint32_t>(oam_byte_addr_reload_ & 0x200U);
      const uint32_t low_bits = static_cast<uint32_t>(data) << 1U;
      const uint16_t new_word_addr = static_cast<uint16_t>(high_bit | low_bits);
      oam_byte_addr_reload_ = new_word_addr;
      oam_byte_addr_ = new_word_addr;
      break;
    }
    case sppu::regs::kOamAddH: {
      oam_priority_rotation_ = (data & sppu::regs::kOamAddHPriorityRotateMask) != 0U;
      const uint32_t high_bit = (static_cast<uint32_t>(data) & 0x01U) << 9U;
      const uint32_t low_bits = static_cast<uint32_t>(oam_byte_addr_reload_ & 0x1FFU);
      const uint16_t new_word_addr = static_cast<uint16_t>(high_bit | low_bits);
      oam_byte_addr_reload_ = new_word_addr;
      oam_byte_addr_ = new_word_addr;
      break;
    }
    case sppu::regs::kOamData: {
      const uint16_t addr = OamPortAddress();
      if (!forced_blank_ && v_ < VblankStartLine()) {
        // The high table sees every byte, even when X/Y is still buffered.
        WriteOamByte(static_cast<uint16_t>(0x200U | (addr >> 4U)), data);
      }
      // Every even write refreshes the shared buffer, including high OAM.
      if ((addr & 1U) == 0U) {
        oam_write_latch_ = data;
      }
      if (addr < 0x200U) {
        // Low OAM: odd writes commit the buffered byte and current byte.
        if ((addr & 1U) != 0U) {
          WriteOamByte(static_cast<uint16_t>(addr - 1U), oam_write_latch_);
          WriteOamByte(addr, data);
        }
      } else {
        // High OAM: every write also commits its byte immediately.
        WriteOamByte(addr, data);
      }
      oam_byte_addr_ = static_cast<uint16_t>((oam_byte_addr_ + 1U) & 0x3FFU);
      break;
    }

    case sppu::regs::kVmain: vmain_ = data; break;
    case sppu::regs::kVmAddL:
      vmadd_ = static_cast<uint16_t>((vmadd_ & 0xFF00U) | data);
      PrefetchVram(cycle);
      break;
    case sppu::regs::kVmAddH: {
      const uint32_t low_byte = static_cast<uint32_t>(vmadd_ & 0x00FFU);
      const uint32_t high_byte = static_cast<uint32_t>(data) << 8U;
      vmadd_ = static_cast<uint16_t>(low_byte | high_byte);
      PrefetchVram(cycle);
      break;
    }
    case sppu::regs::kVmDataL:
    case sppu::regs::kVmDataH: {
      const bool high = offset == sppu::regs::kVmDataH;
      if (CpuCanAccessVram(cycle)) {
        SyncObjPipeline(h_);
        const uint32_t word = TranslateVramAddress(vmadd_);
        (*vram_)[static_cast<uint16_t>(word * 2U + (high ? 1U : 0U))] = data;
        bg_row_dirty_.fill(true);
      }
      // The port advances the raw word address even when VRAM is busy.
      MaybeIncrementVmaddOnPort(high);
      break;
    }

    case sppu::regs::kM7Sel: m7sel_ = data; break;
    case sppu::regs::kM7A:
      WriteM7Parameter(m7a_, data);
      UpdateM7Product();
      break;
    case sppu::regs::kM7B:
      WriteM7Parameter(m7b_, data);
      UpdateM7Product();
      break;
    case sppu::regs::kM7C: WriteM7Parameter(m7c_, data); break;
    case sppu::regs::kM7D: WriteM7Parameter(m7d_, data); break;
    case sppu::regs::kM7X: WriteM7Parameter(m7x_, data); break;
    case sppu::regs::kM7Y: WriteM7Parameter(m7y_, data); break;

    case sppu::regs::kCgAdd:
      cgadd_ = data;
      cgram_high_ = false;
      break;
    case sppu::regs::kCgData:
      if (!cgram_high_) {
        cgram_write_latch_data_ = data;
        cgram_high_ = true;
      } else {
        // CGRAM stores 15 bits. PPU2 supplies bit 7 on high-byte reads.
        const uint16_t word =
            static_cast<uint16_t>((static_cast<uint16_t>(data & 0x7FU) << 8) | cgram_write_latch_data_);
        (*cgram_)[CgramPortAddress(cycle)] = word;
        cgadd_ = static_cast<uint8_t>(cgadd_ + 1U);
        cgram_high_ = false;
      }
      break;

    case sppu::regs::kSetini:
      requested_interlace_ = (data & sppu::regs::kSetiniInterlaceMask) != 0U;
      obj_interlace_ = (data & sppu::regs::kSetiniObjInterlaceMask) != 0U;
      overscan_ = (data & sppu::regs::kSetiniOverscanMask) != 0U;
      m7_extbg_ = (data & sppu::regs::kSetiniExtbgMask) != 0U;
      break;

    case sppu::regs::kObsel: {
      obj_size_select_ = static_cast<uint8_t>((data & sppu::regs::kObselSizeMask) >> sppu::regs::kObselSizeShift);
      const uint32_t name_select =
          static_cast<uint32_t>((data & sppu::regs::kObselNameSelectMask) >> sppu::regs::kObselNameSelectShift);
      const uint32_t name_base = static_cast<uint32_t>(data & sppu::regs::kObselNameBaseMask);
      // Region 0 base = name_base * 0x2000 words. Region 1 = region0 + 0x1000
      // + name_select * 0x1000. Both wrap modulo 32K word VRAM.
      obj_region0_word_ = static_cast<uint16_t>((name_base << 13U) & 0x7FFFU);
      obj_region1_word_ =
          static_cast<uint16_t>((static_cast<uint32_t>(obj_region0_word_) + 0x1000U + (name_select << 12U)) & 0x7FFFU);
      // The OBJ pipeline samples this state on subsequent OAM/VRAM fetches.
      // Already-fetched pixels on either line must not be invalidated.
      break;
    }

    case sppu::regs::kMosaic:
      mosaic_size_ = static_cast<uint8_t>(((data & sppu::regs::kMosaicSizeMask) >> sppu::regs::kMosaicSizeShift) + 1U);
      mosaic_enabled_ = data & sppu::regs::kMosaicBgEnableMask;
      // A mid-line enable or size change can select a different source row.
      bg_row_dirty_.fill(true);
      break;

    case sppu::regs::kBgmode: {
      const uint8_t old_mode = bg_mode_;
      const bool old_bg3_priority = bg3_priority_;
      bg_mode_ = data & sppu::regs::kBgmodeModeMask;
      bg3_priority_ = (data & sppu::regs::kBgmodeBg3PriorityMask) != 0U;
      if (old_mode != bg_mode_ || old_bg3_priority != bg3_priority_) {
        events::Emit(snes_->GetEmuEventSink(), cycle, CursorHv(), EmuEventKind::kPpuBgModeChange, old_mode, bg_mode_,
                     bg3_priority_);
      }
      bg_tile_16x16_[0] = (data & sppu::regs::kBgmodeBg1TileSizeMask) != 0U;
      bg_tile_16x16_[1] = (data & sppu::regs::kBgmodeBg2TileSizeMask) != 0U;
      bg_tile_16x16_[2] = (data & sppu::regs::kBgmodeBg3TileSizeMask) != 0U;
      bg_tile_16x16_[3] = (data & sppu::regs::kBgmodeBg4TileSizeMask) != 0U;
      // Modes and tile sizes affect both BG decoding and BG3 offset lookup.
      bg_row_dirty_.fill(true);
      break;
    }

    case sppu::regs::kBg1Sc:
    case sppu::regs::kBg2Sc:
    case sppu::regs::kBg3Sc:
    case sppu::regs::kBg4Sc: {
      const std::size_t bg = static_cast<std::size_t>(offset - sppu::regs::kBg1Sc);
      // Bits 7:2 are the screen base in 1K-word steps → word base = bits<<10.
      bg_tilemap_word_base_[bg] = static_cast<uint16_t>(static_cast<uint16_t>(data & sppu::regs::kBgScBaseMask) << 8);
      bg_tilemap_layout_[bg] = static_cast<uint8_t>(data & sppu::regs::kBgScLayoutMask);
      bg_row_dirty_[bg] = true;
      if (bg == 2U && (bg_mode_ == 2U || bg_mode_ == 4U || bg_mode_ == 6U)) {
        bg_row_dirty_[0] = true;
        bg_row_dirty_[1] = true;
      }
      break;
    }

    case sppu::regs::kBg12Nba: WriteBgCharBase(0U, data); break;
    case sppu::regs::kBg34Nba: WriteBgCharBase(2U, data); break;

    case sppu::regs::kBg1Hofs:
    case sppu::regs::kBg2Hofs:
    case sppu::regs::kBg3Hofs:
    case sppu::regs::kBg4Hofs:
      if (offset == sppu::regs::kBg1Hofs) WriteM7Parameter(m7hofs_, data);
      WriteBgScroll(static_cast<uint8_t>((offset - sppu::regs::kBg1Hofs) >> 1U), data, /*is_hofs=*/true);
      break;
    case sppu::regs::kBg1Vofs:
    case sppu::regs::kBg2Vofs:
    case sppu::regs::kBg3Vofs:
    case sppu::regs::kBg4Vofs:
      if (offset == sppu::regs::kBg1Vofs) WriteM7Parameter(m7vofs_, data);
      WriteBgScroll(static_cast<uint8_t>((offset - sppu::regs::kBg1Vofs) >> 1U), data, /*is_hofs=*/false);
      break;

    case sppu::regs::kTm: {
      const uint8_t old_layers = main_screen_layers_;
      main_screen_layers_ = data;
      if (old_layers != main_screen_layers_) {
        events::Emit(snes_->GetEmuEventSink(), cycle, CursorHv(), EmuEventKind::kPpuMainScreenChange, old_layers,
                     main_screen_layers_);
      }
      break;
    }
    case sppu::regs::kTs: {
      const uint8_t old_layers = sub_screen_layers_;
      sub_screen_layers_ = data;
      if (old_layers != sub_screen_layers_) {
        events::Emit(snes_->GetEmuEventSink(), cycle, CursorHv(), EmuEventKind::kPpuSubScreenChange, old_layers,
                     sub_screen_layers_);
      }
      break;
    }

    case sppu::regs::kW12Sel:
    case sppu::regs::kW34Sel:
    case sppu::regs::kWObjSel:
      window_select_[offset - sppu::regs::kW12Sel] = data;
      RebuildWindowLogic();
      break;
    case sppu::regs::kWh0:
    case sppu::regs::kWh1:
    case sppu::regs::kWh2:
    case sppu::regs::kWh3: window_bounds_[offset - sppu::regs::kWh0] = data; break;
    case sppu::regs::kWBgLog:
    case sppu::regs::kWObjLog:
      window_logic_[offset - sppu::regs::kWBgLog] = data;
      RebuildWindowLogic();
      break;
    case sppu::regs::kTmw: main_window_layers_ = data & 0x1FU; break;
    case sppu::regs::kTsw: sub_window_layers_ = data & 0x1FU; break;
    case sppu::regs::kCgwsel: cgwsel_ = data; break;
    case sppu::regs::kCgadsub: cgadsub_ = data; break;
    case sppu::regs::kColdata: {
      // Each write may set R, G, B independently (bits 5, 6, 7). Bits 4..0
      // hold the 5-bit intensity applied to whichever channels are selected.
      // Channels not selected retain their previous latch value.
      const uint8_t intensity = static_cast<uint8_t>(data & sppu::regs::kColdataIntensityMask);
      if ((data & sppu::regs::kColdataApplyRedMask) != 0U) coldata_r_ = intensity;
      if ((data & sppu::regs::kColdataApplyGreenMask) != 0U) coldata_g_ = intensity;
      if ((data & sppu::regs::kColdataApplyBlueMask) != 0U) coldata_b_ = intensity;
      break;
    }

    default:
      // Every other $2100-$213F write is shadow-only in v1. The shadow was
      // already updated at enqueue time, so nothing to do here.
      break;
  }
}

uint16_t Ppu::TranslateVramAddress(uint16_t raw) const {
  // VMAIN bits 3:2 choose one of four address rotations (fullsnes "F" field):
  //   00: no translation
  //   01: rotate low 8 bits:  aaaaaaaa YYYxxxxx  ->  aaaaaaaa xxxxxYYY
  //   10: rotate low 9 bits:  aaaaaaa YYYxxxxxx  ->  aaaaaaa xxxxxxYYY
  //   11: rotate low 10 bits: aaaaaa YYYxxxxxxx  ->  aaaaaa xxxxxxxYYY
  // Each rotation moves the top 3 bits of an n-bit field (YYY) to the bottom.
  const uint8_t mode =
      static_cast<uint8_t>((vmain_ & sppu::regs::kVmainTranslateMask) >> sppu::regs::kVmainTranslateShift);
  if (mode == 0U) return raw;
  static constexpr std::array<uint8_t, 4> kRotateWidth = {0U, 8U, 9U, 10U};
  const uint8_t n = kRotateWidth[mode];
  const uint8_t shift = static_cast<uint8_t>(n - 3U);
  const uint16_t high = static_cast<uint16_t>(raw & static_cast<uint16_t>(~((1U << n) - 1U)));
  const uint16_t yyy = static_cast<uint16_t>((raw >> shift) & 0x07U);
  const uint16_t xxx = static_cast<uint16_t>(raw & ((1U << shift) - 1U));
  return static_cast<uint16_t>(high | (xxx << 3U) | yyy);
}

uint16_t Ppu::VmainIncrementStep() const {
  switch (vmain_ & sppu::regs::kVmainStepMask) {
    case 0x00U: return 1;
    case 0x01U: return 32;
    case 0x02U:
    case 0x03U: return 128;
    default: return 1;
  }
}

bool Ppu::CpuCanAccessVram(TimeMasterT cycle) const {
  if (forced_blank_) return true;
  // A write inside the final dot can replay at dot zero of the next
  // line. Classify it by bus time, including across the frame wrap.
  if (h_ == 0U && cycle < local_time_ - partial_dot_cycles_) {
    return v_ == 0U || v_ > VblankStartLine();
  }
  return v_ >= VblankStartLine();  // HBlank alone never grants access.
}

void Ppu::PrefetchVram(TimeMasterT cycle) {
  // Invalid refills use ares' deterministic zero. See docs/vram-ports.md.
  vram_prefetch_ = CpuCanAccessVram(cycle) ? ReadVramWord(TranslateVramAddress(vmadd_)) : 0U;
}

void Ppu::MaybeIncrementVmaddOnPort(bool is_high_port) {
  const bool increment_on_high = (vmain_ & sppu::regs::kVmainIncrementOnHighMask) != 0U;
  if (is_high_port == increment_on_high) {
    vmadd_ = static_cast<uint16_t>(vmadd_ + VmainIncrementStep());
  }
}

void Ppu::MaybeAdvanceVramReadOnPort(bool is_high_port, TimeMasterT cycle) {
  // RDVRAML/H reload the prefetch latch from the *current* vmadd_ and then
  // advance vmadd_ — same gating as the write-side increment.
  const bool increment_on_high = (vmain_ & sppu::regs::kVmainIncrementOnHighMask) != 0U;
  if (is_high_port == increment_on_high) {
    PrefetchVram(cycle);
    vmadd_ = static_cast<uint16_t>(vmadd_ + VmainIncrementStep());
  }
}

MmioReadResult Ppu::ReadOpct(uint16_t counter, bool& read_high) {
  // Per-register read-twice flipflop. 1st read returns bits 7:0 of the 9-bit
  // latched counter; 2nd read returns bit 8 (only bit 0 driven — bits 7:1 fall
  // to open-bus per fullsnes).
  if (!read_high) {
    read_high = true;
    return ReadPpuBus(ppu2_read_latch_, static_cast<uint8_t>(counter & 0xFFU));
  }
  read_high = false;
  return ReadPpuBus(ppu2_read_latch_, static_cast<uint8_t>(counter >> 8), sppu::regs::kOpctHighDrivenMask);
}

void Ppu::WriteM7Parameter(uint16_t& parameter, uint8_t data) {
  parameter = static_cast<uint16_t>((static_cast<uint32_t>(data) << 8U) | m7_old_);
  m7_old_ = data;
}

void Ppu::UpdateM7Product() {
  // Spell out the two's-complement sign extension instead of relying on
  // implementation-defined unsigned-to-signed narrowing conversions.
  const int32_t multiplicand =
      (m7a_ & 0x8000U) != 0U ? static_cast<int32_t>(m7a_) - 0x10000 : static_cast<int32_t>(m7a_);
  const uint8_t multiplier_bits = static_cast<uint8_t>(m7b_ >> 8U);
  const int32_t multiplier = (multiplier_bits & 0x80U) != 0U ? static_cast<int32_t>(multiplier_bits) - 0x100
                                                             : static_cast<int32_t>(multiplier_bits);
  m7_product_ = static_cast<uint32_t>(multiplicand * multiplier) & 0x00FFFFFFU;
}

void Ppu::WriteBgCharBase(uint8_t bg_pair_base, uint8_t data) {
  // Low nibble = first BG, high nibble = second BG. Each nibble × 0x1000 word
  // steps. Used for both BG12NBA (bg_pair_base=0) and BG34NBA (bg_pair_base=2).
  bg_char_word_base_[bg_pair_base + 0U] = static_cast<uint16_t>(static_cast<uint16_t>(data & 0x0FU) << 12);
  bg_char_word_base_[bg_pair_base + 1U] = static_cast<uint16_t>(static_cast<uint16_t>((data >> 4) & 0x0FU) << 12);
  bg_row_dirty_[bg_pair_base + 0U] = true;
  bg_row_dirty_[bg_pair_base + 1U] = true;
}

void Ppu::WriteBgScroll(uint8_t bg, uint8_t data, bool is_hofs) {
  // Shared latch update. Per fullsnes:
  //   BGnHOFS = (Curr<<8) | (Prev & ~7) | ((Reg_old>>8) & 7)
  //   BGnVOFS = (Curr<<8) | Prev
  // HOFS: store the full 16-bit shift-in unmasked — the feedback term reads
  // the previous register's high byte (bits 15..8), which carries the prior
  // "Curr" verbatim. Masking to 10 bits at storage would drop bit 10 (== Curr
  // bit 2) and clear bit 2 of every smooth scroll step, producing visible
  // 4-pixel jitter. Render path masks with kBgScrollMask.
  // VOFS: no feedback term; mask to 10 bits at storage.
  // V scroll changes the cached row. H scroll naturally re-keys when the
  // effective 8-pixel column changes; its fine bits only select a pixel.
  const uint16_t high = static_cast<uint16_t>(static_cast<uint16_t>(data) << 8);
  if (is_hofs) {
    const uint16_t mid = static_cast<uint16_t>(bg_scroll_prev_ & 0xF8U);
    const uint16_t low = static_cast<uint16_t>((bg_hofs_[bg] >> 8) & 0x07U);
    bg_hofs_[bg] = static_cast<uint16_t>(high | mid | low);
  } else {
    const uint16_t low = static_cast<uint16_t>(bg_scroll_prev_);
    bg_vofs_[bg] = static_cast<uint16_t>((high | low) & sppu::regs::kBgScrollMask);
    bg_row_dirty_[bg] = true;
  }
  // BG3 supplies offsets in Modes 2/4/6.
  if (bg == 2U && (bg_mode_ == 2U || bg_mode_ == 4U || bg_mode_ == 6U)) {
    bg_row_dirty_[0] = true;
    bg_row_dirty_[1] = true;
  }
  bg_scroll_prev_ = data;
}

uint8_t Ppu::FirstObjIndex() const {
  // Priority rotation. Anomie's register doc ("Sprite Priority": "take the
  // current internal OAM word address (not affected by OAM Address
  // Invalidation)") makes the rotation point the CPU-visible address, which
  // is what oam_byte_addr_ holds while rendering; the internal address that
  // hardware invalidates during a scanline is tracked separately in #13.
  //
  // The same paragraph documents one oddity: when the address sits on the
  // last byte of a 4-byte sprite record, the first sprite becomes
  // ((address >> 2) + Y) & 0x7F for line Y instead of a fixed index, so the
  // rotation point advances with the rendered line. Worked example: all 128
  // 8x8 sprites at Y=63, $8000 to $2102/$2103, then three reads of $2138 —
  // sprites 63-70 take priority on successive scanlines.
  if (!oam_priority_rotation_) return 0;
  uint32_t first = static_cast<uint32_t>(oam_byte_addr_) >> 2U;
  if ((oam_byte_addr_ & 0x03U) == 0x03U) first += v_;
  return static_cast<uint8_t>(first & 0x7FU);
}

// Call after syncing operations strictly before this dot. The CPU supplies
// the byte phase even when the renderer supplies the word (docs/oam-ports.md).
uint16_t Ppu::OamPortAddress() const {
  if (forced_blank_ || v_ >= VblankStartLine()) return oam_byte_addr_;
  uint32_t index = obj_last_fetch_;
  if (h_ < 256U) {
    // Dot zero may still be pending. Selection can skip ineligible sprites
    // or stop at range-over, but the port still follows the scan position.
    const uint32_t first = h_ == 0U ? FirstObjIndex() : obj_first_;
    index = (first + h_ / 2U) & 0x7FU;
  } else if (h_ >= kObjFetchStart) {
    const auto remaining = h_ == kObjFetchStart ? obj_selected_count_ : obj_fetch_remaining_;
    if (remaining != 0U) index = obj_selected_[remaining - 1U];
  }
  return static_cast<uint16_t>((index << 2U) | (oam_byte_addr_ & 1U));
}

void Ppu::WriteOamByte(uint16_t byte_addr, uint8_t data) { (*oam_)[OamByteSlot(byte_addr)] = data; }

uint8_t Ppu::ReadOamByte(uint16_t byte_addr) const { return (*oam_)[OamByteSlot(byte_addr)]; }

uint16_t Ppu::ReadVramWord(uint16_t word_addr) const {
  // VRAM is 32K words = 64K bytes; word index wraps at 15 bits. Low byte at
  // 2*word_addr, high byte at +1.
  const uint16_t masked = static_cast<uint16_t>(word_addr & 0x7FFFU);
  const std::size_t lo_idx = static_cast<std::size_t>(masked) << 1U;
  const uint8_t lo = (*vram_)[lo_idx];
  const uint8_t hi = (*vram_)[lo_idx | 1U];
  return PackWord(lo, hi);
}

void Ppu::AdvanceMosaicVerticalCounter() {
  // MOSAIC blocks begin at the top edge of the visible TV image. A size write
  // changes horizontal sampling immediately, but the vertical counter keeps
  // its current block length and adopts the new size only at the next block.
  if (v_ == sppu::regs::kVisibleVStartNtsc) {
    mosaic_vertical_index_ = 0;
    mosaic_vertical_size_ = mosaic_size_;
    return;
  }
  if (v_ <= sppu::regs::kVisibleVStartNtsc || v_ >= sppu::regs::kVisibleVEnd239) {
    return;
  }
  ++mosaic_vertical_index_;
  if (mosaic_vertical_index_ == mosaic_vertical_size_) {
    mosaic_vertical_index_ = 0;
    mosaic_vertical_size_ = mosaic_size_;
  }
}

uint32_t Ppu::MosaicSourceX(uint8_t bg, uint32_t screen_x) const {
  if ((mosaic_enabled_ & static_cast<uint8_t>(1U << bg)) == 0U) return screen_x;
  return screen_x - (screen_x % mosaic_size_);
}

uint32_t Ppu::MosaicSourceY(uint8_t bg, uint32_t screen_y) const {
  if ((mosaic_enabled_ & static_cast<uint8_t>(1U << bg)) == 0U) return screen_y;
  return screen_y - mosaic_vertical_index_;
}

uint16_t Ppu::ReadBgTilemapEntry(uint8_t bg, uint32_t x, uint32_t y) const {
  const uint32_t tile_size = bg_tile_16x16_[bg] ? 16U : 8U;
  const uint32_t tile_x = x / (IsHires() ? (bg == 2U ? 8U : 16U) : tile_size);
  const uint32_t tile_y = y / tile_size;

  // BGxSC layout:
  //   0 (32x32): single screen
  //   1 (64x32): SC0|SC1 horizontally, second screen at +0x400 words
  //   2 (32x64): SC0/SC1 vertically,  second screen at +0x400
  //   3 (64x64): 2x2, TR=+0x400, BL=+0x800, BR=+0xC00
  const uint8_t layout = bg_tilemap_layout_[bg];
  const bool wide = (layout == 1U) || (layout == 3U);
  const bool tall = (layout == 2U) || (layout == 3U);
  const uint32_t tile_x_wrapped = tile_x & (wide ? 0x3FU : 0x1FU);
  const uint32_t tile_y_wrapped = tile_y & (tall ? 0x3FU : 0x1FU);
  const uint32_t screen_col = (tile_x_wrapped >> 5U) & 0x1U;
  const uint32_t screen_row = (tile_y_wrapped >> 5U) & 0x1U;
  const uint32_t local_x = tile_x_wrapped & 0x1FU;
  const uint32_t local_y = tile_y_wrapped & 0x1FU;
  uint32_t screen_offset_words = 0;
  if (layout == 1U) {
    screen_offset_words = screen_col * 0x400U;
  } else if (layout == 2U) {
    screen_offset_words = screen_row * 0x400U;
  } else if (layout == 3U) {
    screen_offset_words = (screen_row * 0x800U) + (screen_col * 0x400U);
  }

  const uint32_t tilemap_word_addr =
      static_cast<uint32_t>(bg_tilemap_word_base_[bg]) + screen_offset_words + (local_y * 32U) + local_x;
  return ReadVramWord(static_cast<uint16_t>(tilemap_word_addr));
}

Ppu::BgPixel Ppu::FetchBgPixel(uint8_t bg, uint8_t bpp, uint32_t screen_x, uint32_t screen_y) const {
  if (bg >= sppu::regs::kBgCount) {
    return {0U, 0U, 0U, true, false};
  }
  const bool hires = IsHires();
  if (hires && (mosaic_enabled_ & (1U << bg)) != 0U) {
    screen_x = 2U * MosaicSourceX(bg, screen_x / 2U);
  } else if (!hires) {
    screen_x = MosaicSourceX(bg, screen_x);
  }
  screen_y = MosaicSourceY(bg, screen_y);
  // Hires fetches use the hardware V counter (first visible line is 1).
  if (hires) {
    screen_y += sppu::regs::kVisibleVStartNtsc;
    if (interlace_) screen_y = 2U * screen_y + static_cast<uint32_t>(field_ && (mosaic_enabled_ & (1U << bg)) == 0U);
  }
  uint32_t eff_x = screen_x + (hires ? 2U : 1U) * bg_hofs_[bg];
  uint32_t eff_y = screen_y + bg_vofs_[bg];
  if (bg < 2U && (bg_mode_ == 2U || bg_mode_ == 4U || bg_mode_ == 6U)) {
    // Mode 6 fetches two characters per 8-dot column. BG3 stays in
    // dots, while its horizontal displacement is in hires samples.
    const uint32_t offset_x = (hires ? screen_x / 2U : screen_x) + (bg_hofs_[bg] & 7U);
    // The first partially visible 8-pixel column uses ordinary scrolling,
    // even for 16x16 BG tiles. Subsequent columns use BG3's previous column;
    // BG3's fine HOFS and the screen Y do not participate in that lookup.
    // Follow Anomie's 8x8-subtile rule and ares/sfc/ppu/background.cpp's
    // 8-pixel fetch cadence, rather than the fast renderer's 16x16 exemption.
    if (offset_x >= 8U) {
      const uint32_t lookup_x = offset_x - 8U + (bg_hofs_[2] & ~7U);
      const uint16_t horizontal = ReadBgTilemapEntry(2U, lookup_x, bg_vofs_[2]);
      const uint16_t enable_mask = static_cast<uint16_t>(sppu::regs::kBgOffsetBg1EnableMask << bg);
      if (bg_mode_ == 4U) {
        if ((horizontal & enable_mask) != 0U) {
          if ((horizontal & sppu::regs::kBgOffsetVerticalMask) != 0U) {
            eff_y = screen_y + horizontal;
          } else {
            eff_x = offset_x + (horizontal & ~7U);
          }
        }
      } else {
        const uint16_t vertical = ReadBgTilemapEntry(2U, lookup_x, bg_vofs_[2] + 8U);
        if ((horizontal & enable_mask) != 0U) {
          const uint32_t fine_x = hires ? (offset_x * 2U + (screen_x & 1U)) : offset_x;
          eff_x = fine_x + (horizontal & ~7U);
        }
        if ((vertical & enable_mask) != 0U) eff_y = screen_y + vertical;
      }
    }
  }
  eff_x &= sppu::regs::kBgScrollMask;
  eff_y &= sppu::regs::kBgScrollMask;
  // Adjacent offset columns can select the same X but different rows.
  const int32_t cache_key = static_cast<int32_t>((eff_y << 7U) | (eff_x >> 3U));

  BgRowCache& cache = bg_row_cache_[bg];
  if (cache.key != cache_key || bg_row_dirty_[bg]) {
    const uint32_t tile_h = bg_tile_16x16_[bg] ? 16U : 8U;
    const uint32_t tile_w = hires ? 16U : tile_h;
    // Cache miss: decode the tilemap entry and the selected 8-pixel row.
    const uint16_t entry = ReadBgTilemapEntry(bg, eff_x, eff_y);

    uint16_t char_index = static_cast<uint16_t>(entry & sppu::regs::kBgMapEntryCharMask);
    const uint8_t palette_group =
        static_cast<uint8_t>((entry >> sppu::regs::kBgMapEntryPaletteShift) & sppu::regs::kBgMapEntryPaletteMask);
    const bool priority = (entry & sppu::regs::kBgMapEntryPriorityMask) != 0U;
    const bool hflip = (entry & sppu::regs::kBgMapEntryHflipMask) != 0U;
    const bool vflip = (entry & sppu::regs::kBgMapEntryVflipMask) != 0U;

    uint32_t pixel_in_y = eff_y % tile_h;
    if (vflip) pixel_in_y = (tile_h - 1U) - pixel_in_y;

    // 16x16: choose the correct 8x8 sub-tile. The cache key advances every 8
    // logical pixels so sub_x flips between 0 and 1 inside a 16x16 tile. With
    // hflip the sub-tile order on the wire reverses.
    if (tile_w == 16U) {
      const uint32_t sub_x_logical = (eff_x >> 3U) & 1U;
      const uint32_t sub_x = hflip ? (1U - sub_x_logical) : sub_x_logical;
      const uint32_t sub_y = pixel_in_y >> 3U;
      char_index = static_cast<uint16_t>(char_index + sub_x + (sub_y << 4U));
      if (hires) char_index &= sppu::regs::kBgMapEntryCharMask;
      pixel_in_y &= 7U;
    }

    const uint32_t bytes_per_char = bpp == 2U ? 16U : (bpp == 4U ? 32U : 64U);
    const uint32_t char_byte_base = static_cast<uint32_t>(bg_char_word_base_[bg]) << 1U;
    const uint32_t tile_byte_addr =
        char_byte_base + (static_cast<uint32_t>(char_index) * bytes_per_char) + (pixel_in_y * 2U);

    if (bpp < 8U) {
      const uint32_t* const expanded = kExpandedPlane.data();
      cache.pixels = expanded[GetVramByte(tile_byte_addr)] |
                     (static_cast<uint64_t>(expanded[GetVramByte(tile_byte_addr + 1U)]) << 1U);
      if (bpp >= 4U) {
        cache.pixels |= static_cast<uint64_t>(expanded[GetVramByte(tile_byte_addr + 16U)]) << 2U;
        cache.pixels |= static_cast<uint64_t>(expanded[GetVramByte(tile_byte_addr + 17U)]) << 3U;
      }
    } else {
      const std::array<uint8_t, 8> plane_bytes = {
          GetVramByte(tile_byte_addr),       GetVramByte(tile_byte_addr + 1U),  GetVramByte(tile_byte_addr + 16U),
          GetVramByte(tile_byte_addr + 17U), GetVramByte(tile_byte_addr + 32U), GetVramByte(tile_byte_addr + 33U),
          GetVramByte(tile_byte_addr + 48U), GetVramByte(tile_byte_addr + 49U),
      };
      cache.pixels = 0;
      for (uint32_t col = 0; col < 8U; ++col) {
        const uint8_t bit = static_cast<uint8_t>(7U - col);
        uint8_t color = 0;
        for (uint8_t plane = 0; plane < 8U; ++plane) {
          color = static_cast<uint8_t>(color | (((static_cast<uint32_t>(plane_bytes[plane]) >> bit) & 1U) << plane));
        }
        cache.pixels |= static_cast<uint64_t>(color) << (col * 8U);
      }
    }
    cache.palette_base = static_cast<uint8_t>(palette_group << bpp);
    cache.palette_group = palette_group;
    cache.priority = priority;
    cache.hflip = hflip;
    cache.key = cache_key;
    bg_row_dirty_[bg] = false;
  }

  // Extract one decoded color index. The cache stores four bits per pixel for
  // 2/4bpp and eight bits per pixel for 8bpp.
  uint32_t bit_in_x = eff_x & 7U;
  if (cache.hflip) bit_in_x = 7U - bit_in_x;
  const uint32_t pixel_stride = bpp == 8U ? 8U : 4U;
  const uint8_t color_index = static_cast<uint8_t>((cache.pixels >> (bit_in_x * pixel_stride)) & ((1U << bpp) - 1U));

  if (color_index == 0U) {
    return {0U, color_index, cache.palette_group, true, cache.priority};
  }
  const uint8_t cgram_index = static_cast<uint8_t>(cache.palette_base | color_index);
  return {cgram_index, color_index, cache.palette_group, false, cache.priority};
}

namespace {

// OBSEL size pairs (small, large) per fullsnes table at $2101. Codes 6/7 are
// "undocumented" but present on real hardware.
struct ObjSizePair {
  uint8_t small_w;
  uint8_t small_h;
  uint8_t large_w;
  uint8_t large_h;
};
constexpr std::array<ObjSizePair, 8> kObjSizes = {{
    {8, 8, 16, 16},    // 0
    {8, 8, 32, 32},    // 1
    {8, 8, 64, 64},    // 2
    {16, 16, 32, 32},  // 3
    {16, 16, 64, 64},  // 4
    {32, 32, 64, 64},  // 5
    {16, 32, 32, 64},  // 6 (undocumented)
    {16, 32, 32, 32},  // 7 (undocumented)
}};

}  // namespace

Ppu::ObjPosition Ppu::ReadObjPosition(uint8_t index) const {
  const uint32_t base = static_cast<uint32_t>(index) * 4U;
  const uint8_t* const oam = oam_->data();
  const uint32_t high = static_cast<uint32_t>(oam[0x200U + index / 4U]) >> ((index & 3U) * 2U);
  const ObjSizePair sizes = kObjSizes[obj_size_select_];
  const bool large = (high & 2U) != 0U;
  const int16_t x = static_cast<int16_t>(static_cast<int32_t>(oam[base]) - ((high & 1U) != 0U ? 256 : 0));
  return {x, oam[base + 1U], large ? sizes.large_w : sizes.small_w, large ? sizes.large_h : sizes.small_h};
}

void Ppu::SyncObjPipeline(uint32_t end_dot) {
  // All mutations of sampled inputs fence this loop. Batching is therefore
  // equivalent to visiting the same operations on each dot, including partial
  // catch-ups, but avoids per-dot dispatch and processing blank selection slots.
  while (obj_next_dot_ < end_dot) {
    if (forced_blank_ && obj_next_dot_ > 0U && obj_next_dot_ < 256U) {
      const uint32_t next = (end_dot + 1U) & ~1U;
      obj_next_dot_ = next >= 256U ? kObjFetchStart : next;
    } else {
      StepObjPipeline();
    }
  }
}

void Ppu::StepObjPipeline(bool suppress_graphics_word) {
  const uint32_t dot = obj_next_dot_;
  // OAM selection: position on even dots 0..254, range check on odd dots.
  // OAM tile setup: 270..339; VRAM words: 272..339 (two dots per tile).
  // The two-stage fetch overlaps setup of the next tile with graphics reads
  // for the previous one. See docs/obj-pipeline.md for evidence and limits.
  if (dot == 0U) {
    obj_selected_count_ = 0;
    obj_fetch_remaining_ = 0;
    obj_fetch_column_ = 0;
    obj_tile_count_ = 0;
    obj_fetch_position_valid_ = false;
    obj_tile_fetch_ = {};
    obj_fetched_count_[(v_ + 1U) & 1U] = 0;
    obj_output_ = obj_pixel_lines_[v_ & 1U].data();
    obj_output_ready_ = false;
    obj_first_ = FirstObjIndex();
    if (v_ >= VblankStartLine()) {
      obj_next_dot_ = sppu::regs::kDotsPerLine;
      return;
    }
  }

  if (dot < 256U) {
    const uint8_t index = static_cast<uint8_t>((static_cast<uint32_t>(obj_first_) + dot / 2U) & 0x7FU);
    if ((dot & 1U) == 0U) {
      obj_next_dot_ = dot == 254U ? kObjFetchStart : dot + 2U;
      if (forced_blank_) return;
      obj_position_ = ReadObjPosition(index);
      const uint8_t row = static_cast<uint8_t>(v_ - obj_position_.y);
      if (row >= obj_position_.height) return;
      if (obj_position_.x != -256 && obj_position_.x + obj_position_.width <= 0) return;
      obj_next_dot_ = dot + 1U;
    } else {
      obj_next_dot_ = dot == 255U ? kObjFetchStart : dot + 1U;
      if (forced_blank_) return;
      // The even-dot rejection above is valid in either mode. Sample
      // SETINI on the range check, before consuming a sprite slot.
      if (obj_interlace_ && static_cast<uint8_t>(v_ - obj_position_.y) >= obj_position_.height / 2U) return;
      if (obj_selected_count_ == kObjLineCap) {
        obj_range_over_ = true;
        obj_next_dot_ = kObjFetchStart;
      } else {
        obj_selected_[obj_selected_count_++] = index;
      }
    }
    return;
  }

  if (dot == kObjFetchStart) obj_fetch_remaining_ = obj_selected_count_;
  obj_next_dot_ = dot + 1U;
  if ((dot & 1U) == 0U) {
    // Latch planes 0/1 before sampling the next tile's OAM position.
    if (obj_tile_fetch_.valid) {
      obj_tile_fetch_.pixels = 0;
      if (!forced_blank_ && !suppress_graphics_word) {
        obj_tile_fetch_.pixels = kExpandedPlane[GetVramByte(obj_tile_fetch_.byte_address)] |
                                 (kExpandedPlane[GetVramByte(obj_tile_fetch_.byte_address + 1U)] << 1U);
      }
    }
    obj_fetch_position_valid_ = false;
    if (!forced_blank_) {
      // Skip clipped columns without consuming VRAM fetch slots. Selection
      // saved indices, so positions/attributes are sampled again at fetch time.
      while (obj_fetch_remaining_ > 0U) {
        obj_position_ = ReadObjPosition(obj_selected_[obj_fetch_remaining_ - 1U]);
        const uint8_t columns = static_cast<uint8_t>(obj_position_.width / 8U);
        while (obj_fetch_column_ < columns) {
          const int32_t x = obj_position_.x + obj_fetch_column_ * 8;
          if (obj_position_.x == -256 || (x > -8 && x < 256)) {
            obj_last_fetch_ = obj_selected_[obj_fetch_remaining_ - 1U];
            obj_fetch_position_valid_ = true;
            return;
          }
          ++obj_fetch_column_;
        }
        --obj_fetch_remaining_;
        obj_fetch_column_ = 0;
      }
    }
  } else {
    if (obj_tile_fetch_.valid && !forced_blank_ && !suppress_graphics_word) FinishObjTile();
    obj_tile_fetch_.valid = false;
    if (obj_fetch_position_valid_ && !forced_blank_) PrepareObjTile();
  }
  if (!obj_tile_fetch_.valid && obj_fetch_remaining_ == 0U) obj_next_dot_ = sppu::regs::kDotsPerLine;
}

void Ppu::PrepareObjTile() {
  if (obj_tile_count_ == kObjTileCap) {
    obj_time_over_ = true;
    obj_fetch_remaining_ = 0;
    return;
  }
  ++obj_tile_count_;
  const uint32_t base = static_cast<uint32_t>(obj_selected_[obj_fetch_remaining_ - 1U]) * 4U;
  const uint32_t tile = ReadOamByte(static_cast<uint16_t>(base + 2U));
  const uint32_t attr = ReadOamByte(static_cast<uint16_t>(base + 3U));
  uint32_t row = static_cast<uint8_t>(v_ - obj_position_.y);
  // Wrap in OAM coordinates first. Both fields cover the same lines,
  // but sample alternate source rows even with screen interlace off.
  if (obj_interlace_) row = row * 2U + static_cast<uint32_t>(field_);
  // Rectangular OBJ flips each square half separately, as on hardware.
  if ((attr & sppu::regs::kObjAttrVflipMask) != 0U) row ^= obj_position_.width - 1U;
  const bool hflip = (attr & sppu::regs::kObjAttrHflipMask) != 0U;
  const uint32_t column = hflip ? obj_position_.width / 8U - 1U - obj_fetch_column_ : obj_fetch_column_;
  const uint32_t character = (((tile >> 4U) + (row >> 3U)) & 15U) * 16U + ((tile + column) & 15U);
  const uint32_t region = (attr & 1U) != 0U ? obj_region1_word_ : obj_region0_word_;
  obj_tile_fetch_ = {region * 2U + character * 32U + (row & 7U) * 2U,
                     0U,
                     static_cast<int16_t>(obj_position_.x + obj_fetch_column_ * 8),
                     static_cast<uint16_t>(0x80U | ((attr & 0x0EU) << 3U) | ((attr & 0x30U) << 4U)),
                     hflip,
                     true};
  ++obj_fetch_column_;
  if (obj_fetch_column_ == obj_position_.width / 8U ||
      (obj_position_.x != -256 && obj_position_.x + obj_fetch_column_ * 8 >= 256)) {
    --obj_fetch_remaining_;
    obj_fetch_column_ = 0;
  }
}

void Ppu::FinishObjTile() {
  const ObjTileFetch& tile = obj_tile_fetch_;
  const uint32_t pixels = tile.pixels | (kExpandedPlane[GetVramByte(tile.byte_address + 16U)] << 2U) |
                          (kExpandedPlane[GetVramByte(tile.byte_address + 17U)] << 3U);
  if (pixels == 0U || tile.x <= -8 || tile.x >= 256) return;
  const uint32_t next_line = (v_ + 1U) & 1U;
  obj_fetched_tiles_[next_line][obj_fetched_count_[next_line]++] = {pixels, tile.x, tile.palette_priority, tile.hflip};
}

void Ppu::BuildObjPixels() {
  // Only materialize output if a screen actually consumes OBJ. The sampled
  // rows remain immutable, so enabling a layer/window later loses no history.
  std::fill_n(obj_output_, sppu::regs::kLogicalWidth, uint16_t{0});
  obj_output_ready_ = true;
  const uint32_t line = v_ & 1U;
  const ObjFetchedTile* const tiles = obj_fetched_tiles_[line].data();
  for (uint8_t i = 0; i < obj_fetched_count_[line]; ++i) {
    const ObjFetchedTile& tile = tiles[i];
    const uint32_t start = tile.x < 0 ? static_cast<uint32_t>(-tile.x) : 0U;
    const uint32_t end = std::min(8U, static_cast<uint32_t>(256 - tile.x));
    for (uint32_t x = start; x < end; ++x) {
      const uint32_t shift = (tile.hflip ? 7U - x : x) * 4U;
      const uint16_t color = static_cast<uint16_t>((tile.pixels >> shift) & 15U);
      // Later fetches have higher OBJ priority. Transparent texels preserve
      // previously fetched pixels, regardless of OBJ-vs-BG priority bits.
      if (color != 0U) obj_output_[tile.x + static_cast<int32_t>(x)] = tile.palette_priority | color;
    }
  }
}

}  // namespace pupsnes
