# CPU VRAM access and replay

[Issue #14](https://github.com/corwin-mcknight/pupsnes/issues/14) concerns the CPU-facing ports, including DMA. The renderer continues to read VRAM directly.

## Evidence and model

[SNESdev's memory access guide](https://snes.nesdev.org/wiki/Reading_and_writing_PPU_memory) and [register reference](https://snes.nesdev.org/wiki/PPU_registers) restrict VRAM transfers to forced blank and VBlank. HBlank alone does not open the ports. A [hardware report of forced-blank HDMA during HBlank](https://forums.nesdev.org/viewtopic.php?t=19896) describes successful uploads with sprite artifacts. The [forced-blank evidence](forced-blank-evidence.md) discusses that separate fetch problem.

[Anomie's register notes, $2115–$2119](https://raw.githubusercontent.com/gilligan/snesdev/master/docs/snes_registers.txt) describe the word address, rotations, port selection and steps. The [ares PPU implementation](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/io.cpp) separates the memory gate from the port increment. PupSNES likewise advances the unrotated 16-bit address on the selected port even when the transfer fails. Translation and 15-bit mirroring apply to the memory access.

Both VMADD bytes request a word refill. A data read returns the selected byte of the existing latch through PPU1. Only the incrementing read refills, using the address before increment. A blocked refill replaces the old word with **invalid data**. PupSNES uses zero like ares. The value is a deterministic fallback, with no claim that a console always returns zero. Data writes leave the latch alone.

## Timing and limits

The gate uses the replayed INIDISP blank bit and the live VBlank threshold (line 225 or 240). A write in the last partial dot can replay on the following line, so the gate checks the timestamp against the start of dot zero. A full queue catches up through completed dots and retains writes after the current dot’s start. [Issue #36](https://github.com/corwin-mcknight/pupsnes/issues/36) tracks confirmed early pixel visibility on reads and the synthetic fallback for an entire queue filled inside one partial dot. Only accepted writes fence prior OBJ work and invalidate cached BG rows. Mode 7 reads the same backing bytes directly. The offset table, ordinary BG, Mode 7 and OBJ fixtures exercise these paths. Sub-dot fixtures isolate event ordering and do not imply that a CPU can issue multiple writes in one dot.

**Open hardware questions.** [MAME's notes on byuu's testing](https://github.com/mamedev/mame/blob/master/src/devices/video/snes_ppu.cpp#L1340-L1440) describe exceptional edge clocks, including an open-bus write. Its horizontal coordinates and bus phase need correlation with PupSNES transaction timestamps before adopting those exceptions. Current boundary tests specify the scanline model used by ares. No new console measurements were made.

[Issue #30](https://github.com/corwin-mcknight/pupsnes/issues/30) tracks transfer timing at VBlank and forced-blank edges. [Issue #31](https://github.com/corwin-mcknight/pupsnes/issues/31) tracks the value returned after an invalid refill. Related OBJ work covers [interrupted fetches (#27)](https://github.com/corwin-mcknight/pupsnes/issues/27), [recovery (#28)](https://github.com/corwin-mcknight/pupsnes/issues/28) and [port activity versus blanking across revisions (#29)](https://github.com/corwin-mcknight/pupsnes/issues/29).

## Dev measurement

On arm64 AppleClang 17, dev build, median of five alternating runs against base `61ff184`, forced-blank writes took 20.77 ns each before and 22.02 ns after. Active-display writes took 22.05 ns before and 14.45 ns after, since rejected writes skip the OBJ fence and BG cache invalidation.

The local microbenchmark reset the PPU, set INIDISP to $8F or $0F and VMAIN to $80, then caught up to cycle 2000. Each timed run queued 512 batches of 8192 alternating $2118/$2119 writes via WriteRegister at cycle 2000, draining each batch with a STAT77 read at that timestamp. Times include enqueue and replay, excluding dot rendering. They measure port cost only. Run the functional checks with `build/dev/pupsnes_tests '[vram],*Mid-line VRAM*,[obj-timing]'`.
