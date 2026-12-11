# OBJ interlace evidence for [#17](https://github.com/corwin-mcknight/pupsnes/issues/17)

**SETINI bit 1 selects OBJ interlace independently of screen interlace.**
[Anomie's register notes](https://raw.githubusercontent.com/gilligan/snesdev/master/docs/snes_registers.txt)
describe the half-height effect in every BG mode and distinguish bit 0's video signal.
The [SNESdev register table](https://snes.nesdev.org/wiki/PPU_registers) gives the OBSEL sizes.
Each field therefore covers the same half-height range. A sprite at OAM Y=254 with
height 8 contributes two visible lines at the top of each field. Field 0 reads rows
4 and 6, field 1 reads 5 and 7. Vertical flip changes these to 3 and 1, then 2 and 0.

**Row selection happens during preparation.** The [existing pipeline](obj-pipeline.md)
uses physical V to prepare display line V+1. Subtract OAM Y modulo 256 before testing
range. At tile address setup, double that distance and add the current STAT78 field
bit when OBJ interlace is enabled. Apply vertical flip separately within each
width-sized square. [Snes9x SetupOBJ](https://github.com/snes9xgit/snes9x/blob/master/gfx.cpp#L523-L535)
iterates alternate rows with an eight-bit output Y, and
[ares](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/object.cpp#L98-L116)
equivalently subtracts field parity after flipping. The fetched planes already encode
the chosen row. Neither the next line nor a later SETINI write reinterprets them.
Line zero prepares fresh data after the field toggle. Screen timing and weaving
remain with [#6](https://github.com/corwin-mcknight/pupsnes/issues/6).

**Evidence limits.** The odd-dot range check and tile attribute sampling follow
[Mesen's evaluation and fetch stages](https://github.com/SourMesen/Mesen2/blob/master/Core/SNES/SnesPpu.cpp#L550-L675).
Tests pin that timing model. Exact SETINI write edges still need console measurements.
For small sprites in OBSEL modes 6 and 7, Mesen's
[range calculation](https://github.com/SourMesen/Mesen2/blob/master/Core/SNES/SnesPpuTypes.h#L36-L49)
and Snes9x give 16 lines per field. [ares applies an additional reduction](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/oam.cpp#L60-L67)
to eight. The tests use 16 pending independent hardware evidence. A distinguishing
diagnostic would draw opaque small sprites at Y=40 in both modes with SETINI=2
and capture lines 48–55 on each field, with and without vertical flip.

Run `build/ci/pupsnes_tests '[obj-interlace]'` for the synthetic row markers,
overflow and selection cases. These checks use the emulated bus and front view.
They do not constitute a console capture.

**Debug cost.** With the dev preset, the 25 existing cases selected by
`'[obj-limits],[obj-timing]' --rng-seed 17` took a median 197.03 ms at
`61ff184` and 196.79 ms with the change. Each executable had one warmup
and 12 timed runs, alternating order. The difference is within run-to-run
variation. These wall times include process startup and fixture setup.

Keep [#17](https://github.com/corwin-mcknight/pupsnes/issues/17) open for
independent checks of the mode 6/7 diagnostic and SETINI sampling edges.
The [combined OAM tests](oam-ports.md#interaction-with-obj-interlace) also
check which wrapped sprites drive the port during each field.
