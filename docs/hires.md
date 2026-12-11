# Modes 5 and 6 and NTSC interlace

**Two samples per dot.** Mode 5 supplies 4bpp BG1 and 2bpp BG2. Mode 6 supplies 4bpp BG1. As in the [ares priority tables](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/io.cpp#L662-L678), Mode 5 uses the Mode 2 ordering. Removing BG2 gives the Mode 6 order. OBJ3 beats high BG1, OBJ2 and OBJ1 sit between the BG1 priorities, and low BG1 beats OBJ0. Each dot shares OBJ and window coordinates but resolves the even sub-screen and odd main-screen samples independently. Both TM and TS must be enabled to display a layer at full resolution.

**Tile addressing.** The [ares background fetcher](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/background.cpp#L25-L138) describes 16×8 or 16×16 cells, with adjacent characters across and a stride of 16 down. HOFS counts pairs. The first visible scanline uses V=1. In screen interlace the hires row is 2V plus field parity before adding VOFS. Mosaic holds the first sample of each block and suppresses the parity offset. Mode 6 looks up BG3 in eight-dot columns after the initial partial column. Bit 13 independently enables the horizontal word and the vertical word eight rows below. The horizontal displacement counts individual samples. BG3 fine horizontal scroll is ignored.

**Presentation.** A field with any hires dots uses a 512-wide view. Lower-resolution dots occupy both samples. Raw debugger grids and the drawn mask stay in dots, with a second plane for even samples. The emulator and debugger fit the image into the existing 256×224 or 256×239 display area, including 448/478-row woven output. Integer scaling uses the doubled grid when necessary and falls back to a fractional fit in small windows. The emulator's explicit stretch option is preserved. The screenshot tool writes native samples and counts field boundaries.

**Timing.** [NTSC timing](https://wiki.superfamicom.org/timing) gives field 0 a 263rd line in interlace and field 1 the ordinary 262 lines. Both use 1364 clocks per line. Progressive field 1 retains its four-clock reduction at V=240. SETINI bit 0 is sampled at field wrap in this model. Bit 1 still independently controls [OBJ row selection](obj-interlace.md). Each callback presents the latest field woven with the opposite parity. Entering interlace or changing width duplicates the first field into the missing parity until the next one arrives. Motion can therefore show combing. Low-resolution BGs retain their ordinary source rows.

## Evidence and limits

The [original ROMs](../testroms/ppu_hires/scene.inc) exercise 16×8 and 16×16 cells, both flips, fine scroll, transparent indices, priority, offsets and entry into interlace. Run the following from the checkout after a CI build.

```sh
build/ci/pupsnes_tests '[hires],[obj-interlace]'
for mode in 5 6 5i; do
  build/ci/pupsnes-screenshot --rom "build/ci/test-roms/ppu_mode${mode}.sfc" --frames 5 --output "/tmp/mode${mode}.ppm"
done
```

The [scene oracle](../src/tests/ppu_hires_integration_tests.cpp) derives every sample from coordinates independently of PPU decoding. A second comparison used Mesen's Lua endFrame callback number six and emu.getScreenBuffer(). In its 512×478 output, take rows 14 through 461 inclusive, keeping every second row for progressive ROMs and all rows for interlace. Compare RGB channels shifted right three bits with the five-field PPM. Mode 5 and Mode 6 each matched 114,688 samples and Mode 5 interlace matched 229,376. These are software comparisons. No physical console capture was used.

The first TS sample follows Mesen. [ares initializes the DAC differently](https://github.com/ares-emulator/ares/blob/master/ares/sfc/ppu/dac.cpp#L16-L75). Subsequent even samples use the preceding main sample's layer and window eligibility with live math registers. Exact first-sample and color math transitions need [#42](https://github.com/corwin-mcknight/pupsnes/issues/42). The exact SETINI timing and BG sampling edges need [#43](https://github.com/corwin-mcknight/pupsnes/issues/43). This work covers true hires and NTSC. Pseudo-hires via SETINI bit 3 and PAL timing are separate features.
