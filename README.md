# PupSNES 🐾

<!-- HERO IMAGE (pending): clean game-only frame (e.g. Super Castlevania IV / LTTP) at docs/images/hero.png -->

> PupSNES is a cycle-accurate **Super Nintendo (SNES)** emulator that **truly** prioritizes correctness and disavows hacks.

PupSNES is an accuracy-focused emulator that aims to run games not only quickly, but correctly. It models hardware behavior directly instead of approximating only the hardware's output.

The ultimate goal is to become the most accurate Super Nintendo emulator.

It's written in modern C++23, with a full debugger for inspecting the live system.

> **Status:** Under active development. The CPU, DMA/HDMA, and PPU Modes 0/1 have run commercial games such as *Super Castlevania IV* and *The Legend of Zelda: A Link to the Past*. Audio now includes the complete SPC700 instruction set, timers, S-DSP synthesis, stereo playback, and WAV capture. Graphics features and hardware timing details remain unfinished; broad game compatibility is still being established.

## What it is

The SNES is a multi-chip machine: a 65C816 CPU, a two-chip PPU for video, an SPC700 + S-DSP audio subsystem, DMA controllers, and cartridge-resident hardware — all running on their own clocks.

PupSNES mirrors that structure rather than flattening it: each chip is an independent device, time is counted in real master/APU clock cycles, and chips talk only through explicit buses and a signal-event scheduler. Accuracy is the non-negotiable: where a shortcut would diverge from real hardware, PupSNES takes the slower, correct path.

## Status

Legend: ✅ implemented · ⚠️ partial · ❌ not yet

| Subsystem | Status | Notes |
|---|---|---|
| **CPU — 65C816 (5A22)** | ✅ | All 256 opcodes, all modes, cycle-accurate memory timing |
| **DMA / HDMA** | ✅ | All channels and modes, cycle-accurate CPU stall |
| **PPU — backgrounds** | ⚠️ | Modes 0–7 implemented, including [hires backgrounds](docs/hires.md) |
| **PPU — sprites (OBJ)** | ✅ | Fully implemented. 32-per-line hardware cap enforced |
| **PPU — color math & screen** | ⚠️ | Windows, color math, mosaic, Mode 3/4/7 direct color, Mode 2/4/6 offset-per-tile and NTSC interlace implemented |
| **Audio — APU (SPC700 + S-DSP)** | ⚠️ | All SPC700 opcodes, real IPL upload, timers, eight-voice synthesis, stereo playback and WAV capture; timing and compatibility work continues. |
| **Input** | ⚠️ | Two standard controllers ✅; multitap, mouse, Super Scope ❌ |
| **Cartridge / mappers** | ⚠️ | No coprocessors (SA-1, SuperFX, DSP-n…) |
| **Save states / rewind** | ❌ | Designed in [docs/architecture.md](docs/architecture.md), not yet implemented |
| **Deterministic scheduling** | ✅ | Signal-horizon scheduler with a total order over events |

## What runs today

PupSNES renders **Mode 0 / 1 / 2 / 3 / 4 / 7** backgrounds, sprites, mosaic, color math, and HDMA raster effects. The following titles previously reached playable gameplay using the APU handshake stub; they were **not** tested through to completion:

- **Super Castlevania IV**
- **The Legend of Zelda: A Link to the Past**

Those historical gameplay checks do not establish current compatibility for every sound driver. The real audio path now plays an uploaded BRR tone through the same sound hardware and output callback used by games; commercial-game sound still needs broader validation.

<!-- DEBUGGER SCREENSHOT (pending re-drop): docs/images/debugger.png -->

What to expect right now:

- 🔊 **Stereo audio at 100% speed** — volume, mute, device, latency, and interpolation controls are available in both frontends. Pausing, debugger stepping, and other speeds are silent.
- 🌀 **Mode 7 rendering** — rotation, scaling, scrolling, wrapping, EXTBG priorities, and BG1 direct color are implemented. A test ROM covers HDMA scale changes; commercial-game scenes still need broader validation.
- 🎮 **Two standard controllers** — independent P1 and P2 keyboard layouts; no other peripherals.
- 💾 **No save states or rewind** yet (battery SRAM *does* persist to `.srm`). In the debugger, **SNES → Cartridge → Persist SRAM** controls save loading and automatic writes; it defaults on and is remembered across launches. Saves live beside the ROM. Turning persistence off leaves save files untouched; enabling it mid-session saves the current SRAM, with existing saves loaded when opening a ROM. **File → Clear SRAM** clears the cartridge's save memory, resets and pauses the SNES, and immediately updates the save file if persistence is enabled.
- 📦 **LoROM / HiROM / ExHiROM only** — no SA-1 / SuperFX / DSP enhancement-chip games.

## Feature support

A finer-grained checklist for the curious.

**CPU — 65C816 (5A22)** · complete & cycle-accurate
- ✅ All 256 opcodes — no illegal/unimplemented gaps
- ✅ Emulation (E=1) and native (E=0) modes; 8/16-bit accumulator & index (M/X) handling
- ✅ Every addressing mode (direct page, stack-relative, long, indexed, indirect, block-move…)
- ✅ Decimal (BCD) `ADC`/`SBC`, 8- and 16-bit, with correct overflow behavior
- ✅ 5A22 unsigned multiply/divide registers, including partial results and CPU-cycle completion timing
- ✅ Interrupts & vectors: NMI, IRQ, BRK, COP, RESET (ABORT scaffolded), with proper entry/exit
- ✅ `MVN`/`MVP` block moves, `WAI`/`STP`, all read-modify-write forms
- ✅ Per-access bus timing (FastROM / slow ROM / WRAM / MMIO), DRAM refresh, branch & page-cross penalties

**PPU — video**
- ✅ Background **Mode 0**, ✅ **Mode 1** (incl. BG3 priority elevation), ✅ **Mode 3** (8bpp BG1, 4bpp BG2, BG1 direct color)
- ✅ **Mode 7** affine rotation/scaling, flips, overflow modes, EXTBG, and BG1 direct color
- Modes **2 and 4** implemented, including BG3-driven offset-per-tile and Mode 4 BG1 direct color. Modes **5 and 6** render 512 samples per line.
- ✅ Sprites/OBJ: all 8 size pairs, flips, priority, palette groups, 32-sprite/line cap
- ✅ Color math (add / subtract / half), ✅ fixed color (COLDATA), ✅ main & sub screen, ✅ INIDISP brightness, ✅ overscan
- ✅ VRAM / OAM / CGRAM port protocols (VMAIN translate & increment, RDVRAM prefetch quirk, write-twice/read-twice latches)
- Windows (W1/W2 + logic, main/sub masks, color clipping), mosaic, Mode 2/4/6 offset-per-tile and [NTSC field weaving](docs/hires.md) implemented.

**DMA / HDMA**
- ✅ General-purpose DMA: 8 channels, transfer modes 0–7, fixed/increment/decrement addressing, both directions
- ✅ HDMA: per-scanline transfers, direct + indirect, line counter & repeat flag, table reload
- ✅ Cycle-accurate: 8 master cycles/byte with correct CPU stall; `MDMAEN`/`HDMAEN`

**Audio — APU** · synthesis and playback implemented; accuracy work continues
- ✅ Real IPL boot and upload through directional `$2140`–`$2143` ports, 64 KiB ARAM, deterministic nominal NTSC clock conversion
- ✅ Complete SPC700 data-transfer family: MOV/MOVW/MOV1 and PUSH/POP, including indexed and indirect addressing
- ✅ SPC700 comparisons and arithmetic: byte/word operations, multiplication, division, and decimal adjustment
- ✅ Complete SPC700 opcode coverage, including logical/bit operations, shifts, branches, calls/returns, BRK/RETI, and SLEEP/STOP
- ✅ All three APU timers, DSP register access, and a native 32 kHz stereo stream
- ✅ Eight S-DSP voices, BRR decoding, ADSR/GAIN envelopes, noise, pitch modulation, mixing, and echo/FIR through the pinned blargg DSP core
- ✅ Gaussian (SNES) interpolation by default; optional linear interpolation applies on reset
- ✅ Selectable Stub, Third-party, and Native DSP backends; Native currently shares the silent stub, with the real SPC700 running in all modes
- ✅ Playback in the emulator and debugger, with 50% default volume and device/latency controls; native 16-bit stereo WAV capture without an audio device
- See [Audio](docs/audio.md) for controls and capture commands, and [APU](docs/apu.md) for behavior and timing limitations.

**Input**
- ✅ Two standard controllers — auto-read (`$4218`–`$421B`) and serial (`$4016`/`$4017`)
- ❌ Multitap, mouse, Super Scope

P1 uses arrows for the D-pad, Z/X for B/A, A/S for Y/X, Q/W for L/R, Enter for Start, and Right Shift for Select. P2 uses I/J/K/L for Up/Left/Down/Right, N/M for B/A, V/C for Y/X, U/O for L/R, H for Start, and G for Select. The debugger also provides separate on-screen panels for both controllers.

**Cartridge / mappers**
- ✅ LoROM, ✅ HiROM, ✅ ExHiROM
- ✅ Battery SRAM persisted to `.srm`; ✅ FastROM; ✅ SMC-header detection & structured ROM validation
- ❌ ExLoROM; ❌ coprocessors — SA-1, SuperFX/GSU, DSP-1/2/3/4, CX4, S-DD1, SPC7110, OBC1 (detected, load-rejected)

**System**
- ✅ Deterministic signal-horizon scheduler (total order by master time, signal kind, sequence)
- ❌ Save states · ❌ rewind — the contiguous "State Block" is designed in [docs/architecture.md](docs/architecture.md) but not built

## Building & running

Requires CMake + Ninja. Conan dependencies install automatically on configure — see [BUILDING.md](BUILDING.md) for details.

```sh
cmake --preset dev
cmake --build --preset dev
```

Run a ROM in the emulator:

```sh
./build/dev/pupsnes path/to/game.sfc
```

Or launch the debugger UI with live CPU / PPU / DMA / memory panels:

```sh
./build/dev/pupsnes-debugger path/to/game.sfc
```

Use **Emulation → Console model** in either app to select a console identity. The choice is saved and takes effect on reset or ROM load. The default **3-chip (2/1/3)** and **1-CHIP (2/1/3)** report the same CPU/PPU version nibbles; **Early 3-chip (1/1/1)** reports the earlier versions. The 3-chip profiles model the brief OBJ fetch disruption from an early `$2100` read; 1-CHIP leaves that fetch alone. See the [hardware version table](https://snes.nesdev.org/wiki/Version_differences) and [forced-blank evidence](docs/forced-blank-evidence.md).

Use **Audio → Audio settings...** in either app to choose an output device, change volume, or adjust buffering. In the debugger, press **Run** to hear sound. Audio plays at 100% emulation speed.

Capture audio without opening a window or sound device:

```sh
./build/dev/pupsnes-audio --rom path/to/game.sfc --seconds 10 --output game.wav
```

The WAV contains native **32,000 Hz, 16-bit stereo PCM**. See [Audio](docs/audio.md) for boot-time skipping, interpolation choices, and portable preferences.

Tests live in [TESTING.md](TESTING.md) — e.g. `./build/ci/pupsnes_tests "[cpu]"`.

## Architecture & docs

PupSNES is built around a signal-horizon scheduler, with each chip an independent, cycle-clocked device on explicit buses.

- [docs/architecture.md](docs/architecture.md) — overall design and device model *(describes the target design; items marked "planned" aren't built yet)*
- [docs/scheduler.md](docs/scheduler.md) — signal-event scheduling and ordering
- [docs/systembus.md](docs/systembus.md) — system bus, page tables, same-clock vs. cross-clock MMIO
- [docs/audio.md](docs/audio.md) — playback controls, troubleshooting, preferences, and WAV capture
- [docs/apu.md](docs/apu.md) — SPC700, timers, synthesis, clock conversion, tests, and remaining limits
- [docs/cpu-opcodes.md](docs/cpu-opcodes.md) — the 5A22 opcode authoring model
- [docs/screenshots.md](docs/screenshots.md) — rendering frames from a ROM headlessly
- [docs/test-roms.md](docs/test-roms.md) — the in-repo test-ROM build pipeline

## Roadmap

In rough priority order:

1. **PPU completeness** — hardware validation of hires and interlace transitions and broader game testing.
2. **Save states & rewind** — capture and restore the whole machine, including sound and instructions in progress.
3. **More cartridges** — additional mappers and enhancement chips (SA-1, SuperFX, DSP-n…).
4. **Enhancements beyond accuracy** — opt-in extras (e.g. a widescreen PPU), gated so they never compromise the accurate core.

Audio compatibility and timing work continue alongside these milestones now that synthesis and playback are available.

## Contributing

Contributions are welcome. Start with [BUILDING.md](BUILDING.md) and [TESTING.md](TESTING.md), and read the architecture docs above. PupSNES values **correctness over cleverness** — changes should match real hardware behavior rather than introduce shortcuts that merely happen to work.

## License

PupSNES is licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE). You're free to use, study, modify, and share it; derivative works must stay open under the same license.

The bundled [blargg DSP core](src/third_party/snes_spc/README.md) retains its LGPL-2.1-or-later license; [miniaudio](third_party/miniaudio/README.md) retains its upstream public-domain/MIT-0 terms.

```
PupSNES — a cycle-accurate Super Nintendo emulator
Copyright (C) 2026 Corwin McKnight

This program is free software: you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation, version 3.

This program is distributed in the hope that it will be useful, but
WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General
Public License for more details.
```
